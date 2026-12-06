/*
 * Network streams for the player: libavformat's http/https protocol (pbnet.c in
 * our ffmpeg) calls these. Each open stream has a curl download thread that
 * fills a ring buffer; reads block until data arrives; seeks restart the
 * download with an HTTP Range request (or skip ahead if close).
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <curl/curl.h>
#include "pb.h"
#include "vp.h"
#include "net_retry.h"
#include "http_range.h"
#include "thread_cfg.h"

#define RING_SIZE_N3DS (1536 * 1024)
#define RING_SIZE_O3DS (768 * 1024)
#define SKIP_MAX       (384 * 1024)     /* forward seeks shorter than this just read ahead */

typedef struct {
    char *url;
    Thread th;
    LightLock lock;
    CondVar cv;                   /* signalled on any state change */
    u8 *ring;
    size_t ring_size;
    size_t rpos, fill;
    int64_t pos;                  /* stream offset of ring read position */
    int64_t req_start;            /* offset the current request started at */
    int64_t size;                 /* total size or -1 */
    int64_t response_size;        /* only committed after valid final response headers */
    int64_t drop;                 /* bytes to throw away: a resumed request the server answered from the start */
    long status;
    volatile int stop, done, headers, ranged;
    int n3ds;
    int err;
    char errbuf[CURL_ERROR_SIZE];
} vstream;

volatile int vp_net_abort;        /* set by the player to unblock everything */
char vp_referer[1024];
char vp_origin[256];
static s32 g_net_prio = 0x30;
vp_net_stats_t vp_net_stats;

/* A completed handle keeps its private live connections. Ownership moves only
 * after curl_easy_perform returns and every callback is finished. Active video
 * and audio requests always have separate handles. */
#define IDLE_MAX 4
static CURL *g_idle[IDLE_MAX];
static int g_idle_n, g_pool_active;
static LightLock g_pool_lock;

void vp_net_pool_begin(void)
{
    LightLock_Init(&g_pool_lock);
    g_idle_n = 0;
    g_pool_active = 1;
}

void vp_net_pool_end(void)
{
    LightLock_Lock(&g_pool_lock);
    g_pool_active = 0;
    for (int i = 0; i < g_idle_n; i++) curl_easy_cleanup(g_idle[i]);
    g_idle_n = 0;
    LightLock_Unlock(&g_pool_lock);
}

static CURL *take_handle(void)
{
    LightLock_Lock(&g_pool_lock);
    CURL *e = g_idle_n ? g_idle[--g_idle_n] : NULL;
    LightLock_Unlock(&g_pool_lock);
    return e ? e : curl_easy_init();
}

static void release_handle(CURL *e, int healthy)
{
    curl_easy_reset(e);   /* detach callbacks, headers, Range and stack pointers */
    LightLock_Lock(&g_pool_lock);
    if (healthy && g_pool_active && g_idle_n < IDLE_MAX) {
        g_idle[g_idle_n++] = e;
        e = NULL;
    }
    LightLock_Unlock(&g_pool_lock);
    if (e) curl_easy_cleanup(e);
}

void vp_net_set_priority(s32 prio) { g_net_prio = prio; }
static volatile int g_opening, g_open_tls;
static u32 g_open_start;
void vp_net_startup_begin(void) {
    g_open_start = (u32)osGetTime();
    g_open_tls = 0;
    g_opening = 1;
}
void vp_net_startup_end(void) { g_opening = 0; }
const char *vp_net_startup_error(void) {
    if (!g_opening) return NULL;
    if (g_open_tls) return "TLS handshake failed";
    if ((u32)((u32)osGetTime() - g_open_start) >= 45000) return "stream opening timed out";
    return NULL;
}
int vp_net_should_abort(void) { return vp_net_abort || vp_net_startup_error() != NULL; }
static int transfer_progress(void *u, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    vstream *s = u;
    return s->stop || vp_net_should_abort();
}

static size_t on_write(char *d, size_t sz, size_t n, void *u)
{
    vstream *s = u;
    size_t total = sz * n, done = 0;
    LightLock_Lock(&s->lock);
    /* Redirect/error bodies are not media. A malformed range must never
     * enter the compressed stream, even if curl calls WRITE before failing. */
    if (s->err) { LightLock_Unlock(&s->lock); return 0; }
    if (!s->headers || (s->status != 200 && s->status != 206)) {
        LightLock_Unlock(&s->lock);
        return total;
    }
    while (done < total) {
        if (s->drop > 0) {
            size_t k = (uint64_t)s->drop < total - done ? (size_t)s->drop : total - done;
            s->drop -= k; done += k;
            continue;
        }
        while (s->fill == s->ring_size && !s->stop && !vp_net_should_abort())
            CondVar_WaitTimeout(&s->cv, &s->lock, 100 * 1000000LL);
        if (s->stop || vp_net_should_abort()) { LightLock_Unlock(&s->lock); return 0; }
        size_t wpos = (s->rpos + s->fill) % s->ring_size;
        size_t room = s->ring_size - s->fill;
        size_t chunk = s->ring_size - wpos;
        if (chunk > room) chunk = room;
        if (chunk > total - done) chunk = total - done;
        memcpy(s->ring + wpos, d + done, chunk);
        s->fill += chunk;
        done += chunk;
        vp_net_stats.bytes += chunk;
        CondVar_Broadcast(&s->cv);
    }
    LightLock_Unlock(&s->lock);
    return total;
}

static size_t on_header(char *d, size_t sz, size_t n, void *u)
{
    vstream *s = u;
    size_t len = sz * n;
    LightLock_Lock(&s->lock);
    if (len > 5 && !strncmp(d, "HTTP/", 5)) {
        const char *sp = memchr(d, ' ', len);
        s->status = 0;
        if (sp && d + len - sp >= 4 &&
            sp[1] >= '0' && sp[1] <= '9' && sp[2] >= '0' && sp[2] <= '9' &&
            sp[3] >= '0' && sp[3] <= '9')
            s->status = (sp[1] - '0') * 100 + (sp[2] - '0') * 10 + sp[3] - '0';
        s->ranged = 0;
        s->response_size = -1;
        s->headers = 0;
    } else if (len > 14 && !strncasecmp(d, "Content-Range:", 14) && s->status == 206) {
        s->ranged = http_range_parse(d + 14, len - 14, s->req_start, &s->response_size);
    } else if (len > 15 && !strncasecmp(d, "Content-Length:", 15) && s->status == 200) {
        if (!http_length_parse(d + 15, len - 15, &s->response_size))
            s->response_size = -1;
    } else if (len <= 2 && (s->status == 200 || s->status == 206) && !s->headers) {
        if (s->status == 206 && !s->ranged) {
            s->err = CURLE_RANGE_ERROR;
            snprintf(s->errbuf, sizeof s->errbuf, "invalid or mismatched HTTP Content-Range");
        } else if (s->status == 200 && s->response_size >= 0 && s->req_start > s->response_size) {
            s->err = CURLE_RANGE_ERROR;
            snprintf(s->errbuf, sizeof s->errbuf, "HTTP response shorter than resume offset");
        } else {
            if (s->response_size >= 0 || s->status == 200) s->size = s->response_size;
            if (s->status == 200 && s->req_start > 0)
                s->drop = s->req_start; /* ignored Range: discard exactly the prefix */
        }
        s->headers = 1;
        CondVar_Broadcast(&s->cv);
    }
    LightLock_Unlock(&s->lock);
    return len;
}

static void dl_thread(void *arg)
{
    vstream *s = arg;
    CURL *e = take_handle();
    if (!e) {
        LightLock_Lock(&s->lock);
        s->err = CURLE_OUT_OF_MEMORY;
        snprintf(s->errbuf, sizeof s->errbuf, "curl init failed");
        s->done = s->headers = 1;
        CondVar_Broadcast(&s->cv);
        LightLock_Unlock(&s->lock);
        return;
    }
    pb_curl_prepare(e);
    curl_easy_setopt(e, CURLOPT_NOPROGRESS, 0L);
#if LIBCURL_VERSION_NUM >= 0x073600
    curl_easy_setopt(e, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
#endif
    curl_easy_setopt(e, CURLOPT_XFERINFOFUNCTION, transfer_progress);
    curl_easy_setopt(e, CURLOPT_XFERINFODATA, s);
    curl_easy_setopt(e, CURLOPT_URL, s->url);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_write);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, s);
    curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(e, CURLOPT_HEADERDATA, s);
    curl_easy_setopt(e, CURLOPT_ERRORBUFFER, s->errbuf);
    struct curl_slist *hl = NULL;
    char line[1100];
    if (vp_referer[0]) {
        snprintf(line, sizeof line, "Referer: %s", vp_referer);
        hl = curl_slist_append(hl, line);
    }
    if (vp_origin[0]) {
        snprintf(line, sizeof line, "Origin: %s", vp_origin);
        hl = curl_slist_append(hl, line);
    }
    hl = curl_slist_append(hl, "Accept: */*");
    curl_easy_setopt(e, CURLOPT_HTTPHEADER, hl);
    if (s->req_start > 0) {
        char r[48];
        snprintf(r, sizeof r, "%lld-", (long long)s->req_start);
        curl_easy_setopt(e, CURLOPT_RANGE, r);
    }
    CURLcode rc = curl_easy_perform(e);
    long code = 0;
    curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &code);
    if (vp_debug) {
        long new_connections = 0;
        curl_easy_getinfo(e, CURLINFO_NUM_CONNECTS, &new_connections);
        vp_log("net connections=%ld HTTP %ld curl %d", new_connections, code, (int)rc);
    }
    LightLock_Lock(&s->lock);
    int healthy = rc == CURLE_OK && (code == 200 || code == 206) &&
                  !s->stop && !s->err && !s->drop;
    LightLock_Unlock(&s->lock);
    release_handle(e, healthy);
    curl_slist_free_all(hl);
    LightLock_Lock(&s->lock);
    if (!s->stop) {
        if (!s->err) {
            if (rc != CURLE_OK) s->err = (int)rc;
            else if (code != 200 && code != 206) s->err = code ? (int)code : CURLE_GOT_NOTHING;
            else if (s->drop > 0) s->err = CURLE_RANGE_ERROR;
        }
        if (s->err && !s->errbuf[0]) snprintf(s->errbuf, sizeof s->errbuf, "HTTP %ld", code);
    }
    if (code) s->status = code;
    s->done = 1;
    s->headers = 1;
    CondVar_Broadcast(&s->cv);
    LightLock_Unlock(&s->lock);
}

static int start_request(vstream *s, int64_t off)
{
    s->rpos = s->fill = 0;
    s->pos = s->req_start = off;
    s->stop = s->done = s->headers = s->err = 0;
    s->drop = 0; s->ranged = 0;
    s->response_size = -1;
    s->status = 0;
    s->errbuf[0] = 0;
    ani_thread_cfg cfg = ani_thread_config(ANI_THREAD_NET, s->n3ds, 0, g_net_prio);
    s->th = threadCreate(dl_thread, s, 48 * 1024, g_net_prio, cfg.core, false);
    if (!s->th && cfg.fallback_core != cfg.core)
        s->th = threadCreate(dl_thread, s, 48 * 1024, g_net_prio, cfg.fallback_core, false);
    if (!s->th) {
        s->err = CURLE_OUT_OF_MEMORY;
        s->done = s->headers = 1;
        snprintf(s->errbuf, sizeof s->errbuf, "cannot start download thread");
        return -1;
    }
    return 0;
}

static void stop_request(vstream *s)
{
    if (!s->th) return;
    LightLock_Lock(&s->lock);
    s->stop = 1;
    CondVar_Broadcast(&s->cv);
    LightLock_Unlock(&s->lock);
    /* This can also run on the main thread during open/close. If curl cannot
     * cancel a request, never free its live callback/ring state. */
    if (threadJoin(s->th, 15000000000ULL) != 0) {
        svcExitProcess();
        for (;;) svcSleepThread(1000000000LL);
    }
    threadFree(s->th);
    s->th = NULL;
}

/* wait for the response headers; 0 on success */
static int wait_headers(vstream *s)
{
    LightLock_Lock(&s->lock);
    while (!s->headers && !vp_net_should_abort())
        CondVar_WaitTimeout(&s->cv, &s->lock, 100 * 1000000LL);
    int st = s->status, err = s->err;
    LightLock_Unlock(&s->lock);
    if (vp_net_should_abort()) return -1;
    if (err || (st != 200 && st != 206)) return -5;
    return 0;
}

/* a connection-level failure (no HTTP answer: Wi-Fi gone, DNS, timeout) as opposed to an HTTP error */
static int net_down(const vstream *s) { return net_retryable(s->err, s->status); }

/* wait up to `ms` unless the player aborts; 0 = aborted */
static int net_pause(int ms)
{
    for (int i = 0; i < ms / 100; i++) {
        if (vp_net_should_abort()) return 0;
        svcSleepThread(100 * 1000000LL);
    }
    return !vp_net_should_abort();
}
#define NET_RETRY_MS 120000ULL    /* elapsed time, not number of attempts */

int pbnet_open(const char *url, void **handle, int64_t *size)
{
    vstream *s = calloc(1, sizeof *s);
    if (!s) return -12;
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    s->n3ds = n3ds ? 1 : 0;
    s->ring_size = s->n3ds ? RING_SIZE_N3DS : RING_SIZE_O3DS;
    s->ring = malloc(s->ring_size);
    if (!s->ring) { free(s); return -12; }
    s->url = strdup(url);
    if (!s->url) { free(s->ring); free(s); return -12; }
    s->size = -1;
    LightLock_Init(&s->lock);
    CondVar_Init(&s->cv);
    vp_net_stats.opens++;
    u64 retry_start = osGetTime();
    int ok = !start_request(s, 0) && !wait_headers(s);
    /* no connection (Wi-Fi dropped for a moment): keep trying instead of failing - ffmpeg would
     * skip the segment after a few failures, and after a longer outage end the stream */
    for (int t = 0; !ok && net_down(s) && !vp_net_should_abort() && osGetTime() - retry_start < NET_RETRY_MS; t++) {
        if (t == 0) vp_log("no connection (%s) - waiting for the network", s->errbuf);
        stop_request(s);
        if (!net_pause(1000)) break;
        ok = !start_request(s, 0) && !wait_headers(s);
        if (ok) vp_log("connection back after %.1f s", (osGetTime() - retry_start) / 1000.0);
    }
    if (!ok) {
        vp_log("open failed: %.160s (HTTP %ld, curl %d: %s)", url, s->status, s->err, s->errbuf);
        if (g_opening && net_tls_error(s->err)) {
            g_open_tls = 1;
            vp_log("TLS failure: no network-outage retries; switching server");
        }
        stop_request(s);
        free(s->ring); free(s->url); free(s);
        return -5;
    }
    if (vp_debug) vp_log("net open %.160s -> HTTP %ld, %lld bytes", url, s->status, (long long)s->size);
    *size = s->size;
    *handle = s;
    return 0;
}

int pbnet_read(void *h, unsigned char *buf, int n)
{
    if (n <= 0) return 0;
    vstream *s = h;
    LightLock_Lock(&s->lock);
    u64 retry_start = 0;
    for (int t = 0;; t++) {
        while (!s->fill && !s->done && !vp_net_should_abort()) {
            vp_net_stats.waiting = 1;
            CondVar_WaitTimeout(&s->cv, &s->lock, 100 * 1000000LL);
        }
        vp_net_stats.waiting = 0;
        if (vp_net_should_abort() || s->fill || !net_down(s)) break;
        if (!retry_start) retry_start = osGetTime();
        if (osGetTime() - retry_start >= NET_RETRY_MS) break;
        /* the connection broke in the middle of a download: continue from where it stopped */
        LightLock_Unlock(&s->lock);
        if (t == 0) vp_log("download interrupted at %lld (%s) - resuming", (long long)s->pos, s->errbuf);
        stop_request(s);
        int go = net_pause(1000);
        if (go) start_request(s, s->pos);
        LightLock_Lock(&s->lock);
        if (!go) break;
    }
    if (vp_net_should_abort()) { LightLock_Unlock(&s->lock); return -0x54495845; /* AVERROR_EXIT */ }
    if (!s->fill) {
        int err = s->err;
        if (g_opening && net_tls_error(err)) g_open_tls = 1;
        LightLock_Unlock(&s->lock);
        return err ? -5 : 0;
    }
    size_t take = (size_t)n < s->fill ? (size_t)n : s->fill;
    size_t first = s->ring_size - s->rpos;
    if (first > take) first = take;
    memcpy(buf, s->ring + s->rpos, first);
    if (take > first) memcpy(buf + first, s->ring, take - first);
    s->rpos = (s->rpos + take) % s->ring_size;
    s->fill -= take;
    s->pos += take;
    CondVar_Broadcast(&s->cv);
    LightLock_Unlock(&s->lock);
    return (int)take;
}

int64_t pbnet_seek(void *h, int64_t pos)
{
    vstream *s = h;
    if (pos < 0) return -22;
    LightLock_Lock(&s->lock);
    int same = pos == s->pos && !s->err;
    LightLock_Unlock(&s->lock);
    if (same) return pos;
    int64_t old_pos = s->pos;
    if (pos > s->pos && pos - s->pos <= SKIP_MAX) {
        unsigned char tmp[4096];
        while (s->pos < pos) {
            int want = pos - s->pos > (int64_t)sizeof tmp ? (int)sizeof tmp : (int)(pos - s->pos);
            if (pbnet_read(s, tmp, want) <= 0) break;
        }
        if (s->pos == pos) return pos;
    }
    stop_request(s);
    if (s->size >= 0 && pos >= s->size) {
        s->rpos = s->fill = 0;
        s->pos = pos;
        s->err = 0;
        s->done = s->headers = 1;
        return pos;
    }
    vp_net_stats.seeks++;
    int failed = start_request(s, pos) || wait_headers(s);
    LightLock_Lock(&s->lock);
    int unsupported = !failed && pos > 0 && s->status == 200;
    LightLock_Unlock(&s->lock);
    if (failed || unsupported) {
        if (unsupported) vp_log("server does not support seeking: %.200s", s->url);
        stop_request(s);
        /* The caller still believes it is at its old logical offset. Do not
         * hand it media from the failed seek or leave a download running. */
        LightLock_Lock(&s->lock);
        s->pos = old_pos;
        s->rpos = s->fill = 0;
        s->err = CURLE_RANGE_ERROR;
        s->done = s->headers = 1;
        LightLock_Unlock(&s->lock);
        return unsupported ? -38 : -5;
    }
    return pos;
}

void pbnet_close(void *h)
{
    vstream *s = h;
    stop_request(s);
    free(s->ring);
    free(s->url);
    free(s);
}

/* fetch a small text resource completely (playlists) */
char *vp_fetch_text(const char *url, long *status)
{
    void *h;
    int64_t size;
    *status = 0;
    if (pbnet_open(url, &h, &size) < 0) return NULL;
    vstream *s = h;
    size_t cap = 65536, n = 0;
    char *out = malloc(cap);
    if (!out) { pbnet_close(h); return NULL; }
    for (;;) {
        if (n + 4096 + 1 > cap) {
            cap *= 2;
            char *tmp = realloc(out, cap);
            if (!tmp) { free(out); pbnet_close(h); return NULL; }
            out = tmp;
        }
        int r = pbnet_read(h, (unsigned char *)out + n, 4096);
        if (r < 0) { free(out); pbnet_close(h); return NULL; }
        if (r == 0) break;
        n += r;
        if (n > 4 * 1024 * 1024) break;
    }
    out[n] = 0;
    *status = s->status;
    pbnet_close(h);
    return out;
}
