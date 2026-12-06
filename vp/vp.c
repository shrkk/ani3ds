/*
 * Video player core. Threads:
 *   reader  - av_read_frame() into per-stream packet queues (network bound)
 *   decoder - MVD hardware H.264 (New 3DS) or FFmpeg SW H.264 + Y2R (Old 3DS / .3dsx)
 *             into a small ring of screen-sized frames; audio decode into NDSP wave buffers
 *   main    - picks the frame due at the audio clock, draws the top screen,
 *             handles buttons (A pause, B back, LEFT/RIGHT seek 10 s)
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <malloc.h>
#include <curl/curl.h>
#include "video_watchdog.h"
#include "mvd_render.h"
#include "audio_prebuffer.h"
#include "h264_access.h"
#include "playback_sync.h"
#include "sw_video.h"
#include "quality_fit.h"
#include "libavformat/avformat.h"
#include "libavcodec/avcodec.h"
#include "libswresample/swresample.h"
#include "libavutil/base64.h"
#include "libavutil/channel_layout.h"
#include "libavutil/opt.h"
#include <citro2d.h>
#include "vp.h"
#include "overlay.h"
#include "gpu_ui_opt.h"

#define TOP_W 400
#define TOP_H 240
#define SIG_N 240
#define VRING 6                 /* decoded frames waiting for display */
#define NBUF 20                 /* NDSP wave buffers */
#define BUF_FRAMES 2048         /* stereo s16 frames per wave buffer */
#define PKT_OVERHEAD 256        /* heap per queued packet besides its data: AVPacket, buffer refs, padding, node */
#define MEM_RESERVE (16u << 20) /* heap left free while buffering: ffmpeg/hls, download rings, fragmentation */
#define MEM_RESERVE_O3DS (14u << 20)
#define O3DS_PKT_BUDGET (8u << 20)
#define MEM_MIN (4u << 20)      /* smallest buffer budget */
#define AUD_CH 0

/* free bytes in the app heap: what malloc has not taken from the system yet plus its free lists */
extern u32 __ctru_heap_size;
static size_t heap_free(void)
{
    struct mallinfo mi = mallinfo();
    size_t used = mi.arena > mi.fordblks ? mi.arena - mi.fordblks : 0;
    return used < __ctru_heap_size ? __ctru_heap_size - used : 0;
}

static const vp_ui *g_ui;
void vp_set_ui(const vp_ui *ui) { g_ui = ui; }
volatile int vp_quit_req;
const char *vp_master_text;
const char *vp_master_url;
int vp_max_h = 480;   /* hls: largest variant height to prefer (smallest variant if none fits) */
double vp_start_at;
int vp_wide;
int vp_gain = 100;

void vp_log(const char *fmt, ...)
{
    char b[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (g_ui && g_ui->log) g_ui->log(b); else { fputs(b, stderr); fputc('\n', stderr); }
}

/* ------------------------------------------------------------------ packet queue */
typedef struct pnode { AVPacket *p; struct pnode *next; } pnode;
typedef struct { pnode *head, *tail; int count; size_t bytes; } pqueue;

typedef struct {
    /* shared state */
    LightLock lock;
    int quit, reader_eof, decoder_done, audio_done, seek_req, reader_parked, decoder_parked, audio_parked;
    int mvd_reset, mvd_dirty;    /* main requests reset while parked; decoder owns MVD calls */
    Result mvd_init_result;
    int seek_serial;             /* main-thread-owned generation, zero means running */
    int fatal;                   /* atomic worker allocation/decoder failure */
    u32 mvd_work_size;
    int c2d_ok;
    double seek_to;
    int reader_err;
    pqueue vq, aq;              /* read ahead, not decoded yet */
    pqueue pv, pa;              /* already decoded, kept for seeking back without the network */
    size_t cap_ahead, cap_past; /* byte budgets of the two (from the free heap at start) */

    AVFormatContext *fmt;
    int vidx, aidx;
    double vtb, atb, frame_interval;            /* time bases */
    double start_time;

    /* video */
    int n3ds;
    AVCodecParameters *vpar;
    int mvd_ok, mvd_first, need_key;
    int sw_ok, sw_reset, sw_eof_sent, sw_base_skip_loop;
    AVCodecContext *vctx;
    AVFrame *vframe;
    AVFrame *y2r_frame;
    sw_video_geom sw_geom;
    u8 *sw_yuv; size_t sw_yuv_cap;
    int y2r_ok, y2r_active, y2r_slot;
    Handle y2r_event;
    double y2r_pts;
    u64 y2r_t0;
    int nread, low_heap;
    int pw, ph;                 /* padded coded size */
    int ow, oh;                 /* MVD output size */
    int vis_w, vis_h, ox, oy;   /* visible area on screen */
    int src_w, src_h;           /* size of the frames in the ring */
    int scr_w;                  /* top screen width: 400, or 800 in wide mode */
    int pic_w, pic_h;           /* the picture inside the decoded frame (MVD may shrink it) */
    u8 *mvd_in; size_t mvd_in_cap;
    u8 *mvd_out;
    u8 *mvd_render_buffer[2];   /* alternate private DMA targets across render calls */
    unsigned mvd_render_index, mvd_busy_output;
    u16 mark_value[4];
    unsigned mark_serial;
    MVDSTD_Config cfg;
    double pts_list[48]; int npts;
    u16 *ring[VRING]; double ring_pts[VRING]; u32 ring_hash[VRING];
    int nslot;                  /* ring slots allocated (<= VRING); one stays free for the GPU */
    int r_head, r_count;
    int avcc, nal_len, avcc_has_parameters;
    double catchup_clock;       /* published under lock; NAN outside active playback */
    u64 last_key_scan;          /* decoder-owned */
    unsigned gpu_busy;         /* main-owned count of declined frame submissions */

    /* audio */
    AVCodecContext *actx;
    SwrContext *swr;
    AVChannelLayout swr_layout;
    int swr_rate, swr_format;
    AVFrame *aframe;
    int rate;
    ndspWaveBuf wb[NBUF];
    s16 *wbdata;
    double wb_pts[NBUF];
    double clock_last;              /* audio clock never steps back by small amounts */
    int q_head, q_tail;         /* submitted range [q_head, q_tail) */
    int fill;                   /* frames already in wb[q_tail] */
    double next_apts;           /* pts of the next sample to be written */
    int key_wait;               /* after a seek: audio waits until the video's first keyframe is known */
    double audio_from;          /* ... and audio before that keyframe is dropped (< -1e8: off) */
    double last_end_pts;
    int ndsp_ok, audio_timed;
    int dphase;                     /* atomic: decoder phase and watchdog */
    int frames_out;                 /* atomic: decoder increments, main observes */
    int render_fail, nproc, npkt_v, shown, skipped;
    unsigned partial_packets, submitted_pictures;
    u32 last_hash; int fc_drawn, fc_new, fc_dec0, fps_drawn, fps_new, fps_dec; u64 fps_t;
    int loops, nblit; u64 work_sum, work_max, blit_sum, blit_max, vbl_sum;   /* debug timing */
    double last_cpts, dp_min, dp_max, dc_min, dc_max, prev_clock; char ptslog[400]; int nptslog;
    int nsig; u8 sig[SIG_N][16]; float sig_pts[SIG_N];
    Result last_r, last_rr;
    int drain, eof_drained, n_proc_out, n_render_out, n_drain_out;   /* MVD output bookkeeping */

    /* GPU display (like Core-2-Extreme's player): the full-size decoded frame is copied into
     * tiled RGB565 textures (at most 1024x1024 each) and drawn scaled with linear filtering */
    C3D_RenderTarget *target;
    int ntx, nty, tx[4], ty[4], tw[4], th[4];       /* tile grid over the padded picture */
    C3D_Tex rtex[16];           /* the frame on screen, rearranged by the GPU's transfer engine */
    u16 *stage;                 /* tile columns cut out of the frame (contiguous), per tile */
    Tex3DS_SubTexture rsub[16];
    int stex_ok, srows, gpu_ok;
    int cleared, sub_prev_rows;
    u64 cp_sum, cp_max, dec_sum, dec_max; int ncp, ndec;   /* debug timing: frame copy, packet decode */
    double av_sum, av_min, av_max; int nav;               /* debug: audio clock minus shown frame time */
    int late_ms;                /* atomic, signed milliseconds; ARM11 cannot atomically share a double */
    int catching_up, n_skipped_dec;
    C3D_Tex stex;               /* subtitle text, 512x128 RGBA8 */
} vp_ctx;

static int state_load(const int *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void state_store(int *p, int value) { __atomic_store_n(p, value, __ATOMIC_RELEASE); }
static void late_set(vp_ctx *c, double seconds)
{
    if (!isfinite(seconds)) seconds = 0;
    if (seconds > 60) seconds = 60;
    if (seconds < -60) seconds = -60;
    state_store(&c->late_ms, (int)(seconds * 1000));
}
enum { WORKER_FAILED = 1, MVD_STALLED };

static void worker_fail(vp_ctx *c)
{
    state_store(&c->fatal, WORKER_FAILED);
}
static int seek_pending(vp_ctx *c)
{
    return __atomic_load_n(&c->seek_req, __ATOMIC_ACQUIRE);
}
static void pq_push(vp_ctx *c, pqueue *q, AVPacket *p)
{
    pnode *n = malloc(sizeof *n);
    if (!n) { av_packet_free(&p); worker_fail(c); return; }
    n->p = p; n->next = NULL;
    LightLock_Lock(&c->lock);
    if (q->tail) q->tail->next = n; else q->head = n;
    q->tail = n;
    q->count++;
    q->bytes += p->size + PKT_OVERHEAD;
    LightLock_Unlock(&c->lock);
}
static AVPacket *pq_pop(vp_ctx *c, pqueue *q)
{
    LightLock_Lock(&c->lock);
    pnode *n = q->head;
    AVPacket *p = NULL;
    if (n) {
        q->head = n->next;
        if (!q->head) q->tail = NULL;
        q->count--;
        q->bytes -= n->p->size + PKT_OVERHEAD;
        p = n->p;
        free(n);
    }
    LightLock_Unlock(&c->lock);
    return p;
}
/* packet time in seconds on the player's clock (pts, else dts) */
static double pkt_time(const vp_ctx *c, const AVPacket *p, double tb)
{
    int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
    return ts != AV_NOPTS_VALUE ? ts * tb - c->start_time : -1;
}
/* keep a decoded packet for seeking back; the oldest kept ones go when over budget */
static void past_keep(vp_ctx *c, pqueue *q, AVPacket *p)
{
    pq_push(c, q, p);
    for (;;) {
        LightLock_Lock(&c->lock);
        int over = c->pv.bytes + c->pa.bytes > c->cap_past;
        pqueue *o = NULL;
        if (over) {   /* drop from whichever stream reaches further back */
            if (!c->pa.head) o = &c->pv;
            else if (!c->pv.head) o = &c->pa;
            else o = pkt_time(c, c->pv.head->p, c->vtb) <= pkt_time(c, c->pa.head->p, c->atb) ? &c->pv : &c->pa;
        }
        LightLock_Unlock(&c->lock);
        if (!o) break;
        AVPacket *d = pq_pop(c, o);
        if (!d) break;
        av_packet_free(&d);
    }
}
static void pq_clear(vp_ctx *c, pqueue *q)
{
    AVPacket *p;
    while ((p = pq_pop(c, q))) av_packet_free(&p);
}
static double pq_span(vp_ctx *c, pqueue *q, double tb)
{
    double r = 0;
    LightLock_Lock(&c->lock);
    if (q->head && q->tail && q->head->p->dts != AV_NOPTS_VALUE && q->tail->p->dts != AV_NOPTS_VALUE)
        r = (q->tail->p->dts - q->head->p->dts) * tb;
    LightLock_Unlock(&c->lock);
    return r;
}

/* ------------------------------------------------------------------ helpers */
static char *url_join(const char *base, const char *rel)
{
    CURLU *u = curl_url();
    char *result = NULL, *copy = NULL;
    if (u && !curl_url_set(u, CURLUPART_URL, base, 0) &&
        !curl_url_set(u, CURLUPART_URL, rel, 0) &&
        !curl_url_get(u, CURLUPART_URL, &result, 0))
        copy = strdup(result);
    curl_free(result);
    curl_url_cleanup(u);
    return copy;
}

static int attr_int(const char *line, const char *key)
{
    const char *p = strstr(line, key);
    return p ? atoi(p + strlen(key)) : 0;
}
static int attr_str(const char *line, const char *key, char *out, size_t cap)
{
    const char *p = strstr(line, key);
    out[0] = 0;
    if (!p) return 0;
    p += strlen(key);
    size_t n = 0;
    if (*p == '"') { p++; while (*p && *p != '"' && n + 1 < cap) out[n++] = *p++; }
    else while (*p && *p != ',' && *p != '\r' && *p != '\n' && n + 1 < cap) out[n++] = *p++;
    out[n] = 0;
    return 1;
}

/* For an HLS master playlist, choose one H.264 variant up to vp_max_h (480p, or
 * 720p; MVD can not do 1080p) and build a small master that only
 * contains it (and its audio rendition), so ffmpeg does not probe every
 * quality level. Returns a URL to open (data: or http) or NULL = use as is. */
static char *hls_choose(const char *url)
{
    long st = 0;
    const char *base = vp_master_url && vp_master_url[0] ? vp_master_url : url;
    char *txt = vp_master_text ? strdup(vp_master_text) : vp_fetch_text(url, &st);
    if (!txt) return NULL;
    if (!strstr(txt, "#EXT-X-STREAM-INF")) {
        free(txt);
        return vp_master_text && strcmp(base, url) ? strdup(base) : NULL;
    }
    char *audio_txt = strdup(txt);
    if (!audio_txt) { free(txt); return NULL; }
    char best_uri[2048] = "", best_audio[128] = "";
    int best_score = -1, best_bw = 0;
    char *save = NULL;
    char *line = strtok_r(txt, "\n", &save);
    char inf[1024] = "";
    int have_inf = 0;
    /* first pass: variants */
    while (line) {
        size_t L = strlen(line);
        if (L && line[L - 1] == '\r') line[L - 1] = 0;
        if (!strncmp(line, "#EXT-X-STREAM-INF:", 18)) { snprintf(inf, sizeof inf, "%s", line); have_inf = 1; }
        else if (have_inf && line[0] && line[0] != '#') {
            char codecs[256], res[32], audio[128];
            attr_str(inf, "CODECS=", codecs, sizeof codecs);
            attr_str(inf, "RESOLUTION=", res, sizeof res);
            attr_str(inf, "AUDIO=", audio, sizeof audio);
            int bw = attr_int(inf, "BANDWIDTH=");
            int w = 0, h = 0;
            if (res[0]) sscanf(res, "%dx%d", &w, &h);
            int h264 = !codecs[0] || strstr(codecs, "avc1") || strstr(codecs, "avc3");
            int bad = strstr(codecs, "hvc1") || strstr(codecs, "hev1") || strstr(codecs, "av01") || strstr(codecs, "vp09") || strstr(codecs, "dvh");
            if (h264 && !bad) {
                /* prefer the largest variant up to vp_max_h; otherwise the smallest one */
                int fits = !h || ani_variant_fits(w, h, vp_max_h);
                int score = (h && fits) ? 100000 + h : (h ? 50000 - h : 1000 + bw / 1000);
                if (score > best_score || (score == best_score && bw > best_bw)) {
                    best_score = score; best_bw = bw;
                    snprintf(best_uri, sizeof best_uri, "%s", line);
                    snprintf(best_audio, sizeof best_audio, "%s", audio);
                }
            }
            have_inf = 0;
        }
        line = strtok_r(NULL, "\n", &save);
    }
    free(txt);
    if (!best_uri[0]) { free(audio_txt); vp_log("hls: no H.264 variant in master playlist"); return NULL; }
    char *vuri = url_join(base, best_uri);
    if (!vuri) { free(audio_txt); return NULL; }
    vp_log("hls: picked variant (score %d, %d bps)", best_score, best_bw);
    if (!best_audio[0]) { free(audio_txt); return vuri; }

    /* the variant has a separate audio rendition: find its URI */
    txt = audio_txt;
    char aurl[2048] = "";
    if (txt) {
        save = NULL;
        line = strtok_r(txt, "\n", &save);
        int best_def = -1;
        while (line) {
            if (!strncmp(line, "#EXT-X-MEDIA:", 13) && strstr(line, "TYPE=AUDIO")) {
                char grp[128], u[2048];
                attr_str(line, "GROUP-ID=", grp, sizeof grp);
                if (!strcmp(grp, best_audio) && attr_str(line, "URI=", u, sizeof u) && u[0]) {
                    int def = strstr(line, "DEFAULT=YES") ? 1 : 0;
                    if (def > best_def) { best_def = def; snprintf(aurl, sizeof aurl, "%s", u); }
                }
            }
            line = strtok_r(NULL, "\n", &save);
        }
        free(txt);
    }
    if (!aurl[0]) return vuri;   /* audio is muxed into the variant */
    char *aabs = url_join(base, aurl);
    if (!aabs) { free(vuri); return NULL; }
    size_t cap = strlen(vuri) + strlen(aabs) + 512;
    char *m3u = malloc(cap);
    snprintf(m3u, cap,
             "#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"a\",NAME=\"a\",DEFAULT=YES,AUTOSELECT=YES,URI=\"%s\"\n"
             "#EXT-X-STREAM-INF:BANDWIDTH=%d,AUDIO=\"a\"\n%s\n", aabs, best_bw ? best_bw : 1000000, vuri);
    free(vuri); free(aabs);
    size_t len = strlen(m3u);
    size_t b64 = AV_BASE64_SIZE(len);
    char *out = malloc(64 + b64);
    strcpy(out, "data:application/vnd.apple.mpegurl;base64,");
    av_base64_encode(out + strlen(out), b64, (const uint8_t *)m3u, len);
    free(m3u);
    return out;
}

static int interrupt_cb(void *u) { return vp_net_should_abort(); }

/* ------------------------------------------------------------------ audio */
static void audio_reclaim(vp_ctx *c)
{
    while (c->q_head != c->q_tail && c->wb[c->q_head].status == NDSP_WBUF_DONE)
        c->q_head = (c->q_head + 1) % NBUF;
}
static int audio_queued(vp_ctx *c) { return (c->q_tail - c->q_head + NBUF) % NBUF; }
typedef struct {
    double clock, ahead;
    int free_slots, pending;
} audio_playhead;

static audio_playhead audio_position(vp_ctx *c)
{
    LightLock_Lock(&c->lock);
    audio_reclaim(c);
    int queued = audio_queued(c);
    audio_playhead position = {
        .clock = queued ? c->clock_last : c->last_end_pts,
        .free_slots = NBUF - 1 - queued,
        .pending = queued != 0,
    };
    if (queued) {
        /* Like Video Player for 3DS, count actual PCM still queued. Resolve
         * the playing buffer by NDSP sequence, so a partially played buffer
         * and the QUEUED -> PLAYING transition cannot count twice. */
        u16 seq = ndspChnGetWaveBufSeq(AUD_CH);
        u32 pos = ndspChnGetSamplePos(AUD_CH);
        int playing = -1;
        if (seq && seq == ndspChnGetWaveBufSeq(AUD_CH)) {
            for (int i = c->q_head; i != c->q_tail; i = (i + 1) % NBUF) {
                if (c->wb[i].sequence_id == seq && pos <= c->wb[i].nsamples) {
                    playing = i;
                    break;
                }
            }
        }
        unsigned remaining = 0;
        for (int i = playing >= 0 ? playing : c->q_head; i != c->q_tail; i = (i + 1) % NBUF)
            remaining += c->wb[i].nsamples;
        if (playing >= 0) {
            remaining -= pos;
            /* Use the playing buffer's endpoint. Later buffers may cross
             * a timestamp discontinuity while these samples are sounding. */
            unsigned left = c->wb[playing].nsamples - pos;
            double end = c->wb_pts[playing] + (double)c->wb[playing].nsamples / c->rate;
            position.clock = end - (double)left / c->rate;
        }
        position.ahead = (double)remaining / c->rate;
    }
    if (position.clock < c->clock_last && c->clock_last - position.clock < 0.25)
        position.clock = c->clock_last;
    c->clock_last = position.clock;
    LightLock_Unlock(&c->lock);
    return position;
}
static int audio_free_slots(vp_ctx *c)
{
    LightLock_Lock(&c->lock);
    audio_reclaim(c);
    int f = (NBUF - 1) - audio_queued(c);
    LightLock_Unlock(&c->lock);
    return f;
}
static void audio_submit(vp_ctx *c)
{
    if (!c->fill) return;
    ndspWaveBuf *b = &c->wb[c->q_tail];
    b->nsamples = c->fill;
    DSP_FlushDataCache(b->data_pcm16, c->fill * 4);
    LightLock_Lock(&c->lock);
    c->last_end_pts = c->wb_pts[c->q_tail] + (double)c->fill / c->rate;
    ndspChnWaveBufAdd(AUD_CH, b);
    c->q_tail = (c->q_tail + 1) % NBUF;
    LightLock_Unlock(&c->lock);
    c->fill = 0;
}
/* append decoded samples; returns 0 when the queue is full (try again later) */
static int audio_room(vp_ctx *c)
{
    LightLock_Lock(&c->lock);
    audio_reclaim(c);
    int ok = audio_queued(c) < NBUF - 1;
    LightLock_Unlock(&c->lock);
    return ok;
}
static void audio_write(vp_ctx *c, const s16 *pcm, int frames)
{
    while (frames > 0) {
        while (!audio_room(c) && !state_load(&c->quit) && !seek_pending(c)) svcSleepThread(4000000);
        if (state_load(&c->quit) || seek_pending(c)) return;
        if (c->fill == 0) c->wb_pts[c->q_tail] = c->next_apts;
        int n = BUF_FRAMES - c->fill;
        if (n > frames) n = frames;
        s16 *dst = c->wb[c->q_tail].data_pcm16 + c->fill * 2;
        memcpy(dst, pcm, n * 4);
        if (vp_gain != 100) {   /* louder than decoded: scale and clip (quiet streams) */
            int g = vp_gain * 1024 / 100;
            for (int i = 0; i < n * 2; i++) {
                int v = (dst[i] * g) >> 10;
                dst[i] = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
            }
        }
        c->fill += n; pcm += n * 2; frames -= n;
        c->next_apts += (double)n / c->rate;
        if (c->fill == BUF_FRAMES) audio_submit(c);
    }
}
/* A stream header may describe only the AAC core rate. The decoded frame
 * carries the actual PCM rate (including SBR) and channel layout. */
static int audio_configure(vp_ctx *c, const AVFrame *f)
{
    int rate = f->sample_rate > 0 ? f->sample_rate : c->actx->sample_rate;
    const AVChannelLayout *layout = f->ch_layout.nb_channels ? &f->ch_layout : &c->actx->ch_layout;
    if (c->swr && rate == c->swr_rate && f->format == c->swr_format &&
        !av_channel_layout_compare(layout, &c->swr_layout)) return 1;

    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    swr_free(&c->swr);
    av_channel_layout_uninit(&c->swr_layout);
    if (av_channel_layout_copy(&c->swr_layout, layout) < 0 ||
        swr_alloc_set_opts2(&c->swr, &stereo, AV_SAMPLE_FMT_S16, c->rate,
                            &c->swr_layout, f->format, rate, 0, NULL) < 0 ||
        swr_init(c->swr) < 0) {
        vp_log("audio resampler setup failed");
        worker_fail(c);
        return 0;
    }
    c->swr_rate = rate;
    c->swr_format = f->format;
    c->audio_timed = 0;
    if (vp_debug) vp_log("audio PCM: decoded %d Hz, DSP %d Hz, channels %d", rate, c->rate, layout->nb_channels);
    return 1;
}

static void audio_convert(vp_ctx *c, const AVFrame *f)
{
    if (!c->swr) return;
    int samples = f ? f->nb_samples : 0;
    int maxout = swr_get_out_samples(c->swr, samples);
    if (maxout < 0 || (size_t)maxout > (SIZE_MAX - 64) / 4) { worker_fail(c); return; }
    if (!maxout) return;
    s16 *tmp = malloc((size_t)maxout * 4 + 64);
    if (!tmp) { worker_fail(c); return; }
    uint8_t *outp[1] = { (uint8_t *)tmp };
    const uint8_t **in = f ? (const uint8_t **)f->extended_data : NULL;
    int got = swr_convert(c->swr, outp, maxout, in, samples);
    if (got > 0) audio_write(c, tmp, got);
    else if (got < 0) worker_fail(c);
    free(tmp);
}

static void audio_decode(vp_ctx *c, AVPacket *p)
{
    if (avcodec_send_packet(c->actx, p) < 0) return;
    while (!state_load(&c->quit) && !seek_pending(c) && !state_load(&c->fatal) &&
           avcodec_receive_frame(c->actx, c->aframe) == 0) {
        AVFrame *f = c->aframe;
        if (!audio_configure(c, f)) return;
        int64_t ts = f->best_effort_timestamp;
        if (ts != AV_NOPTS_VALUE) {
            double delayed = (double)swr_get_delay(c->swr, c->rate) / c->rate;
            double t = ts * c->atb - c->start_time - delayed;
            /* Anchor the first real PCM and re-anchor at timestamp gaps.
             * Small rounding jitter stays on the continuous sample clock. */
            if (!c->audio_timed || fabs(t - c->next_apts) > 0.02) {
                audio_submit(c);
                c->next_apts = t;
                c->audio_timed = 1;
            }
        }
        audio_convert(c, f);
    }
}

/* decode one queued audio packet; 0 = none queued. After a seek the picture can only start at the
 * next keyframe (with these HLS streams up to a whole segment after the target), so audio before
 * it is dropped and both start there together. */
static int audio_step(vp_ctx *c)
{
    AVPacket *p = pq_pop(c, &c->aq);
    if (!p) return 0;
    if (c->audio_from > -1e8) {
        int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
        if (ts != AV_NOPTS_VALUE) {
            double t = ts * c->atb - c->start_time, d = p->duration > 0 ? p->duration * c->atb : 0;
            if (t + d <= c->audio_from) { past_keep(c, &c->pa, p); return 1; }
        }
        c->audio_from = -1e9;
    }
    audio_decode(c, p);
    past_keep(c, &c->pa, p);
    return 1;
}

/* ------------------------------------------------------------------ video (MVD) */
static int round_up16(int v) { return (v + 15) & ~15; }

/* Even libctru init can enter an unbounded BUSY loop on failure. Isolate that
 * call before handing the service to the decoder. Never free live state. */
static void mvd_init_thread(void *arg)
{
    vp_ctx *c = arg;
    c->mvd_init_result = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264,
                                   MVD_OUTPUT_BGR565, c->mvd_work_size, NULL);
}
static Result mvd_init_bounded(vp_ctx *c, u32 need)
{
    c->mvd_work_size = need;
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    Thread init = threadCreate(mvd_init_thread, c, 32 * 1024, prio, -2, false);
    if (!init) return -1;
    if (threadJoin(init, 8000000000ULL) != 0) {
        svcExitProcess();
        for (;;) svcSleepThread(1000000000LL);
    }
    threadFree(init);
    return c->mvd_init_result;
}

static int init_h264_bitstream_info(vp_ctx *c)
{
    c->need_key = 1;
    c->avcc = c->vpar->extradata && c->vpar->extradata_size > 0 && c->vpar->extradata[0] == 1;
    if (c->avcc && !avcc_config_valid(c->vpar->extradata, (size_t)c->vpar->extradata_size)) {
        vp_log("invalid AVC configuration");
        return -1;
    }
    c->nal_len = c->avcc ? (c->vpar->extradata[4] & 3) + 1 : 0;
    if (c->avcc) {
        const u8 *ex = c->vpar->extradata;
        size_t off = 6, len;
        const u8 *nal;
        unsigned sps = ex[5] & 31;
        for (unsigned i = 0; i < sps; i++)
            avcc_next_nal(ex, c->vpar->extradata_size, &off, 2, &nal, &len);
        c->avcc_has_parameters = sps && ex[off];
    }
    return 0;
}

static int video_setup_textures(vp_ctx *c, int max_slots, size_t frame_bytes, int pad_bytes)
{
    c->ntx = c->nty = 1;
    c->tx[0] = c->ty[0] = 0;
    for (c->tw[0] = 8; c->tw[0] < c->src_w; c->tw[0] <<= 1) ;
    for (c->th[0] = 8; c->th[0] < c->src_h; c->th[0] <<= 1) ;
    c->nslot = 0;
    for (int i = 0; i < max_slots && i < VRING; i++) {
        c->ring[i] = linearAlloc(frame_bytes + (size_t)pad_bytes);
        if (!c->ring[i]) break;
        c->nslot++;
    }
    c->stage = c->tw[0] != c->src_w ? linearAlloc((size_t)c->tw[0] * c->src_h * 2) : NULL;
    if (c->tw[0] != c->src_w && !c->stage) { vp_log("no linear memory for the tile buffer"); return -1; }
    {
        int n = 0;
        for (int a = 0; a < c->nty; a++)
            for (int b = 0; b < c->ntx; b++, n++) {
                C3D_Tex *t = &c->rtex[n];
                if (!C3D_TexInit(t, c->tw[b], c->th[a], GPU_RGB565)) { vp_log("no linear memory for the picture"); return -1; }
                C3D_TexSetFilter(t, GPU_LINEAR, GPU_LINEAR);
                C3D_TexSetWrap(t, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
            }
    }
    if (c->nslot < 3) { vp_log("no memory for frames (%d slots, linear free %lu KB)", c->nslot, linearSpaceFree() / 1024); return -1; }
    {   /* what of each tile is picture (the rest is padding) */
        int w = c->pic_w, h = c->pic_h, n = 0;
        for (int a = 0; a < c->nty; a++)
            for (int b = 0; b < c->ntx; b++, n++) {
                int uw = w - c->tx[b], uh = h - c->ty[a];
                if (uw > c->tw[b]) uw = c->tw[b];
                if (uh > c->th[a]) uh = c->th[a];
                if (uw < 0) uw = 0;
                if (uh < 0) uh = 0;
                Tex3DS_SubTexture *st = &c->rsub[n];
                st->width = uw; st->height = uh;
                st->left = 0; st->top = 1.0f;
                st->right = (float)uw / c->tw[b];
                st->bottom = 1.0f - (float)uh / c->th[a];
            }
    }
    return 0;
}

static void free_video_buffers(vp_ctx *c)
{
    for (unsigned i = 0; i < 2; i++) {
        if (c->mvd_render_buffer[i]) { linearFree(c->mvd_render_buffer[i]); c->mvd_render_buffer[i] = NULL; }
    }
    for (int i = 0; i < VRING; i++) {
        if (c->ring[i]) { linearFree(c->ring[i]); c->ring[i] = NULL; }
    }
    if (c->stage) { linearFree(c->stage); c->stage = NULL; }
    for (int n = 0; n < c->ntx * c->nty; n++) {
        if (c->rtex[n].data) { C3D_TexDelete(&c->rtex[n]); memset(&c->rtex[n], 0, sizeof c->rtex[n]); }
    }
    c->nslot = 0;
    c->ntx = c->nty = 0;
}

static int video_setup_mvd(vp_ctx *c, int w, int h)
{
    /* MVD's output is at most 1024 x 480. Its scaler drops whole lines (stair steps, rows one step
     * above black in dark scenes when it shrinks a lot), so up to that size it decodes at full size
     * and the GPU scales, with filtering. Larger video is shrunk by MVD first, to exactly half
     * where possible. */
    if (c->pw > 1024 || c->ph > 480) {
        double f = fmin(640.0 / c->pw, 360.0 / c->ph);   /* 1280x720 -> 640x352 */
        c->ow = (((int)(c->pw * f)) + 15) & ~15;
        if (c->ow > 1024) c->ow = 1024;
        c->oh = (int)(c->ph * f) & ~15;
        c->pic_w = w * c->ow / c->pw; c->pic_h = h * c->oh / c->ph;
    } else {
        c->ow = c->pw; c->oh = c->ph;
        c->pic_w = w; c->pic_h = h;
    }

    if (c->ow < 16 || c->oh < 16 || c->pic_w <= 0 || c->pic_h <= 0 ||
        c->vis_w <= 0 || c->vis_h <= 0) {
        vp_log("unsupported video geometry"); return -1;
    }

    int mbs = (c->pw / 16) * (c->ph / 16), lvl = c->vpar->level;
    int dpb = lvl > 0 && lvl <= 30 ? 8100 : lvl == 31 ? 18000 : lvl == 32 ? 20480 :
              (lvl == 40 || lvl == 41) ? 32768 : 34816;
    int refs = dpb / mbs; if (refs > 16) refs = 16; if (refs < 1) refs = 1;
    u32 need = (u32)mbs * 384 * (refs + 1); need += need / 6; need += 0x2000;
    if (need < MVD_DEFAULT_WORKBUF_SIZE) need = MVD_DEFAULT_WORKBUF_SIZE;
    vp_log("mvd work buffer %lu KB (level %d, %d refs, linear free %lu KB)", (unsigned long)(need >> 10), lvl, refs,
           (unsigned long)(linearSpaceFree() >> 10));
    Result r = mvd_init_bounded(c, need);
    if (r) {
        vp_log("mvdstdInit failed: %08lx (needed %lu KB, linear free %lu KB)", r, (unsigned long)(need >> 10),
               linearSpaceFree() / 1024);
        return -1;
    }
    c->mvd_ok = 1;
    c->src_w = c->ow; c->src_h = c->oh;
    size_t frame_bytes = (size_t)c->ow * c->oh * 2;
    for (unsigned i = 0; i < 2; i++) {
        c->mvd_render_buffer[i] = linearAlloc(frame_bytes + 4096);
        if (!c->mvd_render_buffer[i]) {
            vp_log("no linear memory for MVD render buffers");
            mvdstdExit(); c->mvd_ok = 0;
            free_video_buffers(c);
            return -1;
        }
    }
    if (video_setup_textures(c, VRING, frame_bytes, 4096) < 0) {
        mvdstdExit(); c->mvd_ok = 0;
        free_video_buffers(c);
        return -1;
    }
    c->mvd_out = (u8 *)c->ring[0];
    mvdstdGenerateDefaultConfig(&c->cfg, c->pw, c->ph, c->ow, c->oh, NULL, NULL, NULL);
    c->mvd_first = 1;
    vp_log("video %dx%d -> %dx%d on screen (mvd out %dx%d, %dx%d tiles, %d slots, %s)", w, h, c->vis_w, c->vis_h, c->ow, c->oh,
           c->ntx, c->nty, c->nslot, c->avcc ? "mp4/avcC" : "annex-b");
    return 0;
}

static int video_setup_sw(vp_ctx *c, int w, int h, AVStream *st)
{
    if (sw_video_compute_geom(w, h, c->n3ds, &c->sw_geom) < 0) {
        vp_log("unsupported software video geometry %dx%d", w, h);
        return -1;
    }
    const AVCodec *vc = avcodec_find_decoder(c->vpar->codec_id);
    if (!vc) { vp_log("H.264 software decoder not built"); return -1; }
    c->vctx = avcodec_alloc_context3(vc);
    if (!c->vctx) return -1;
    c->vctx->pkt_timebase = st->time_base;
    if (avcodec_parameters_to_context(c->vctx, c->vpar) < 0) {
        avcodec_free_context(&c->vctx);
        return -1;
    }
    c->vctx->flags2 |= AV_CODEC_FLAG2_FAST;
    c->sw_base_skip_loop = !c->n3ds ? AVDISCARD_ALL : AVDISCARD_DEFAULT;
    c->vctx->skip_loop_filter = c->sw_base_skip_loop;
    c->vctx->thread_count = 1;
    if (avcodec_open2(c->vctx, vc, NULL) < 0) {
        avcodec_free_context(&c->vctx);
        vp_log("avcodec_open2 failed for video");
        return -1;
    }
    c->vframe = av_frame_alloc();
    c->y2r_frame = av_frame_alloc();
    if (!c->vframe || !c->y2r_frame) {
        av_frame_free(&c->vframe);
        av_frame_free(&c->y2r_frame);
        avcodec_free_context(&c->vctx);
        return -1;
    }
    c->y2r_active = 0;
    c->y2r_slot = -1;
    c->pic_w = c->sw_geom.pic_w;
    c->pic_h = c->sw_geom.pic_h;
    c->src_w = c->sw_geom.src_w;
    c->src_h = c->sw_geom.src_h;
    c->ow = c->src_w;
    c->oh = c->src_h;

    if (R_SUCCEEDED(y2rInit())) {
        Y2RU_StopConversion();
        if (R_SUCCEEDED(Y2RU_SetTransferEndInterrupt(true)) &&
            R_SUCCEEDED(Y2RU_GetTransferEndEvent(&c->y2r_event))) {
            c->y2r_ok = 1;
        } else {
            if (c->y2r_event) { svcCloseHandle(c->y2r_event); c->y2r_event = 0; }
            y2rExit();
        }
    }
    if (!c->y2r_ok) vp_log("y2r:u unavailable; using C YUV->RGB565 fallback");

    c->sw_yuv_cap = (size_t)c->src_w * c->src_h * 3 / 2;
    c->sw_yuv = linearAlloc(c->sw_yuv_cap + 64);
    if (!c->sw_yuv) {
        vp_log("no linear memory for SW YUV buffer");
        return -1;
    }

    size_t frame_bytes = (size_t)c->src_w * c->src_h * 2;
    if (video_setup_textures(c, 4, frame_bytes, 4096) < 0) {
        free_video_buffers(c);
        return -1;
    }
    c->sw_ok = 1;
    vp_log("video %dx%d -> %dx%d on screen (SW%s %dx%d, %d slots, %s)", w, h, c->vis_w, c->vis_h,
           c->y2r_ok ? "+Y2R" : "+C", c->src_w, c->src_h, c->nslot, c->avcc ? "mp4/avcC" : "annex-b");
    return 0;
}

static int video_setup(vp_ctx *c, AVStream *st)
{
    int w = c->vpar->width, h = c->vpar->height;
    if (w <= 0 || h <= 0 || w > 1920 || h > 720) return -1;
    c->pw = round_up16(w); c->ph = round_up16(h);
    /* citro2d draws in 400x240 coordinates on the top screen also in wide mode (the 800 px
     * target just has twice the pixels across), so the layout is the same in both */
    double s = fmin((double)TOP_W / w, (double)TOP_H / h);
    c->vis_w = (int)(w * s) & ~1; c->vis_h = (int)(h * s) & ~1;
    if (c->vis_w > TOP_W) c->vis_w = TOP_W;
    if (c->vis_h > TOP_H) c->vis_h = TOP_H;
    c->ox = (TOP_W - c->vis_w) / 2; c->oy = (TOP_H - c->vis_h) / 2;

    if (init_h264_bitstream_info(c) < 0) return -1;

    if (c->n3ds && video_setup_mvd(c, w, h) == 0) return 0;
    if (c->n3ds) vp_log("MVD unavailable, falling back to software video decoder");
    return video_setup_sw(c, w, h, st);
}


static u8 *mvd_buf(vp_ctx *c, size_t need)
{
    if (need > c->mvd_in_cap) {
        if (c->vctx) avcodec_free_context(&c->vctx);
    if (c->vframe) av_frame_free(&c->vframe);
    if (c->y2r_frame) av_frame_free(&c->y2r_frame);
    if (c->y2r_event) { svcCloseHandle(c->y2r_event); c->y2r_event = 0; }
    if (c->y2r_ok) { y2rExit(); c->y2r_ok = 0; }
    if (c->sw_yuv) linearFree(c->sw_yuv);
    if (c->mvd_in) linearFree(c->mvd_in);
        if (need > SIZE_MAX - 65536) { c->mvd_in = NULL; c->mvd_in_cap = 0; return NULL; }
        c->mvd_in_cap = need + 65536;
        c->mvd_in = linearAlloc(c->mvd_in_cap);
        if (!c->mvd_in) c->mvd_in_cap = 0;
    }
    return c->mvd_in;
}

static size_t put_nal(u8 *dst, const u8 *src, size_t n)
{
    dst[0] = 0; dst[1] = 0; dst[2] = 1;
    memcpy(dst + 3, src, n);
    return n + 3;
}

static void pts_insert(vp_ctx *c, double t)
{
    if (c->npts == 48) { memmove(c->pts_list, c->pts_list + 1, 47 * sizeof(double)); c->npts--; }
    int i = c->npts;
    while (i > 0 && c->pts_list[i - 1] > t) { c->pts_list[i] = c->pts_list[i - 1]; i--; }
    c->pts_list[i] = t;
    c->npts++;
}
#define PTS_UNSET (-1000.0)
static double pts_take_min(vp_ctx *c);
/* lock held: give the first n queued frames (display order) their timestamps */
static void label_queue(vp_ctx *c, int n)
{
    for (int k = 0; k < n && k < c->r_count; k++) {
        int i = (c->r_head + k) % c->nslot;
        if (c->ring_pts[i] != PTS_UNSET) continue;
        double t = c->npts ? pts_take_min(c) : -1;
        c->ring_pts[i] = t;
        if (vp_debug && t >= 0) {   /* timestamp spacing check */
            double dp = t - c->last_cpts;
            if (c->last_cpts > 0) { if (dp < c->dp_min) c->dp_min = dp; if (dp > c->dp_max) c->dp_max = dp; }
            c->last_cpts = t;
            if (c->nptslog < 16) {
                size_t L = strlen(c->ptslog);
                snprintf(c->ptslog + L, sizeof c->ptslog - L, "%.3f ", t);
                if (++c->nptslog == 16) vp_log("first frame pts: %s", c->ptslog);
            }
        }
    }
}
static double pts_take_min(vp_ctx *c)
{
    if (!c->npts) return -1;
    double t = c->pts_list[0];
    memmove(c->pts_list, c->pts_list + 1, (c->npts - 1) * sizeof(double));
    c->npts--;
    return t;
}

/* marker pixels in the output corners: changed = MVD wrote a picture */
static void mark_lines(vp_ctx *c, int flush)
{
    u16 *o = (u16 *)c->mvd_out; int w = c->src_w, h = c->src_h;
    u16 *px[4] = { o, o + w - 1, o + (h - 1) * w, o + h * w - 1 };
    for (int i = 0; i < 4; i++) {
        u32 a = (u32)px[i] & ~31u;
        if (flush) svcFlushProcessDataCache(CUR_PROCESS_HANDLE, a, 32);
        else svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, a, 32);
    }
}
static void mvd_target(vp_ctx *c)
{
    LightLock_Lock(&c->lock);
    int slot = (c->r_head + c->r_count) % c->nslot;
    LightLock_Unlock(&c->lock);
    c->mvd_out = (u8 *)c->ring[slot];
    c->cfg.physaddr_outdata0 = osConvertVirtToPhys(c->mvd_out);
}
static void mvd_mark(vp_ctx *c)
{
    u16 *o = (u16 *)c->mvd_out; int w = c->src_w, h = c->src_h;
    /* Different, rotating sentinels prevent a legitimate still/letterboxed
     * picture with four identical corner colors from being counted as no output. */
    u16 seed = (u16)(++c->mark_serial * 0x9e37u);
    c->mark_value[0] = seed ^ 0x1111u;
    c->mark_value[1] = seed ^ 0x5555u;
    c->mark_value[2] = seed ^ 0xaaaau;
    c->mark_value[3] = seed ^ 0xeeeeu;
    o[0] = c->mark_value[0]; o[w - 1] = c->mark_value[1];
    o[(h - 1) * w] = c->mark_value[2]; o[h * w - 1] = c->mark_value[3];
    mark_lines(c, 1);
}
static int mvd_written(void *arg, int busy)
{
    vp_ctx *c = arg;
    u16 *o = (u16 *)c->mvd_out; int w = c->src_w, h = c->src_h;
    mark_lines(c, 0);
    int end_left = o[(h - 1) * w] != c->mark_value[2];
    int end_right = o[h * w - 1] != c->mark_value[3];
    /* While BUSY, a write to the beginning alone can be partial. */
    if (busy) return end_left && end_right;
    return end_left || end_right || o[0] != c->mark_value[0] || o[w - 1] != c->mark_value[1];
}
static int mvd_set_out(vp_ctx *c)
{
    c->cfg.physaddr_outdata0 = osConvertVirtToPhys(c->mvd_out);
    Result r = MVDSTD_SetConfig(&c->cfg);
    if (r != MVD_STATUS_OK) {
        vp_log("mvd output config failed %08lx", r);
        worker_fail(c);
        return 0;
    }
    return 1;
}
static int render_interrupted(void *arg)
{
    vp_ctx *c = arg;
    return state_load(&c->quit) || seek_pending(c) || state_load(&c->fatal);
}

/* Core-2-Extreme's player configures each destination once, then polls the
 * render command without resetting it. Stock libctru's helper calls
 * MVDSTD_SetConfig again on every nonblocking retry. */
extern Handle mvdstdHandle;

static Result mvd_render_step(void *arg)
{
    (void)arg;
    u32 *cmd = getThreadCommandBuffer();
    cmd[0] = IPC_MakeHeader(0x9, 1, 2);
    cmd[1] = 0;
    cmd[2] = IPC_Desc_SharedHandles(1);
    cmd[3] = CUR_PROCESS_HANDLE;
    Result r = svcSendSyncRequest(mvdstdHandle);
    return R_FAILED(r) ? r : (Result)cmd[1];
}

static int mvd_render_one(vp_ctx *c)
{
    if (render_interrupted(c)) return 0;
    mvd_target(c);
    u8 *dst = c->mvd_out;
    c->mvd_render_index ^= 1;
    c->mvd_out = c->mvd_render_buffer[c->mvd_render_index];
    mvd_mark(c);
    if (!mvd_set_out(c)) return 0;
    Result r = MVD_STATUS_BUSY;
    int picture = mvd_poll_picture(c, render_interrupted, mvd_render_step, mvd_written, &r);
    if (render_interrupted(c)) return 0;
    if (picture) {
        /* Publish a CPU copy. The GPU never reads the MVD's private target
         * when the service reports BUSY after writing output. */
        size_t bytes = (size_t)c->src_w * c->src_h * 2;
        svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)c->mvd_out, bytes);
        memcpy(dst, c->mvd_out, bytes);
        svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)dst, bytes);
        c->mvd_out = dst;
        if (r == MVD_STATUS_BUSY) c->mvd_busy_output++;
    } else if (r == MVD_STATUS_BUSY) {
        state_store(&c->fatal, MVD_STALLED);
        vp_log("MVD render stayed busy; stopping before reusing its output slot");
    } else if (r != MVD_STATUS_OK && r != 0) {
        c->last_rr = r;
        if (c->render_fail++ < 5) vp_log("mvd render failed %08lx", r);
    }
    return picture;
}
/* copy the picture in mvd_out into the display queue (waits for a free slot); 0 = quit/seek */
static int mvd_emit(vp_ctx *c)
{
    state_store(&c->dphase, 6);
    if (state_load(&c->quit) || seek_pending(c)) return 0;
    int slot = 0;
    while (slot < c->nslot - 1 && c->ring[slot] != (u16 *)c->mvd_out) slot++;
    {   /* a few points of the picture for the 'new frames' counter */
        u16 *o = (u16 *)c->mvd_out;
        u32 n = c->src_w * c->src_h, h = 2166136261u;
        for (int k = 1; k < 16; k++) {
            u16 *px = o + n / 16 * k + c->src_w / 2;
            svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)px & ~31u, 32);
            h ^= *px; h *= 16777619u;
        }
        c->ring_hash[slot] = h;
    }
    /* no timestamp yet: label_queue gives the smallest pending pts when the display takes it */
    LightLock_Lock(&c->lock);
    c->ring_pts[slot] = PTS_UNSET;
    c->r_count++;
    LightLock_Unlock(&c->lock);
    if (__atomic_fetch_add(&c->frames_out, 1, __ATOMIC_RELAXED) == 0) vp_log("first frame decoded");
    /* the next picture needs a free slot that is not the one on screen: wait for room.
     * Keep the sound going meanwhile: after a seek the audio starts at the target but the video
     * only at the next keyframe, and the display takes frames only when the audio clock reaches
     * them (the audio has its own thread) */
    for (;;) {
        LightLock_Lock(&c->lock);
        int full = c->r_count >= c->nslot - 1;
        LightLock_Unlock(&c->lock);
        if (!full || state_load(&c->quit) || seek_pending(c)) break;
        svcSleepThread(3000000);
    }
    return 1;
}

static int pkt_disposable(vp_ctx *c, const AVPacket *p)
{
    const u8 *d = p->data;
    int n = p->size, slices = 0;
    if (p->flags & AV_PKT_FLAG_KEY) return 0;
    if (c->avcc) {
        size_t o = 0, len;
        const u8 *nal;
        int rc;
        if (!d || n <= 0) return 0;
        while ((rc = avcc_next_nal(d, (size_t)n, &o, c->nal_len, &nal, &len)) == 1) {
            int t = nal[0] & 31;
            if (t == 1) { slices++; if (nal[0] & 0x60) return 0; }
            else if (t != 6 && t != 9 && t != 12) return 0; /* keep parameter sets and IDR */
        }
        if (rc < 0) return 0;
    } else {
        for (int i = 0; i + 3 < n; i++)
            if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
                int t = d[i + 3] & 31;
                if (t == 1) { slices++; if (d[i + 3] & 0x60) return 0; }
                else if (t != 6 && t != 9 && t != 12) return 0;
                i += 3;
            }
    }
    return slices > 0;
}

static void video_decode(vp_ctx *c, AVPacket *p)
{
    if (c->need_key) {
        if (!(p->flags & AV_PKT_FLAG_KEY)) return;
        c->need_key = 0;
    }
    /* Reject explicit midstream configuration changes rather than letting a
     * fixed-size hardware decoder consume a newly sized bitstream. In-band
     * Annex-B SPS changes need separate validation. */
    for (int i = 0; i < p->side_data_elems; i++) {
        const AVPacketSideData *side = &p->side_data[i];
        if (side->type == AV_PKT_DATA_PARAM_CHANGE ||
            (side->type == AV_PKT_DATA_NEW_EXTRADATA &&
             (side->size != (size_t)c->vpar->extradata_size ||
              (side->size && (!c->vpar->extradata || memcmp(side->data, c->vpar->extradata, side->size)))))) {
            vp_log("midstream video configuration changed; refusing stale MVD buffers");
            worker_fail(c); return;
        }
    }
    const u8 *ex = c->vpar->extradata;
    if (c->mvd_first && c->avcc) {
        /* Validate the whole record before passing any parameter set to MVD. */
        size_t ex_size = c->vpar->extradata_size > 0 ? (size_t)c->vpar->extradata_size : 0;
        if (!avcc_config_valid(ex, ex_size)) { worker_fail(c); return; }
        size_t off = 6, len;
        const u8 *nal;
        unsigned cnt = ex[5] & 31;
        for (int k = 0; k < 2; k++) {
            if (k) cnt = ex[off++];
            for (unsigned i = 0; i < cnt; i++) {
                if (avcc_next_nal(ex, ex_size, &off, 2, &nal, &len) != 1) { worker_fail(c); return; }
                if (state_load(&c->quit) || seek_pending(c)) return;
                u8 *b = mvd_buf(c, len + 16);
                if (!b) { worker_fail(c); return; }
                size_t n = put_nal(b, nal, len);
                c->mvd_dirty = 1;
                state_store(&c->dphase, 4);
                Result r = mvdstdProcessVideoFrame(b, n, 0, NULL);
                if (!MVD_CHECKNALUPROC_SUCCESS(r)) { vp_log("mvd: param set rejected %08lx", r); worker_fail(c); return; }
            }
        }
    }
    if (c->mvd_first && !c->avcc && c->vpar->extradata_size > 0) {
        size_t size = c->vpar->extradata_size;
        unsigned params = h264_access_flags(ex, size, 0) & H264_PARAMETERS;
        unsigned prefix = h264_access_flags(p->data, p->size > 0 ? (size_t)p->size : 0, 0);
        if (params == H264_PARAMETERS && (prefix & H264_PARAMETERS) != H264_PARAMETERS) {
            size_t off = 0, len;
            const u8 *nal;
            while (annexb_next_nal(ex, size, &off, &nal, &len) == 1) {
                unsigned type = nal[0] & 31;
                if (type >= 1 && type <= 5) break;
                if (type != 7 && type != 8) continue;
                if (render_interrupted(c)) return;
                u8 *b = mvd_buf(c, len + 16);
                if (!b) { worker_fail(c); return; }
                c->mvd_dirty = 1;
                state_store(&c->dphase, 4);
                Result r = mvdstdProcessVideoFrame(b, put_nal(b, nal, len), 0, NULL);
                if (!MVD_CHECKNALUPROC_SUCCESS(r)) {
                    vp_log("mvd: Annex B parameter set rejected %08lx", r);
                    worker_fail(c);
                    return;
                }
            }
        }
    }
    if (!p->data || p->size <= 0 || (size_t)p->size > (SIZE_MAX - 64) / 2) { worker_fail(c); return; }
    u8 *b = mvd_buf(c, (size_t)p->size * 2 + 64);
    if (!b) { worker_fail(c); return; }
    size_t n = 0;
    if (c->avcc) {
        size_t so = 0, len;
        const u8 *nal;
        int rc;
        while ((rc = avcc_next_nal(p->data, (size_t)p->size, &so, c->nal_len, &nal, &len)) == 1) {
            if (len > c->mvd_in_cap - n || c->mvd_in_cap - n - len < 3) { worker_fail(c); return; }
            n += put_nal(b + n, nal, len);
        }
        if (rc < 0 || !n) { worker_fail(c); return; }
    } else {
        memcpy(b, p->data, p->size);
        n = p->size;
    }
    if (vp_debug && c->npkt_v++ < 2) {
        char t[160]; int k = 0;
        for (size_t i = 0; i + 3 < n && k < 150; i++)
            if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) k += snprintf(t + k, sizeof t - k, "%d ", b[i + 3] & 31);
        t[k] = 0;
        vp_log("pkt %d bytes key=%d nal types: %s", p->size, !!(p->flags & AV_PKT_FLAG_KEY), t);
    }
    /* pictures still pending from the last packet come out first */
    if (c->drain) {
        state_store(&c->dphase, 5);
        for (int drained = 0; !state_load(&c->quit) && !seek_pending(c) && mvd_render_one(c); drained++) {
            if (drained >= 18) { vp_log("MVD produced too many pending pictures"); worker_fail(c); return; }
            c->n_drain_out++;
            if (!mvd_emit(c)) return;
        }
        c->drain = 0;
    }
    if (render_interrupted(c)) return;
    size_t slice = annexb_first_slice(b, n);
    int timestamp_queued = 0;
    int accepted = 0;
    size_t off = 0;
    /* MVD may consume just an AUD or parameter set and leave the picture
     * behind. Keep submitting the verified suffix of this access unit. */
    for (unsigned attempt = 0; off < n && !render_interrupted(c); attempt++) {
        if (attempt >= 128) {
            vp_log("mvd: too many partial input replies");
            worker_fail(c);
            return;
        }
        mvd_target(c);
        mvd_mark(c);
        state_store(&c->dphase, 4);
        if (!mvd_set_out(c)) return;
        c->mvd_dirty = 1;
        MVDSTD_ProcessNALUnitOut nal_out = {0};
        Result r = mvdstdProcessVideoFrame(b, n - off, 0, &nal_out);
        c->nproc++;
        c->last_r = r;
        if (r == MVD_STATUS_BUSY) {
            state_store(&c->fatal, MVD_STALLED);
            vp_log("MVD busy processing video input; stopping before buffer reuse");
            return;
        }
        accepted = MVD_CHECKNALUPROC_SUCCESS(r);
        size_t next = n;
        if (r == MVD_STATUS_INCOMPLETEPROCESSING || (accepted && nal_out.remaining_size)) {
            if (!off) c->partial_packets++;
            size_t resume = annexb_mvd_resume(b, n - off, nal_out.remaining_size);
            if (resume == n - off) {
                vp_log("mvd: invalid partial input (%lu bytes remain of %lu)",
                       (unsigned long)nal_out.remaining_size, (unsigned long)(n - off));
                worker_fail(c);
                return;
            }
            next = off + resume;
        }

        /* Queue one timestamp per access unit, once its first slice was
         * consumed. Header-only replies cannot create phantom picture PTS. */
        if (accepted && !timestamp_queued && slice < next && r != MVD_STATUS_PARAMSET) {
            int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
            LightLock_Lock(&c->lock);
            pts_insert(c, ts == AV_NOPTS_VALUE ? -1 : ts * c->vtb - c->start_time);
            LightLock_Unlock(&c->lock);
            timestamp_queued = 1;
            c->submitted_pictures++;
        } else if (!accepted) {
            static int warned;
            if (warned++ < 5) vp_log("mvd: frame rejected %08lx", r);
        }
        if (mvd_written(c, 0)) {
            c->n_proc_out++;
            c->drain = 1;
            if (!mvd_emit(c)) return;
        }
        if (next < n) memmove(b, b + (next - off), n - next);
        off = next;
    }
    c->mvd_first = 0;
    if (accepted && timestamp_queued && !c->drain && !render_interrupted(c)) {
        state_store(&c->dphase, 5);
        if (mvd_render_one(c)) {
            c->n_render_out++;
            c->drain = 1;
            mvd_emit(c);
        }
    }
}

/* ------------------------------------------------------------------ video (SW + Y2R) */
static void cache_flush_range(const void *ptr, size_t bytes)
{
    u32 start = (u32)(uintptr_t)ptr & ~31u;
    u32 end = ((u32)(uintptr_t)ptr + (u32)bytes + 31u) & ~31u;
    if (end > start) svcFlushProcessDataCache(CUR_PROCESS_HANDLE, start, end - start);
}

static void cache_invalidate_range(void *ptr, size_t bytes)
{
    u32 start = (u32)(uintptr_t)ptr & ~31u;
    u32 end = ((u32)(uintptr_t)ptr + (u32)bytes + 31u) & ~31u;
    if (end > start) svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, start, end - start);
}

static void sw_y2r_wait_stop(void)
{
    Y2RU_StopConversion();
    for (int i = 0; i < 100; i++) {
        bool busy = false;
        if (R_FAILED(Y2RU_IsBusyConversion(&busy)) || !busy) break;
        svcSleepThread(500000);
    }
}

static void sw_y2r_abort(vp_ctx *c)
{
    if (!c->y2r_active) return;
    sw_y2r_wait_stop();
    if (c->y2r_event) svcClearEvent(c->y2r_event);
    if (c->y2r_frame) av_frame_unref(c->y2r_frame);
    c->y2r_active = 0;
    c->y2r_slot = -1;
}

static int sw_y2r_start(vp_ctx *c, const AVFrame *f, u16 *dst)
{
    if (!c->y2r_ok) return -1;
    const sw_video_geom *g = &c->sw_geom;
    int sw = g->src_w, sh = g->src_h;
    int lines = sw_y2r_transfer_lines(sw, sh);
    if (lines <= 0) return -1;

    const u8 *sy, *su, *sv;
    size_t y_bytes = (size_t)sw * sh;
    size_t uv_bytes = (size_t)(sw / 2) * (sh / 2);
    int y_gap = 0, u_gap = 0, v_gap = 0;
    if (sw_y2r_direct_params(g, f->linesize[0], f->linesize[1], f->linesize[2],
                             &y_gap, &u_gap, &v_gap)) {
        sy = f->data[0];
        su = f->data[1];
        sv = f->data[2];
        cache_flush_range(sy, (size_t)f->linesize[0] * sh);
        cache_flush_range(su, (size_t)f->linesize[1] * (sh / 2));
        cache_flush_range(sv, (size_t)f->linesize[2] * (sh / 2));
    } else {
        sw_pack_yuv420p(f->data[0], f->linesize[0],
                        f->data[1], f->linesize[1],
                        f->data[2], f->linesize[2], g, c->sw_yuv);
        cache_flush_range(c->sw_yuv, c->sw_yuv_cap);
        sy = c->sw_yuv;
        su = sy + y_bytes;
        sv = su + uv_bytes;
    }

    size_t dst_bytes = (size_t)sw * sh * 2;
    cache_invalidate_range(dst, dst_bytes);

    int full = f->format == AV_PIX_FMT_YUVJ420P || f->color_range == AVCOL_RANGE_JPEG;
    int bt709 = f->colorspace == AVCOL_SPC_BT709;
    Y2RU_ConversionParams p = {0};
    p.input_format = INPUT_YUV420_INDIV_8;
    p.output_format = OUTPUT_RGB_16_565;
    p.rotation = ROTATION_NONE;
    p.block_alignment = BLOCK_LINE;
    p.input_line_width = (s16)sw;
    p.input_lines = (s16)sh;
    p.standard_coefficient = bt709
        ? (full ? COEFFICIENT_ITU_R_BT_709 : COEFFICIENT_ITU_R_BT_709_SCALING)
        : (full ? COEFFICIENT_ITU_R_BT_601 : COEFFICIENT_ITU_R_BT_601_SCALING);
    p.alpha = 0xFF;

    if (R_FAILED(Y2RU_SetConversionParams(&p)) ||
        R_FAILED(Y2RU_SetSendingY(sy, (u32)y_bytes, (s16)sw, (s16)y_gap)) ||
        R_FAILED(Y2RU_SetSendingU(su, (u32)uv_bytes, (s16)(sw / 2), (s16)u_gap)) ||
        R_FAILED(Y2RU_SetSendingV(sv, (u32)uv_bytes, (s16)(sw / 2), (s16)v_gap)) ||
        R_FAILED(Y2RU_SetReceiving(dst, (u32)dst_bytes, (s16)(sw * 2 * lines), 0)))
        return -1;

    svcClearEvent(c->y2r_event);
    if (R_FAILED(Y2RU_StartConversion())) return -1;
    return 0;
}

static int sw_emit(vp_ctx *c, int slot, double pts)
{
    state_store(&c->dphase, 6);
    if (render_interrupted(c)) return 0;
    u16 *o = c->ring[slot];
    u32 n = (u32)(c->src_w * c->src_h), h = 2166136261u;
    for (int k = 1; k < 16; k++) {
        u16 *px = o + n / 16 * k + c->src_w / 2;
        h ^= *px; h *= 16777619u;
    }
    c->ring_hash[slot] = h;
    LightLock_Lock(&c->lock);
    c->ring_pts[slot] = pts;
    c->r_count++;
    LightLock_Unlock(&c->lock);
    if (__atomic_fetch_add(&c->frames_out, 1, __ATOMIC_RELAXED) == 0) vp_log("first frame decoded (sw)");
    return 1;
}

static int sw_y2r_finish(vp_ctx *c)
{
    if (!c->y2r_active) return 1;
    u64 w0 = svcGetSystemTick();
    Result wr = svcWaitSynchronization(c->y2r_event, 200000000ULL);
    u64 cp_dt = svcGetSystemTick() - w0;
    int slot = c->y2r_slot;
    double pts = c->y2r_pts;
    av_frame_unref(c->y2r_frame);
    c->y2r_active = 0;
    c->y2r_slot = -1;
    if (R_FAILED(wr) || render_interrupted(c)) {
        sw_y2r_wait_stop();
        if (render_interrupted(c)) return 0;
        vp_log("y2r:u conversion timed out (%08lx); switching to C fallback", wr);
        c->y2r_ok = 0;
        return -1;
    }
    c->cp_sum += cp_dt; c->ncp++;
    if (cp_dt > c->cp_max) c->cp_max = cp_dt;
    c->nproc++;
    return sw_emit(c, slot, pts) ? 1 : 0;
}

static int sw_convert_or_start(vp_ctx *c, AVFrame *f, int slot, double pts)
{
    if (f->width != c->vpar->width || f->height != c->vpar->height) {
        vp_log("midstream video size changed (%dx%d -> %dx%d)",
               c->vpar->width, c->vpar->height, f->width, f->height);
        worker_fail(c);
        return -1;
    }
    u16 *dst = c->ring[slot];
    int full = f->format == AV_PIX_FMT_YUVJ420P || f->format == AV_PIX_FMT_YUVJ422P ||
               f->color_range == AVCOL_RANGE_JPEG;
    if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) {
        u64 s0 = svcGetSystemTick();
        if (sw_y2r_start(c, f, dst) == 0) {
            u64 sdt = svcGetSystemTick() - s0;
            c->cp_sum += sdt;
            if (sdt > c->cp_max) c->cp_max = sdt;
            c->y2r_t0 = svcGetSystemTick();
            c->y2r_slot = slot;
            c->y2r_pts = pts;
            av_frame_move_ref(c->y2r_frame, f);
            c->y2r_active = 1;
            return 1;
        }
        if (render_interrupted(c)) return -1;
        u64 cp0 = svcGetSystemTick();
        sw_yuv420p_to_rgb565_c(f->data[0], f->linesize[0],
                               f->data[1], f->linesize[1],
                               f->data[2], f->linesize[2],
                               &c->sw_geom, full, dst);
        cache_flush_range(dst, (size_t)c->src_w * c->src_h * 2);
        u64 cp_dt = svcGetSystemTick() - cp0;
        c->cp_sum += cp_dt; c->ncp++;
        if (cp_dt > c->cp_max) c->cp_max = cp_dt;
        return 0;
    }
    if (f->format == AV_PIX_FMT_YUV422P || f->format == AV_PIX_FMT_YUVJ422P) {
        u64 cp0 = svcGetSystemTick();
        sw_yuv422p_to_rgb565_c(f->data[0], f->linesize[0],
                               f->data[1], f->linesize[1],
                               f->data[2], f->linesize[2],
                               &c->sw_geom, full, dst);
        cache_flush_range(dst, (size_t)c->src_w * c->src_h * 2);
        u64 cp_dt = svcGetSystemTick() - cp0;
        c->cp_sum += cp_dt; c->ncp++;
        if (cp_dt > c->cp_max) c->cp_max = cp_dt;
        return 0;
    }
    vp_log("unsupported video pixel format %d (e.g. 10-bit H.264)", f->format);
    worker_fail(c);
    return -1;
}

static int sw_drain_frames(vp_ctx *c)
{
    while (!render_interrupted(c)) {
        for (;;) {
            LightLock_Lock(&c->lock);
            int full = c->r_count + c->y2r_active >= c->nslot - 1;
            LightLock_Unlock(&c->lock);
            if (!full || render_interrupted(c)) break;
            svcSleepThread(3000000);
        }
        if (render_interrupted(c)) { sw_y2r_abort(c); return 0; }

        state_store(&c->dphase, 4);
        int rc = avcodec_receive_frame(c->vctx, c->vframe);
        if (rc == AVERROR_EOF) {
            if (c->y2r_active && sw_y2r_finish(c) < 0) return -1;
            return 0;
        }
        if (rc == AVERROR(EAGAIN)) {
            if (c->y2r_active) {
                LightLock_Lock(&c->lock);
                int rcount = c->r_count;
                LightLock_Unlock(&c->lock);
                if (rcount < 2 && sw_y2r_finish(c) < 0) return -1;
            }
            return 0;
        }
        if (rc < 0) {
            sw_y2r_abort(c);
            if (c->render_fail++ < 5) vp_log("sw video decode failed %d", rc);
            return -1;
        }

        double pts = -1.0;
        if (c->vframe->best_effort_timestamp != AV_NOPTS_VALUE) {
            pts = c->vframe->best_effort_timestamp * c->vtb - c->start_time;
            if (pts < 0) pts = 0;
        }

        if (c->y2r_active) {
            int fr = sw_y2r_finish(c);
            if (fr <= 0) {
                av_frame_unref(c->vframe);
                return fr < 0 ? -1 : 0;
            }
        }

        LightLock_Lock(&c->lock);
        int slot = (c->r_head + c->r_count) % c->nslot;
        LightLock_Unlock(&c->lock);

        state_store(&c->dphase, 5);
        int cv = sw_convert_or_start(c, c->vframe, slot, pts);
        if (cv < 0) {
            av_frame_unref(c->vframe);
            return -1;
        }
        if (cv == 0) {
            av_frame_unref(c->vframe);
            c->nproc++;
            if (!sw_emit(c, slot, pts)) return 0;
        }
    }
    sw_y2r_abort(c);
    return 0;
}

static void sw_decode_packet(vp_ctx *c, AVPacket *p)
{
    if (c->need_key) {
        if (!(p->flags & AV_PKT_FLAG_KEY)) return;
        c->need_key = 0;
    }
    for (int i = 0; i < p->side_data_elems; i++) {
        const AVPacketSideData *side = &p->side_data[i];
        if (side->type == AV_PKT_DATA_PARAM_CHANGE ||
            (side->type == AV_PKT_DATA_NEW_EXTRADATA &&
             (side->size != (size_t)c->vpar->extradata_size ||
              (side->size && (!c->vpar->extradata || memcmp(side->data, c->vpar->extradata, side->size)))))) {
            vp_log("midstream video configuration changed; refusing stale SW buffers");
            worker_fail(c); return;
        }
    }
    if (c->catching_up) {
        double late = state_load(&c->late_ms) / 1000.0;
        c->vctx->skip_frame = late > 0.25 ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
        c->vctx->skip_loop_filter = AVDISCARD_ALL;
    } else {
        c->vctx->skip_frame = AVDISCARD_DEFAULT;
        c->vctx->skip_loop_filter = c->sw_base_skip_loop;
    }
    for (;;) {
        if (render_interrupted(c)) return;
        int rc = avcodec_send_packet(c->vctx, p);
        if (rc == AVERROR(EAGAIN)) {
            if (sw_drain_frames(c) < 0) return;
            continue;
        }
        if (rc < 0 && c->render_fail++ < 5) vp_log("sw send_packet error %d", rc);
        break;
    }
    sw_drain_frames(c);
}

/* ------------------------------------------------------------------ threads */
static void reader_thread(void *arg)
{
    vp_ctx *c = arg;
    while (!state_load(&c->quit)) {
        int request = seek_pending(c);
        if (request) {
            __atomic_store_n(&c->reader_parked, request, __ATOMIC_RELEASE);
            svcSleepThread(5000000); continue;
        }
        __atomic_store_n(&c->reader_parked, 0, __ATOMIC_RELEASE);
        if (state_load(&c->reader_eof)) { svcSleepThread(20000000); continue; }
        LightLock_Lock(&c->lock);
        size_t bytes = c->vq.bytes + c->aq.bytes;
        int acount = c->aq.count;
        LightLock_Unlock(&c->lock);
        if (bytes > c->cap_ahead && (c->aidx < 0 || acount > 30)) { svcSleepThread(10000000); continue; }
        /* the budget is an estimate: also stop reading if the heap itself gets low */
        if (++c->nread % 128 == 0 || c->low_heap) c->low_heap = heap_free() < (c->n3ds ? (6u << 20) : (4u << 20));
        if (c->low_heap && bytes > (2u << 20)) { svcSleepThread(50000000); continue; }
        AVPacket *p = av_packet_alloc();
        if (!p) { worker_fail(c); break; }
        int r = av_read_frame(c->fmt, p);
        if (r == AVERROR(EAGAIN)) { av_packet_free(&p); svcSleepThread(5000000); continue; }
        if (r < 0) {
            av_packet_free(&p);
            if (seek_pending(c)) continue;
            c->reader_err = r == AVERROR_EOF ? 0 : r;
            state_store(&c->reader_eof, 1);
            continue;   /* EOF wait at loop top still acknowledges seek generations */
        }
        if (p->stream_index == c->vidx) pq_push(c, &c->vq, p);
        else if (p->stream_index == c->aidx) pq_push(c, &c->aq, p);
        else av_packet_free(&p);
    }
}

static void mvd_cleanup_thread(void *arg)
{
    vp_ctx *c = arg;
    mvdstdExit();
    c->mvd_ok = 0;
}

/* Once started, the decoder owns the MVD service through shutdown. A stuck
 * IPC is covered by the bounded thread join instead of blocking the UI. */
static int reset_mvd(vp_ctx *c)
{
    state_store(&c->dphase, 7);
    if (c->mvd_ok) { mvdstdExit(); c->mvd_ok = 0; }
    if (state_load(&c->quit)) return 0;
    Result r = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264,
                          MVD_OUTPUT_BGR565, c->mvd_work_size, NULL);
    if (r) { vp_log("MVD reset failed %08lx", r); return 0; }
    c->mvd_ok = 1;
    c->mvd_first = 1;
    c->mvd_dirty = 0;
    c->need_key = 1;
    c->drain = 0;
    c->eof_drained = 0;
    state_store(&c->dphase, 0);
    return 1;
}

static AVPacket *catch_up_to_keyframe(vp_ctx *c, AVPacket *current)
{
    u64 now = osGetTime();
    if (now - c->last_key_scan < 250) return current;
    c->last_key_scan = now;

    double from = pkt_time(c, current, c->vtb);
    if (from < 0) return current;
    AVPacket *target = NULL;
    double target_pts = from;
    LightLock_Lock(&c->lock);
    double clock = c->catchup_clock;
    for (pnode *n = c->vq.head; isfinite(clock) && n; n = n->next) {
        AVPacket *p = n->p;
        if (!(p->flags & AV_PKT_FLAG_KEY) || !p->data || p->size <= 0) continue;
        double pts = pkt_time(c, p, c->vtb);
        if (pts > clock) break;
        if (pts < from + 0.25 || pts <= target_pts) continue;
        unsigned flags = h264_access_flags(p->data, p->size, c->nal_len);
        if (h264_can_restart(flags, c->avcc_has_parameters)) {
            target = p;
            target_pts = pts;
        }
    }
    LightLock_Unlock(&c->lock);
    if (!target || render_interrupted(c)) return current;

    /* Only the decoder consumes the queue. Preserve the skipped packets for
     * rewind, and keep the already decoded pictures owned by the display. */
    while (current != target) {
        c->n_skipped_dec++;
        past_keep(c, &c->pv, current);
        current = pq_pop(c, &c->vq);
    }
    LightLock_Lock(&c->lock);
    label_queue(c, c->r_count);
    c->npts = 0;
    LightLock_Unlock(&c->lock);
    if (vp_debug) vp_log("video catch-up: jumping from %.2fs to IDR %.2fs (audio %.2fs)",
                         from, target_pts, clock);
    late_set(c, 0);
    c->catching_up = 0;
    if (c->sw_ok) {
        sw_y2r_abort(c);
        avcodec_flush_buffers(c->vctx);
        c->need_key = 1;
        c->sw_eof_sent = 0;
        c->vctx->skip_frame = AVDISCARD_DEFAULT;
        c->vctx->skip_loop_filter = c->sw_base_skip_loop;
    } else if (!reset_mvd(c)) worker_fail(c);
    return current;
}

static void decoder_thread(void *arg)
{
    vp_ctx *c = arg;
    while (!state_load(&c->quit) && !state_load(&c->fatal)) {
        int request = seek_pending(c);
        if (request) {
            if (c->sw_ok) sw_y2r_abort(c);
            __atomic_store_n(&c->decoder_parked, request, __ATOMIC_RELEASE);
            svcSleepThread(3000000); continue;
        }
        __atomic_store_n(&c->decoder_parked, 0, __ATOMIC_RELEASE);
        if (c->mvd_reset) {
            c->mvd_reset = 0;
            if (!reset_mvd(c)) { worker_fail(c); break; }
        }
        if (c->sw_reset) {
            c->sw_reset = 0;
            if (c->sw_ok) sw_y2r_abort(c);
            if (c->vctx) {
                avcodec_flush_buffers(c->vctx);
                c->vctx->skip_frame = AVDISCARD_DEFAULT;
                c->vctx->skip_loop_filter = c->sw_base_skip_loop;
            }
            c->need_key = 1;
            c->sw_eof_sent = 0;
        }
        int did = 0;
        if (c->vidx >= 0 && (c->mvd_ok || c->sw_ok)) {
            LightLock_Lock(&c->lock);
            int room = c->r_count < c->nslot - 1;
            LightLock_Unlock(&c->lock);
            if (room) {
                AVPacket *p = pq_pop(c, &c->vq);
                if (p && state_load(&c->key_wait) && (p->flags & AV_PKT_FLAG_KEY)) {   /* first keyframe after a seek */
                    int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
                    c->audio_from = ts != AV_NOPTS_VALUE ? ts * c->vtb - c->start_time : -1e9;
                    /* playback really starts here, not at the seek target (HLS lands on the segment's
                     * keyframe, up to several seconds earlier): the clock must say so until the sound
                     * runs, or the first frames count as seconds late and the decoder jumps ahead to
                     * the next keyframe - the picture then froze for seconds after a seek */
                    if (c->audio_from > -1e8) {
                        LightLock_Lock(&c->lock);
                        c->last_end_pts = c->next_apts = c->clock_last = c->audio_from;
                        LightLock_Unlock(&c->lock);
                    }
                    if (vp_debug) vp_log("seek: first keyframe at %.2fs", c->audio_from);
                    state_store(&c->key_wait, 0);
                }
                /* behind the sound (the decoder is just barely fast enough for 720p, so a slow stretch
                 * cannot be made up by dropping late frames at the display - none are waiting there):
                 * leave out frames no other frame refers to until the picture has caught up */
                if (p && !state_load(&c->key_wait)) {
                    double late = state_load(&c->late_ms) / 1000.0;
                    if (late > 0.10) c->catching_up = 1;
                    else if (late < 0.03) c->catching_up = 0;
                    if (late > ((c->sw_ok && !c->n3ds) ? 0.6 : 1.0) && !c->need_key) p = catch_up_to_keyframe(c, p);
                    if (c->catching_up && !c->need_key && pkt_disposable(c, p)) {
                        c->n_skipped_dec++;
                        past_keep(c, &c->pv, p);
                        p = NULL;
                        did = 1;
                    }
                }
                if (p) {
                    if (render_interrupted(c)) { past_keep(c, &c->pv, p); continue; }
                    state_store(&c->dphase, 3);
                    u64 d0 = svcGetSystemTick(), cp_before = c->cp_sum;
                    if (c->sw_ok) sw_decode_packet(c, p);
                    else video_decode(c, p);
                    u64 dt = svcGetSystemTick() - d0 - (c->cp_sum - cp_before);   /* without the frame copies */
                    c->dec_sum += dt; c->ndec++;
                    if (dt > c->dec_max) c->dec_max = dt;
                    past_keep(c, &c->pv, p); did = 1; state_store(&c->dphase, 0);
                }
            }
        }
        if (!did) {
            if (c->sw_ok && c->y2r_active && sw_y2r_finish(c) < 0) break;
            if (state_load(&c->reader_eof) && !state_load(&c->decoder_done)) {
                LightLock_Lock(&c->lock);
                int empty = !c->vq.count;
                int room = c->vidx < 0 || c->r_count < c->nslot - 1;
                LightLock_Unlock(&c->lock);
                if (empty && room) {
                    if (state_load(&c->key_wait)) { worker_fail(c); break; }
                    if (c->mvd_ok && !c->mvd_first && !seek_pending(c) && c->eof_drained < 18) {
                        state_store(&c->dphase, 5);
                        if (mvd_render_one(c)) {
                            c->eof_drained++;
                            mvd_emit(c);
                            state_store(&c->dphase, 0);
                            continue;
                        }
                        state_store(&c->dphase, 0);
                    } else if (c->sw_ok && !c->sw_eof_sent && !render_interrupted(c)) {
                        state_store(&c->dphase, 5);
                        c->sw_eof_sent = 1;
                        avcodec_send_packet(c->vctx, NULL);
                        sw_drain_frames(c);
                        state_store(&c->dphase, 0);
                    }
                    if (!render_interrupted(c)) state_store(&c->decoder_done, 1);
                }
            }
            svcSleepThread(2000000);
        }
    }
    if (c->sw_ok) sw_y2r_abort(c);
    if (c->mvd_ok) { state_store(&c->dphase, 8); mvdstdExit(); c->mvd_ok = 0; }
}

/* audio has its own thread (as in Core-2-Extreme's player): copying full-size video frames on
 * the decoder thread can never delay the sound */
static void audio_thread(void *arg)
{
    vp_ctx *c = arg;
    while (!state_load(&c->quit) && !state_load(&c->fatal)) {
        int request = seek_pending(c);
        if (request) {
            __atomic_store_n(&c->audio_parked, request, __ATOMIC_RELEASE);
            svcSleepThread(3000000); continue;
        }
        __atomic_store_n(&c->audio_parked, 0, __ATOMIC_RELEASE);
        if (!state_load(&c->key_wait) && audio_free_slots(c) >= AUDIO_PACKET_ROOM && audio_step(c)) continue;
        if (state_load(&c->reader_eof) && !state_load(&c->audio_done) &&
            !state_load(&c->key_wait) && audio_free_slots(c) >= AUDIO_PACKET_ROOM) {
            /* The reader publishes EOF after queuing its last packet. */
            LightLock_Lock(&c->lock);
            int empty = !c->aq.count;
            LightLock_Unlock(&c->lock);
            if (!empty) continue;
            audio_decode(c, NULL); /* flush the last delayed audio frames */
            if (!seek_pending(c) && !state_load(&c->quit) && !state_load(&c->fatal))
                audio_convert(c, NULL);
            if (c->fill && !seek_pending(c) && !state_load(&c->quit)) audio_submit(c);
            if (!seek_pending(c) && !state_load(&c->quit)) state_store(&c->audio_done, 1);
        }
        svcSleepThread(2000000);
    }
}

/* ------------------------------------------------------------------ display */
static void sub_upload(vp_ctx *c, const u8 *m, int rows)
{
    if (rows < 0) rows = 0;
    if (rows > 128) rows = 128;
    size_t clear_bytes = vp_sub_clear_bytes(rows, c->sub_prev_rows);
    if (!clear_bytes) {
        c->sub_prev_rows = 0;
        return;
    }
    u32 *d = (u32 *)c->stex.data;
    memset(d, 0, clear_bytes);
    if (m) {
        for (int y = 0; y < rows; y++) {
            size_t rb = gpu_morton_row_base(y, 512);
            for (int x = 0; x < 400; x++) {
                u8 v = m[y * 400 + x];
                if (!v) continue;
                /* white text over a black outline, both with coverage as alpha (anti-aliased edges) */
                u32 t = v >> 4, o = v & 15, a = t > o ? t : o, g = 255 * t / a;
                size_t i = rb + gpu_morton_col_off(x);
                d[i] = g << 24 | g << 16 | g << 8 | a * 17;
            }
        }
    }
    c->sub_prev_rows = (m && rows > 0) ? rows : 0;
    C3D_TexFlush(&c->stex);
}

/* one new picture: the frame's tiles scaled to the screen with linear filtering, subtitles on top */
static int gpu_draw(vp_ctx *c, int slot, double pts)
{
    /* Do not block input/APT polling on a busy GPU. The caller retains the queue
     * and the previous GPU source slot until this succeeds. */
    if (!C3D_FrameBegin(C3D_FRAME_NONBLOCK)) return 0;
    {   /* linear frame -> tiled texture by the GPU's transfer engine (no CPU copy), queued ahead of
         * this frame's drawing. A frame narrower than the texture first gets its rows spread to the
         * texture's width (TextureCopy with an output gap), as DisplayTransfer needs equal widths. */
        const u16 *src = c->ring[slot];
        int tw = c->tw[0], rows = (c->rsub[0].height + 7) & ~7;
        const u16 *blk = src;
        if (tw != c->src_w) {
            GX_TextureCopy((u32 *)src, GX_BUFFER_DIM(c->src_w * 2 / 16, 0),
                           (u32 *)c->stage, GX_BUFFER_DIM(c->src_w * 2 / 16, (tw - c->src_w) * 2 / 16),
                           c->src_w * rows * 2, GX_TRANSFER_RAW_COPY(1));
            blk = c->stage;
        }
        GX_DisplayTransfer((u32 *)blk, GX_BUFFER_DIM(tw, rows), (u32 *)c->rtex[0].data, GX_BUFFER_DIM(tw, rows),
            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_RAW_COPY(0) |
            GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
            GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    }
    if (vp_should_clear_target(c->vis_w, c->vis_h, TOP_W, TOP_H, c->cleared)) {
        C2D_TargetClear(c->target, C2D_Color32(0, 0, 0, 255));
        if (c->cleared < 2) c->cleared++;
    }
    C2D_SceneBegin(c->target);
    float sx = (float)c->vis_w / c->pic_w, sy = (float)c->vis_h / c->pic_h;
    /* plain bilinear filtering only looks at 2x2 source pixels per screen pixel: shrinking 2-3x
     * that aliases (grain and dark gradients turn into dotted patterns). Average four bilinear
     * taps half a source pixel apart instead (~3x3 pixel footprint, like a small box filter). */
    int taps = (c->n3ds && (sx < 0.9f || sy < 0.9f)) ? 4 : 1;
    for (int k = 0; k < taps; k++) {
        float dx = taps > 1 ? ((k & 1) ? 0.5f : -0.5f) * sx : 0;
        float dy = taps > 1 ? ((k & 2) ? 0.5f : -0.5f) * sy : 0;
        C2D_ImageTint tint;
        C2D_AlphaImageTint(&tint, 1.0f / (k + 1));    /* running average: 1, 1/2, 1/3, 1/4 */
        int n = 0;
        for (int a = 0; a < c->nty; a++)
            for (int b = 0; b < c->ntx; b++, n++) {
                if (!c->rsub[n].width || !c->rsub[n].height) continue;
                C2D_Image img = { &c->rtex[n], &c->rsub[n] };
                C2D_DrawImageAt(img, c->ox + c->tx[b] * sx + dx, c->oy + c->ty[a] * sy + dy, 0.5f + k * 0.01f,
                                k ? &tint : NULL, sx, sy);
            }
    }
    if (c->stex_ok && g_ui && g_ui->sub_mask) {
        int rows = 0, changed = 0;
        const u8 *m = g_ui->sub_mask(pts, &rows, &changed);
        if (rows > 128) rows = 128;
        if (changed) sub_upload(c, m, rows);
        if (m && rows > 0) {
            Tex3DS_SubTexture st = { 400, (u16)rows, 0, 1.0f, 400.0f / 512, 1.0f - rows / 128.0f };
            C2D_Image img = { &c->stex, &st };
            C2D_DrawImageAt(img, 0, TOP_H - 4 - rows, 0.6f, NULL, 1, 1);
        }
    }
    C3D_FrameEnd(0);
    return 1;
}
static void clear_top(int scr_w)
{
    _Static_assert(GSP_RGBA8_OES == 0 && GSP_BGR8_OES == 1 &&
                   GSP_RGB565_OES == 2 && GSP_RGB5A1_OES == 3 && GSP_RGBA4_OES == 4,
                   "GSPGPU_FramebufferFormat enum mismatch");
    size_t bytes = gpu_fb_clear_bytes(scr_w, TOP_H, gpu_gsp_fmt_bpp((int)gfxGetScreenFormat(GFX_TOP)));
    for (int i = 0; i < 2; i++) {
        u8 *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
        memset(fb, 0, bytes);
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
}

/* ------------------------------------------------------------------ seek */
/* join kept + queued packets of one stream (they are consecutive) and split them again at `at`:
 * everything before it becomes the kept part, `at` and after the queue. Lock held. */
static void requeue(pqueue *past, pqueue *q, pnode *at)
{
    pnode *all = past->head;
    if (past->tail) past->tail->next = q->head; else all = q->head;
    pnode *tail = q->tail ? q->tail : past->tail;
    int cnt = past->count + q->count;
    size_t bytes = past->bytes + q->bytes;
    memset(past, 0, sizeof *past);
    for (pnode *n = all; n && n != at; n = n->next) {
        if (!past->head) past->head = n;
        past->tail = n;
        past->count++;
        past->bytes += n->p->size + PKT_OVERHEAD;
    }
    if (past->tail) past->tail->next = NULL;
    q->head = at;
    q->tail = at ? tail : NULL;
    q->count = cnt - past->count;
    q->bytes = bytes - past->bytes;
}

/* seek inside the packets in memory (decoder parked). Starts at the last keyframe before the
 * target (late frames are skipped by the display) unless that is more than 3 s back and a later
 * keyframe is there. 0 = the target is not in memory. */
static int seek_in_memory(vp_ctx *c, double target, double *audio_start)
{
    if (c->vidx < 0) return 0;
    LightLock_Lock(&c->lock);
    pnode *kb = NULL, *ka = NULL;
    double tb = 0, ta = 0, last = -1;
    pqueue *qs[2] = { &c->pv, &c->vq };
    for (int k = 0; k < 2; k++)
        for (pnode *n = qs[k]->head; n; n = n->next) {
            double t = pkt_time(c, n->p, c->vtb);
            if (t > last) last = t;
            if (!(n->p->flags & AV_PKT_FLAG_KEY) || t < 0) continue;
            if (t <= target) { kb = n; tb = t; }
            else if (!ka) { ka = n; ta = t; }
        }
    /* the target has to be covered: some read-ahead after it, or the whole file read */
    /* a keyframe at or shortly after the target; one far after it means the target itself was
     * already dropped from memory (seeking back after a long skip): load it from the network */
    int ok = (kb || (ka && ta - target <= 4.0)) && (last >= target + 1.0 || (state_load(&c->reader_eof) && last >= target));
    pnode *at = NULL;
    double audio_from = target;
    if (ok) {
        /* picture and sound both start at the keyframe: starting the sound at the target instead
         * left the decoder up to 3 s behind it, more than 720p can make up, so it jumped ahead
         * to the next keyframe and the picture stood still for seconds */
        if (kb && (target - tb <= 3.0 || !ka)) { at = kb; audio_from = tb; }
        else { at = ka; audio_from = ta; }
        requeue(&c->pv, &c->vq, at);
        pnode *aat = NULL;   /* audio: from the first packet still sounding at audio_from */
        pqueue *as[2] = { &c->pa, &c->aq };
        for (int k = 0; k < 2 && !aat; k++)
            for (pnode *n = as[k]->head; n; n = n->next) {
                double t = pkt_time(c, n->p, c->atb), d = n->p->duration > 0 ? n->p->duration * c->atb : 0;
                if (t < 0 || t + d > audio_from) { aat = n; break; }
            }
        requeue(&c->pa, &c->aq, aat);
    }
    LightLock_Unlock(&c->lock);
    if (!ok) return 0;
    *audio_start = audio_from;
    vp_log("seek %.1fs from memory (keyframe %.1fs)", target, at == kb ? tb : ta);
    return 1;
}

/* number keyboard for START: the minute to jump to (-1: cancelled) */
static int ask_minute(int cur_min, int dur_min)
{
    SwkbdState kb;
    char buf[8] = "", hint[64];
    swkbdInit(&kb, SWKBD_TYPE_NUMPAD, 2, 3);
    snprintf(hint, sizeof hint, "Go to minute (now %d, max %d)", cur_min, dur_min);
    swkbdSetHintText(&kb, hint);
    swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    if (swkbdInputText(&kb, buf, sizeof buf) != SWKBD_BUTTON_CONFIRM || !buf[0]) return -1;
    return atoi(buf);
}

static int gpu_idle(vp_ctx *c)
{
    if (!c->gpu_ok) return 1;
    for (int i = 0; i < 200; i++) {
        if (C3D_FrameBegin(C3D_FRAME_NONBLOCK)) { C3D_FrameEnd(0); return 1; }
        svcSleepThread(10000000);
    }
    return 0;
}

static int do_seek(vp_ctx *c, double target)
{
    if (target < 0) target = 0;
    if (c->seek_serial == 0x7fffffff) c->seek_serial = 0;
    int request = ++c->seek_serial;
    __atomic_store_n(&c->seek_req, request, __ATOMIC_RELEASE);
    int interrupted_reader = 0, parked = 0;
    for (int i = 0; i < 500; i++) {
        int reader = __atomic_load_n(&c->reader_parked, __ATOMIC_ACQUIRE) == request;
        int decoder = __atomic_load_n(&c->decoder_parked, __ATOMIC_ACQUIRE) == request;
        int audio = c->aidx < 0 || __atomic_load_n(&c->audio_parked, __ATOMIC_ACQUIRE) == request;
        if (reader && decoder && audio) { parked = 1; break; }
        if (i == 30 && !reader) { interrupted_reader = 1; vp_net_abort = 1; }
        if (vp_quit_req || __atomic_load_n(&c->fatal, __ATOMIC_ACQUIRE)) break;
        svcSleepThread(10000000);
    }
    if (!parked || !gpu_idle(c)) {
        vp_log("seek: worker/GPU did not park; refusing unsafe reset");
        return -1; /* caller stops playback; never clear live queues */
    }
    vp_net_abort = 0;
    double audio_start = -1e9;
    int mem = !interrupted_reader && seek_in_memory(c, target, &audio_start);
    if (!mem) {
        pq_clear(c, &c->vq); pq_clear(c, &c->aq);
        pq_clear(c, &c->pv); pq_clear(c, &c->pa);
        int64_t ts = (int64_t)((target + c->start_time) * AV_TIME_BASE);
        vp_net_startup_begin(); /* bound network I/O during seek too */
        int r = avformat_seek_file(c->fmt, -1, INT64_MIN, ts, ts, 0);
        int aborted = vp_net_should_abort();
        vp_net_startup_end();
        if (r < 0 || aborted) { vp_log("seek failed (%d)", r); return -1; }
        state_store(&c->reader_eof, 0);
        c->reader_err = 0;
    }
    /* libctru shutdown may wait indefinitely on a busy MVD. Do not call it on
     * the input/display thread; the decoder performs the reset before its next packet. */
    c->mvd_reset = c->mvd_ok && c->mvd_dirty;
    c->sw_reset = c->sw_ok;
    if (c->actx) avcodec_flush_buffers(c->actx);
    if (c->aidx >= 0 && c->swr) {
        swr_close(c->swr);
        if (swr_init(c->swr) < 0) { vp_log("seek: audio resampler reset failed"); return -1; }
    }
    if (c->ndsp_ok) {
        ndspChnWaveBufClear(AUD_CH);
        /* let the DSP take the clear (it is handed over on its next frames, ~5 ms each) before new
         * buffers come: from memory they came at once, and the channel could then sit with a full
         * queue that never played - sound and picture stood still until the next seek */
        svcSleepThread(30000000);
    }
    double t0 = mem ? audio_start : target;
    LightLock_Lock(&c->lock);
    c->q_head = c->q_tail = 0;
    c->fill = 0;
    for (int i = 0; i < NBUF; i++) c->wb[i].status = NDSP_WBUF_DONE;
    c->r_count = 0;
    c->npts = 0;
    c->next_apts = t0;
    c->last_end_pts = t0;
    c->clock_last = t0;
    c->catchup_clock = NAN;
    LightLock_Unlock(&c->lock);
    c->need_key = 1;
    /* from the network the first keyframe is not known yet: audio waits for it; from memory the
     * start was chosen above */
    c->audio_from = mem ? audio_start : -1e9;
    state_store(&c->key_wait, !mem && c->aidx >= 0 && c->vidx >= 0 && (c->mvd_ok || c->sw_ok));
    late_set(c, 0); c->catching_up = 0; c->last_key_scan = 0;
    c->drain = 0;
    c->eof_drained = 0;
    state_store(&c->decoder_done, 0);
    state_store(&c->audio_done, 0);
    c->audio_timed = 0;
    __atomic_store_n(&c->seek_req, 0, __ATOMIC_RELEASE);
    return 0;
}

/* ------------------------------------------------------------------ main entry */
int vp_debug;
static void vp_av_log_cb(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level > av_log_get_level()) return;
    char b[400];
    vsnprintf(b, sizeof b, fmt, vl);
    size_t n = strlen(b);
    while (n && (b[n - 1] == '\n' || b[n - 1] == '\r')) b[--n] = 0;
    if (n) vp_log("ff: %s", b);
}

int vp_play(const char *url, const char *referer, const char *title, char *err, size_t errlen)
{
    vp_ctx *c = calloc(1, sizeof *c);
    int ret = -1;
    Thread treader = NULL, tdec = NULL, taud = NULL;
    char *open_url = NULL;
    GSPGPU_FramebufferFormat old_fmt = gfxGetScreenFormat(GFX_TOP);
    bool old_3d = gfxIs3D();
    int fmt_changed = 0;
    err[0] = 0;
    if (!c) { snprintf(err, errlen, "out of memory"); return -1; }
    LightLock_Init(&c->lock);
    c->vidx = c->aidx = -1;
    c->catchup_clock = NAN;
    c->audio_from = -1e9;
    c->scr_w = vp_wide ? 2 * TOP_W : TOP_W;
    vp_net_abort = 0;
    vp_quit_req = 0;
    snprintf(vp_referer, sizeof vp_referer, "%s", referer ? referer : "");
    memset(&vp_net_stats, 0, sizeof vp_net_stats);

    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    c->n3ds = n3ds ? 1 : 0;
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    /* downloads below the display loop (and below SW decode on Old 3DS so TLS/demux
     * doesn't preempt playback or steal Core 1's 30% audio slice) */
    vp_net_set_priority(c->n3ds ? prio + 1 : prio + 2);
    av_log_set_level(vp_debug ? AV_LOG_VERBOSE : AV_LOG_ERROR);
    av_log_set_callback(vp_debug ? vp_av_log_cb : av_log_default_callback);
    u64 t_open = osGetTime();

    vp_net_pool_begin();
    vp_net_startup_begin();
    vp_log("opening %.180s", url);
    const AVInputFormat *ifmt = NULL;
    const char *path_end = url + strcspn(url, "?#");
    int is_m3u8 = path_end - url > 5 && !strncmp(path_end - 5, ".m3u8", 5);
    if (is_m3u8 || strstr(url, "m3u8")) {
        open_url = hls_choose(url);
        ifmt = av_find_input_format("hls");
    }
    if (vp_net_should_abort()) { snprintf(err, errlen, "stream opening interrupted"); goto out; }
    c->fmt = avformat_alloc_context();
    if (!c->fmt) { snprintf(err, errlen, "out of memory"); goto out; }
    c->fmt->interrupt_callback.callback = interrupt_cb;
    c->fmt->probesize = 2 * 1024 * 1024;
    c->fmt->max_analyze_duration = 3 * AV_TIME_BASE;
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "protocol_whitelist", "http,https,crypto,data,file,tcp,tls", 0);
    /* hls would try to reuse the previous segment's connection through ffmpeg's own http
     * protocol (not built here); the fallback then leaks one stream (1.5 MB + a thread) per segment */
    av_dict_set(&opts, "http_persistent", "0", 0);
    int r = avformat_open_input(&c->fmt, open_url ? open_url : url, ifmt, &opts);
    av_dict_free(&opts);
    if (r < 0) {
        char e[128]; av_strerror(r, e, sizeof e);
        snprintf(err, errlen, "cannot open stream (%s)", e);
        c->fmt = NULL;
        goto out;
    }
    vp_log("opened input (%s) in %.1fs", c->fmt->iformat ? c->fmt->iformat->name : "?", (osGetTime() - t_open) / 1000.0);
    r = avformat_find_stream_info(c->fmt, NULL);
    vp_log("stream info done at %.1fs", (osGetTime() - t_open) / 1000.0);
    if (r < 0 || vp_net_should_abort()) { snprintf(err, errlen, "cannot read stream info"); goto out; }
    vp_net_startup_end();
    c->vidx = av_find_best_stream(c->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    c->aidx = av_find_best_stream(c->fmt, AVMEDIA_TYPE_AUDIO, -1, c->vidx, NULL, 0);
    if (c->vidx < 0 && c->aidx < 0) { snprintf(err, errlen, "no audio or video found"); goto out; }
    for (unsigned i = 0; i < c->fmt->nb_streams; i++)
        if ((int)i != c->vidx && (int)i != c->aidx) c->fmt->streams[i]->discard = AVDISCARD_ALL;
    c->start_time = c->fmt->start_time != AV_NOPTS_VALUE ? (double)c->fmt->start_time / AV_TIME_BASE : 0;
    double duration = c->fmt->duration > 0 ? (double)c->fmt->duration / AV_TIME_BASE : 0;

    const char *vcodec = "none";
    if (c->vidx >= 0) {
        AVStream *st = c->fmt->streams[c->vidx];
        c->vpar = avcodec_parameters_alloc();
        if (!c->vpar || avcodec_parameters_copy(c->vpar, st->codecpar) < 0) {
            snprintf(err, errlen, "video parameters allocation failed"); goto out;
        }
        c->vtb = av_q2d(st->time_base);
        double fps = av_q2d(av_guess_frame_rate(c->fmt, st, NULL));
        c->frame_interval = isfinite(fps) && fps > 0 ? 1.0 / fps : 1.0 / 24;
        vcodec = avcodec_get_name(c->vpar->codec_id);
        if (c->vpar->codec_id != AV_CODEC_ID_H264) {
            snprintf(err, errlen, "video codec %s is not supported (only H.264)", vcodec);
            goto out;
        }
        /* the New 3DS decoder's system module crashes on 1080p input, whatever the work buffer
         * size (a null read inside mvd, takes the whole console down - seen on hardware), and
         * 3DS Wi-Fi could not keep up with those bitrates anyway. Old 3DS software H.264
         * cannot keep up with 720p or fit its DPB safely in 64 MB RAM, so cap Old 3DS at 480p. */
        if (!c->n3ds && (c->vpar->height > 496 || c->vpar->width > 1152)) {
            snprintf(err, errlen, "only available in %dx%d here - too big for Old 3DS", c->vpar->width, c->vpar->height);
            goto out;
        }
        if (c->vpar->height > 720 || c->vpar->width > 1920) {
            snprintf(err, errlen, "only available in %dx%d here - too big for the 3DS", c->vpar->width, c->vpar->height);
            goto out;
        }
        if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE)) { snprintf(err, errlen, "GPU init failed"); goto out; }
        c->gpu_ok = 1;
        if (!C2D_Init(C2D_DEFAULT_MAX_OBJECTS)) { snprintf(err, errlen, "2D init failed"); goto out; }
        c->c2d_ok = 1;
        C2D_Prepare();
        if (video_setup(c, st)) { snprintf(err, errlen, "video decoder unavailable"); goto out; }
    }
    if (c->aidx >= 0) {
        AVStream *st = c->fmt->streams[c->aidx];
        c->atb = av_q2d(st->time_base);
        const AVCodec *ac = avcodec_find_decoder(st->codecpar->codec_id);
        if (ac) {
            c->actx = avcodec_alloc_context3(ac);
            if (c->actx) {
                c->actx->pkt_timebase = st->time_base;
                if (avcodec_parameters_to_context(c->actx, st->codecpar) < 0 ||
                    avcodec_open2(c->actx, ac, NULL) < 0) avcodec_free_context(&c->actx);
            }
        }
        if (!c->actx) { vp_log("audio codec %s not supported - playing without sound", avcodec_get_name(st->codecpar->codec_id)); c->aidx = -1; }
    }
    if (c->aidx >= 0) {
        c->rate = c->actx->sample_rate > 0 ? c->actx->sample_rate : 44100;
        c->aframe = av_frame_alloc();
        if (!c->aframe) { snprintf(err, errlen, "audio frame allocation failed"); goto out; }
    }
    if (c->aidx >= 0) {
        Result nr = ndspInit();
        if (R_FAILED(nr)) { vp_log("ndspInit failed %08lx (is sdmc:/3ds/dspfirm.cdc there?) - no sound", nr); c->aidx = -1; }
        else {
            c->ndsp_ok = 1;
            ndspSetOutputMode(NDSP_OUTPUT_STEREO);
            ndspChnReset(AUD_CH);
            ndspChnSetInterp(AUD_CH, NDSP_INTERP_LINEAR);
            ndspChnSetRate(AUD_CH, c->rate);
            ndspChnSetFormat(AUD_CH, NDSP_FORMAT_STEREO_PCM16);
            float mix[12] = { 1.0f, 1.0f };
            ndspChnSetMix(AUD_CH, mix);
            c->wbdata = linearAlloc(NBUF * BUF_FRAMES * 4);
            if (!c->wbdata) { snprintf(err, errlen, "audio buffer allocation failed"); goto out; }
            for (int i = 0; i < NBUF; i++) {
                memset(&c->wb[i], 0, sizeof c->wb[i]);
                c->wb[i].data_pcm16 = c->wbdata + i * BUF_FRAMES * 2;
                c->wb[i].status = NDSP_WBUF_DONE;
            }
            ndspChnSetPaused(AUD_CH, true);
        }
    }
    if (c->vidx < 0 && c->aidx < 0) { snprintf(err, errlen, "no playable audio or video"); goto out; }
    vp_log("streams: video %s%s, audio %s, duration %.0fs", vcodec, c->vidx >= 0 ? "" : "",
           c->aidx >= 0 ? avcodec_get_name(c->actx->codec_id) : "none", duration);

    {   /* use the free heap for packets: 3/4 read ahead, 1/4 kept behind for seeking back.
         * In SW mode on Old 3DS, FFmpeg allocates the H.264 DPB lazily inside decoder_thread,
         * so keep generous heap reserve and cap packet queues. */
        size_t fr = heap_free();
        size_t reserve = (c->sw_ok && !c->n3ds) ? MEM_RESERVE_O3DS : MEM_RESERVE;
        size_t budget = fr > reserve + MEM_MIN ? fr - reserve : MEM_MIN;
        if (c->sw_ok && !c->n3ds && budget > O3DS_PKT_BUDGET) budget = O3DS_PKT_BUDGET;
        c->cap_ahead = budget / 4 * 3;
        c->cap_past = budget - c->cap_ahead;
        vp_log("memory: heap %lu/%lu KB free, linear %lu KB free -> buffer %lu KB ahead, %lu KB behind",
               (unsigned long)(fr >> 10), (unsigned long)(__ctru_heap_size >> 10), (unsigned long)(linearSpaceFree() >> 10),
               (unsigned long)(c->cap_ahead >> 10), (unsigned long)(c->cap_past >> 10));
    }
    /* top screen: double buffered, 2D, drawn by the GPU in RGB565 (matches decoded video) */
    gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
    fmt_changed = 1;
    gfxSetDoubleBuffering(GFX_TOP, true);
    gfxSet3D(false);
    gfxSetWide(c->scr_w > TOP_W);
    clear_top(c->scr_w);
    if (!c->gpu_ok) {
        if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE)) { snprintf(err, errlen, "GPU init failed"); goto out; }
        c->gpu_ok = 1;
        if (!C2D_Init(C2D_DEFAULT_MAX_OBJECTS)) { snprintf(err, errlen, "2D init failed"); goto out; }
        c->c2d_ok = 1;
        C2D_Prepare();
    }
    /* (C2D_CreateScreenTarget is always 400 wide) */
    c->target = C3D_RenderTargetCreate(TOP_H, c->scr_w, GPU_RB_RGB565, GPU_RB_DEPTH16);
    if (!c->target) { snprintf(err, errlen, "GPU render target allocation failed"); goto out; }
    C3D_RenderTargetSetOutput(c->target, GFX_TOP, GFX_LEFT,
        GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
        GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
        GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    if (C3D_TexInit(&c->stex, 512, 128, GPU_RGBA8)) {
        C3D_TexSetFilter(&c->stex, GPU_NEAREST, GPU_NEAREST);
        memset(c->stex.data, 0, 512 * 128 * 4);
        C3D_TexFlush(&c->stex);
        c->stex_ok = 1;
    }

    if (c->n3ds) {
        treader = threadCreate(reader_thread, c, 96 * 1024, prio + 1, -2, false);
        tdec = threadCreate(decoder_thread, c, c->sw_ok ? 192 * 1024 : 96 * 1024, prio - 1, 2, false);
        if (tdec) vp_log("decoder thread on core 2");
        if (!tdec) {
            tdec = threadCreate(decoder_thread, c, c->sw_ok ? 192 * 1024 : 96 * 1024,
                                c->sw_ok ? prio + 1 : prio - 1, -2, false);
            vp_log("decoder thread on app core (core 2 refused)");
        }
        if (c->aidx >= 0) {
            taud = threadCreate(audio_thread, c, 64 * 1024, prio - 2, 2, false);
            if (!taud) taud = threadCreate(audio_thread, c, 64 * 1024, prio - 2, -2, false);
        } else c->audio_parked = 1;
    } else {
        /* Old 3DS: tdec runs on Core 0 at lower priority than main (prio + 1) so UI/input/GPU
         * preempts SW decode; taud gets Core 1's 30% slice exclusively; treader stays on Core 0. */
        treader = threadCreate(reader_thread, c, 96 * 1024, prio + 1, -2, false);
        tdec = threadCreate(decoder_thread, c, 192 * 1024, prio + 1, -2, false);
        if (tdec) vp_log("decoder thread on core 0 (SW)");
        if (c->aidx >= 0) {
            taud = threadCreate(audio_thread, c, 64 * 1024, prio - 1, 1, false);
            if (taud) vp_log("audio thread on core 1");
            else { taud = threadCreate(audio_thread, c, 64 * 1024, prio - 1, -2, false); vp_log("audio thread on core 0"); }
        } else c->audio_parked = 1;
    }
    if (!treader || !tdec || (c->aidx >= 0 && !taud)) { snprintf(err, errlen, "cannot start threads"); goto stop; }

    int paused = 0, started = 0, lid_closed = 0;
    int sync_hold = 0;
    u64 last_picture_time = 0;
    double last_video_pts = NAN;
    double skip_sum = 0;   /* L/R presses added up, not yet jumped */
    double stall_clock = -1; u64 stall_t = 0;   /* sound watchdog */
    video_watchdog_t video_watch = {0};
    u64 startup_video_t = 0, startup_t = 0, underrun_t = 0;
    int startup_frames = 0;
    u64 skip_t = 0;        /* time of the last L/R press (0: none pending) */
    u64 wall0 = 0;
    double wall_base = 0, last_status = 0, shown_pts = 0;
    int audio_tail = 0;
    u64 tail_wall = 0;
    double tail_base = 0;
    u64 last_bytes = 0, last_bytes_t = osGetTime();
    double kbps = 0;
    if (vp_start_at > 1 && (duration <= 0 || vp_start_at < duration - 2)) {   /* resume */
        vp_log("starting at %.0fs", vp_start_at);
        if (do_seek(c, vp_start_at)) { snprintf(err, errlen, "resume seek failed"); goto stop; }
        shown_pts = vp_start_at;
    }
    vp_start_at = 0;
    while (aptMainLoop()) {
        int failure = state_load(&c->fatal);
        if (failure) {
            snprintf(err, errlen, "%s", failure == MVD_STALLED ? "hardware video decoder stayed busy" :
                     "playback worker failed (memory or invalid decoder data)");
            break;
        }
        u64 it0 = svcGetSystemTick();
        c->loops++;
        hidScanInput();
        u32 k = hidKeysDown();
        /* lid closed: pause right away and ignore the buttons (the shoulder buttons can still be
         * pressed and would skip). The console does not always go to sleep with the lid shut - it
         * kept playing unseen. After opening, A continues as after any pause. */
        if ((c->loops & 15) == 0) {
            u8 open = 1;
            if (R_SUCCEEDED(PTMU_GetShellState(&open))) lid_closed = !open;
        }
        if (lid_closed) {
            k = 0;
            if (!paused) k = KEY_A;
        }
        if (g_ui && g_ui->tick && !lid_closed) g_ui->tick(k, shown_pts);
        if ((k & KEY_B) || vp_quit_req) break;
        if (k & KEY_A) {
            paused = !paused;
            if (audio_tail) {
                u64 now = osGetTime();
                if (paused) tail_base += (now - tail_wall) / 1000.0;
                tail_wall = now;
            }
            if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, paused || !started || sync_hold);
            if (!paused && c->aidx < 0) { wall0 = osGetTime(); wall_base = shown_pts; }
        }
        /* seeking: Left/Right jump 10 s at once; L/R add up 1 min per press and jump 1 s after the
         * last one (several minutes without loading in between); START asks for a minute */
        double seek_tgt = -1e9;
        if ((k & (KEY_L | KEY_R)) && duration > 0) {
            skip_sum += (k & KEY_R) ? 60 : -60;
            skip_t = osGetTime();
            last_status = 0;   /* show the target right away */
        }
        if ((k & (KEY_LEFT | KEY_RIGHT)) && duration > 0) {
            seek_tgt = shown_pts + skip_sum + ((k & KEY_RIGHT) ? 10 : -10);
            skip_sum = 0; skip_t = 0;
        }
        if (skip_t && osGetTime() - skip_t >= 1000) {
            seek_tgt = shown_pts + skip_sum;
            skip_sum = 0; skip_t = 0;
        }
        if ((k & KEY_START) && duration > 0) {
            if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, true);
            int m = ask_minute((int)shown_pts / 60, (int)duration / 60);
            gfxSetWide(c->scr_w > TOP_W);   /* the keyboard applet may have reset the top screen mode */
            c->cleared = 0;
            if (audio_tail) { tail_base = shown_pts; tail_wall = osGetTime(); }
            if (c->aidx < 0) { wall_base = shown_pts; wall0 = osGetTime(); }
            stall_t = osGetTime();          /* the clock stood still while the keyboard was open */
            video_watch = (video_watchdog_t){0};
            startup_video_t = startup_t = underrun_t = 0;
            if (m >= 0) { seek_tgt = m * 60.0; skip_sum = 0; skip_t = 0; }
            else if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, paused || !started || sync_hold);
            last_status = 0;
        }
        if (seek_tgt > -1e8) {
            if (seek_tgt > duration - 1) seek_tgt = duration - 1;
            if (seek_tgt < 0) seek_tgt = 0;
            if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, true);
            if (do_seek(c, seek_tgt)) { snprintf(err, errlen, "seek failed or worker stalled"); break; }
            video_watch = (video_watchdog_t){0};
            startup_video_t = startup_t = underrun_t = 0;
            started = sync_hold = audio_tail = 0;
            last_video_pts = NAN;
            shown_pts = seek_tgt;
        }

        /* prebuffer before starting (and after a seek / underrun) */
        LightLock_Lock(&c->lock);
        label_queue(c, 2);
        int ready_frames = c->r_count;
        double first_pts = ready_frames ? c->ring_pts[c->r_head] : shown_pts;
        LightLock_Unlock(&c->lock);
        int vready = c->vidx < 0 || ready_frames >= 2 || state_load(&c->decoder_done);
        audio_playhead audio = {0};
        if (c->ndsp_ok) audio = audio_position(c);
        int aready = c->aidx < 0 || state_load(&c->audio_done) ||
                     audio_prebuffer_ready(audio.free_slots, audio.ahead);
        if (!started && vready && aready && !paused) {
            started = 1;
            late_set(c, 0); /* decoder-owned catch-up flags were reset while parked */
            if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, false);
            wall0 = osGetTime();
            last_picture_time = wall0;
            if (first_pts >= 0) last_video_pts = first_pts;
            wall_base = first_pts >= 0 ? first_pts : shown_pts;
        }
        double clock;
        if (c->aidx >= 0) {
            clock = audio.clock;
            if (started && state_load(&c->audio_done) && !audio.pending) {
                /* A video tail can outlast the audio. Do not deadlock a full
                 * video ring waiting for a DSP clock that can never advance. */
                if (!audio_tail) {
                    audio_tail = 1;
                    tail_wall = osGetTime();
                    tail_base = clock > shown_pts ? clock : shown_pts;
                    if (!c->shown && first_pts > tail_base) tail_base = first_pts;
                }
                clock = tail_base + (paused ? 0 : (osGetTime() - tail_wall) / 1000.0);
            }
        } else clock = (started && !paused) ? wall_base + (osGetTime() - wall0) / 1000.0 : wall_base;
        /* watchdog: sound queued and playing, but the clock has not moved for 1.5 s - the audio
         * channel got stuck; start again from here instead of standing still */
        if (c->aidx >= 0 && started && !paused && !lid_closed && !sync_hold && audio.pending) {
            if (clock != stall_clock) { stall_clock = clock; stall_t = osGetTime(); }
            else if (osGetTime() - stall_t > 1500) {
                vp_log("sound stuck at %.1fs - restarting playback there", clock);
                if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, true);
                if (do_seek(c, clock)) { snprintf(err, errlen, "audio recovery seek failed"); break; }
                video_watch = (video_watchdog_t){0};
                startup_video_t = startup_t = underrun_t = 0;
                started = sync_hold = audio_tail = 0;
                last_video_pts = NAN;
                shown_pts = clock;
                stall_t = osGetTime();
                continue;
            }
        } else stall_t = osGetTime();
        int buffering = !started || (c->aidx >= 0 && !audio.pending && !state_load(&c->audio_done));
        int drawing = started && !paused && !lid_closed && c->vidx >= 0;
        int gpu_wait = 0;
        if (vp_debug && started && !paused) {   /* clock step per loop */
            double dc = clock - c->prev_clock;
            if (dc < c->dc_min) c->dc_min = dc;
            if (dc > c->dc_max) c->dc_max = dc;
        }
        c->prev_clock = clock;

        /* show the newest frame that is due (late frames are dropped) */
        if (drawing) {
            int show = -1, consume = 0;
            LightLock_Lock(&c->lock);
            c->catchup_clock = clock;
            label_queue(c, 2);
            int skip = 0;
            while (skip + 1 < c->r_count &&
                   c->ring_pts[(c->r_head + skip + 1) % c->nslot] <= clock + 0.02) {
                ++skip;
                label_queue(c, skip + 2);
            }
            if (skip < c->r_count) {
                int slot = (c->r_head + skip) % c->nslot;
                if (c->ring_pts[slot] <= clock + 0.02 || c->ring_pts[slot] < 0) {
                    show = slot; consume = skip + 1;
                }
            }
            LightLock_Unlock(&c->lock);
            if (show >= 0) {
                u64 b0 = svcGetSystemTick();
                double picture_pts = c->ring_pts[show];
                if (!gpu_draw(c, show, picture_pts >= 0 ? picture_pts : shown_pts)) {
                    c->gpu_busy++;
                    gpu_wait = 1;
                    goto video_progress;
                }
                last_video_pts = picture_pts >= 0 ? picture_pts : clock;
                last_picture_time = osGetTime();
                c->shown++;
                {   /* frame counter for the bottom screen */
                    u32 h = c->ring_hash[show];
                    c->fc_drawn++;
                    if (h != c->last_hash) c->fc_new++;
                    c->last_hash = h;
                }
                if (c->ring_pts[show] >= 0) shown_pts = c->ring_pts[show];
                LightLock_Lock(&c->lock);
                c->r_head = (c->r_head + consume) % c->nslot;
                c->r_count -= consume;
                c->skipped += consume - 1;
                LightLock_Unlock(&c->lock);
                u64 bt = svcGetSystemTick() - b0;
                c->blit_sum += bt; c->nblit++;
                if (bt > c->blit_max) c->blit_max = bt;
            }
        } else if (c->vidx < 0) shown_pts = clock;

video_progress:
        /* A frame submission is progress, even for an intentionally still image.
         * Require both elapsed time and a moving media clock, not a pixel hash. */
        if (c->vidx >= 0) {
            int queued, ring;
            double next = NAN;
            LightLock_Lock(&c->lock);
            if (!drawing) c->catchup_clock = NAN;
            queued = c->vq.count;
            ring = c->r_count;
            if (ring) {
                label_queue(c, 1);
                next = c->ring_pts[c->r_head];
            }
            LightLock_Unlock(&c->lock);
            int at_end = state_load(&c->decoder_done) && !queued && !ring;
            u64 watch_now = osGetTime();
            if (drawing && isfinite(last_video_pts)) {
                double lag = clock - last_video_pts;
                /* Keep decoder catch-up informed on the iterations that
                 * present nothing, which is exactly when lag can build up. */
                late_set(c, next > clock + 0.02 ? 0 : lag);
                if (vp_debug) {
                    if (!c->nav || lag < c->av_min) c->av_min = lag;
                    if (!c->nav || lag > c->av_max) c->av_max = lag;
                    c->av_sum += lag;
                    c->nav++;
                }
                if (c->ndsp_ok && !audio_tail) {
                    int hold = (sync_hold || !buffering) &&
                               playback_hold_audio(sync_hold, clock, last_video_pts, next,
                                                   at_end, c->frame_interval);
                    if (hold != sync_hold) {
                        sync_hold = hold;
                        ndspChnSetPaused(AUD_CH, sync_hold);
                        stall_t = watch_now;
                    }
                }
            } else late_set(c, 0);
            /* The media-clock watchdog handles normal playback. Once audio
             * is held, use wall time so a decoder/GPU stall still recovers. */
            int hold_limit = vp_net_stats.waiting && !ring && !queued ? 150000 : (c->sw_ok ? 10000 : 5000);
            int hold_stalled = drawing && sync_hold &&
                               watch_now - last_picture_time >= (u64)hold_limit;
            if (hold_stalled ||
                video_watchdog_step(&video_watch, watch_now, clock, (unsigned)c->shown,
                                    drawing && !sync_hold && !buffering && !at_end)) {
                vp_log("video stalled: clock %.2f picture %.2f vq=%d ring=%d phase=%d frames=%d gpu busy=%u",
                       clock, shown_pts, queued, ring, state_load(&c->dphase), state_load(&c->frames_out), c->gpu_busy);
                snprintf(err, errlen, "video stalled at %.1fs", shown_pts);
                break;
            }
            if (!started && !paused && !lid_closed && !vready && (queued || state_load(&c->dphase) || startup_video_t)) {
                int decoded = state_load(&c->frames_out);
                if (!startup_video_t || startup_frames != decoded) {
                    startup_video_t = watch_now; startup_frames = decoded;
                }
                else if (watch_now - startup_video_t >= 20000) {
                    snprintf(err, errlen, "video decoder failed to prebuffer"); break;
                }
            } else startup_video_t = 0;
        }

        if (!started && !paused && !lid_closed) {
            if (!startup_t) startup_t = osGetTime();
            else if (osGetTime() - startup_t >= 150000) {
                snprintf(err, errlen, "playback prebuffer timed out"); break;
            }
        } else startup_t = 0;

        /* Keep the network layer's two-minute reconnect window, but do not
         * allow indefinite buffering if it repeatedly fails to make progress. */
        if (started && buffering && !paused && !lid_closed) {
            if (!underrun_t) underrun_t = osGetTime();
            else if (osGetTime() - underrun_t >= 150000) {
                snprintf(err, errlen, "playback buffering timed out"); break;
            }
        } else underrun_t = 0;

        /* Both decoder workers have finished and their output has drained. */
        {
            int out_of_data = state_load(&c->decoder_done) &&
                              (c->aidx < 0 || (state_load(&c->audio_done) && !audio.pending));
            LightLock_Lock(&c->lock);
            int remaining_frames = c->r_count;
            LightLock_Unlock(&c->lock);
            if (!paused && !lid_closed && out_of_data && !remaining_frames) {
                if (c->reader_err) { char e[96]; av_strerror(c->reader_err, e, sizeof e); snprintf(err, errlen, "stream error: %s", e); }
                else if (duration > 0 && shown_pts < duration - 20)   /* the stream broke off: reopen there */
                    snprintf(err, errlen, "stream ended early at %d:%02d", (int)shown_pts / 60, (int)shown_pts % 60);
                break;
            }
        }

        u64 now = osGetTime();
        if (now - last_bytes_t >= 1000) {
            kbps = (vp_net_stats.bytes - last_bytes) * 8.0 / (now - last_bytes_t);
            last_bytes = vp_net_stats.bytes;
            last_bytes_t = now;
        }
        static u64 last_dbg;
        if (vp_debug && now - last_dbg >= 2000) {
            last_dbg = now;
            vp_log("dbg: started=%d ring=%d vq=%d aq=%d ahead=%.2f phase=%d frames=%d shown=%d skip=%d rfail=%d nproc=%d r=%08lx rr=%08lx pos=%.1f",
                   started, c->r_count, c->vq.count, c->aq.count, c->aidx >= 0 ? audio.ahead : -1.0, state_load(&c->dphase),
                   state_load(&c->frames_out), c->shown, c->skipped, c->render_fail, c->nproc, c->last_r, c->last_rr, shown_pts);
            const double tms = SYSCLOCK_ARM11 / 1000.0;
            vp_log("dbg2: loops=%d work avg %.1f max %.1f ms | draw n=%d avg %.1f max %.1f ms | sleep avg %.1f ms",
                   c->loops, c->loops ? c->work_sum / tms / c->loops : 0, c->work_max / tms,
                   c->nblit, c->nblit ? c->blit_sum / tms / c->nblit : 0, c->blit_max / tms,
                   c->loops ? c->vbl_sum / tms / c->loops : 0);
            vp_log("dbg3: frame pts gap min %.1f max %.1f ms | clock step per loop min %.1f max %.1f ms",
                   c->dp_min * 1000, c->dp_max * 1000, c->dc_min * 1000, c->dc_max * 1000);
            LightLock_Lock(&c->lock);
            int pending_pts = c->npts;
            LightLock_Unlock(&c->lock);
            vp_log("dbg4: mvd pictures: %d while processing, %d by render, %d drained; submitted=%u partial=%u calls=%d pending pts=%d busy output=%u",
                   c->n_proc_out, c->n_render_out, c->n_drain_out, c->submitted_pictures, c->partial_packets,
                   c->nproc, pending_pts, c->mvd_busy_output);
            vp_log("dbg6: frame copy n=%d avg %.1f max %.1f ms | packet decode n=%d avg %.1f max %.1f ms",
                   c->ncp, c->ncp ? c->cp_sum / tms / c->ncp : 0, c->cp_max / tms,
                   c->ndec, c->ndec ? c->dec_sum / tms / c->ndec : 0, c->dec_max / tms);
            vp_log("dbg7: audio minus picture avg %.0f min %.0f max %.0f ms (n=%d), decoder skips=%d gpu busy=%u hold=%d",
                   c->nav ? c->av_sum / c->nav * 1000 : 0,
                   c->av_min * 1000, c->av_max * 1000, c->nav, c->n_skipped_dec, c->gpu_busy, sync_hold);
            c->av_sum = 0; c->nav = 0;
            c->cp_sum = c->cp_max = c->dec_sum = c->dec_max = 0; c->ncp = c->ndec = 0;
            c->dp_min = c->dc_min = 1e9; c->dp_max = c->dc_max = -1e9;
            c->loops = c->nblit = 0;
            c->work_sum = c->work_max = c->blit_sum = c->blit_max = c->vbl_sum = 0;
        }
        if (now - c->fps_t >= 1000) {
            double k = c->fps_t ? 1000.0 / (now - c->fps_t) : 0;
            c->fps_drawn = (int)(c->fc_drawn * k + 0.5);
            c->fps_new = (int)(c->fc_new * k + 0.5);
            c->fps_dec = (int)((state_load(&c->frames_out) - c->fc_dec0) * k + 0.5);
            c->fc_drawn = c->fc_new = 0; c->fc_dec0 = state_load(&c->frames_out); c->fps_t = now;
        }
        if (g_ui && g_ui->status && now - last_status >= 250) {
            vp_state s = { shown_pts, duration, pq_span(c, &c->vq, c->vtb), buffering || sync_hold, paused,
                           c->vpar ? c->vpar->width : 0, c->vpar ? c->vpar->height : 0, vcodec, kbps };
            s.fps_drawn = c->fps_drawn; s.fps_new = c->fps_new; s.fps_dec = c->fps_dec;
            s.seek_to = -1;
            s.sw_dec = c->sw_ok;
            if (skip_t) s.seek_to = fmax(0, fmin(duration - 1, shown_pts + skip_sum));
            g_ui->status(title, &s);
            last_status = now;
        }
        u64 wt = svcGetSystemTick() - it0;
        c->work_sum += wt;
        if (wt > c->work_max) c->work_max = wt;
        u64 v0 = svcGetSystemTick();
        /* Retry a busy GPU promptly. Every wait is bounded, including after
         * a backlight change or an APT transition. The media clock still
         * selects the next frame and Citro3D still owns the DMA queue. */
        svcSleepThread(gpu_wait ? 2000000 : 8000000);
        c->vbl_sum += svcGetSystemTick() - v0;
    }
    ret = 0;
stop:
    vp_log("stopping: threads");
    state_store(&c->quit, 1);
    vp_net_abort = 1;
    if (c->ndsp_ok) ndspChnSetPaused(AUD_CH, true);
    Thread workers[] = {treader, tdec, taud};
    u64 stop_deadline = osGetTime() + 8000;
    for (unsigned i = 0; i < sizeof workers / sizeof workers[0]; i++) {
        if (!workers[i]) continue;
        u64 now = osGetTime();
        u64 remaining = now < stop_deadline ? (stop_deadline - now) * 1000000ULL : 0;
        if (threadJoin(workers[i], remaining) != 0) {
            /* A live worker still owns c, FFmpeg or MVD. Freeing them, reopening
             * a player, or invoking normal destructors is unsafe. Exit the process
             * as a last resort; a wedged system service can still require reboot. */
            svcExitProcess();
            for (;;) svcSleepThread(1000000000LL);
        }
        threadFree(workers[i]);
    }
    vp_log("stopping: threads done");
out:
    { const char *why = vp_net_startup_error(); if (why) snprintf(err, errlen, "%s", why); }
    vp_net_startup_end();
    vp_net_abort = 1;
    if (c->ndsp_ok) { ndspChnWaveBufClear(AUD_CH); ndspChnReset(AUD_CH); ndspExit(); }
    if (c->fmt) avformat_close_input(&c->fmt);
    if (c->vpar) avcodec_parameters_free(&c->vpar);
    vp_net_pool_end();
    vp_net_abort = 0;
    pq_clear(c, &c->vq); pq_clear(c, &c->aq);
    pq_clear(c, &c->pv); pq_clear(c, &c->pa);
    if (c->actx) avcodec_free_context(&c->actx);
    swr_free(&c->swr);
    av_channel_layout_uninit(&c->swr_layout);
    if (c->aframe) av_frame_free(&c->aframe);
    if (c->mvd_ok) {
        /* Only possible before decoder thread creation. Bound startup-failure cleanup too. */
        Thread cleanup = threadCreate(mvd_cleanup_thread, c, 32 * 1024, prio, -2, false);
        if (!cleanup || threadJoin(cleanup, 8000000000ULL) != 0) {
            svcExitProcess();
            for (;;) svcSleepThread(1000000000LL);
        }
        threadFree(cleanup);
    }
    if (c->vctx) avcodec_free_context(&c->vctx);
    if (c->vframe) av_frame_free(&c->vframe);
    if (c->y2r_frame) av_frame_free(&c->y2r_frame);
    if (c->y2r_event) { svcCloseHandle(c->y2r_event); c->y2r_event = 0; }
    if (c->y2r_ok) { y2rExit(); c->y2r_ok = 0; }
    if (c->sw_yuv) linearFree(c->sw_yuv);
    if (c->mvd_in) linearFree(c->mvd_in);
    for (unsigned i = 0; i < 2; i++)
        if (c->mvd_render_buffer[i]) linearFree(c->mvd_render_buffer[i]);
    if (vp_debug && c->nsig == SIG_N)
        for (int i = 0; i < SIG_N; i++) {
            char h[40];
            for (int k = 0; k < 16; k++) snprintf(h + k * 2, 3, "%02x", c->sig[i][k]);
            vp_log("sig %d %.3f %s", i, c->sig_pts[i], h);
        }
    if (c->wbdata) linearFree(c->wbdata);
    vp_log("stopping: gpu");
    if (!gpu_idle(c)) {
        vp_log("fatal: GPU did not drain; exiting without freeing DMA buffers");
        svcExitProcess();
        for (;;) svcSleepThread(1000000000LL);
    }
    if (c->gpu_ok) {
        for (int n = 0; n < c->ntx * c->nty; n++) if (c->rtex[n].data) C3D_TexDelete(&c->rtex[n]);
        if (c->stex_ok) C3D_TexDelete(&c->stex);
        if (c->target) C3D_RenderTargetDelete(c->target);
        if (c->c2d_ok) C2D_Fini();
        C3D_Fini();
    }
    for (int i = 0; i < VRING; i++) if (c->ring[i]) linearFree(c->ring[i]);
    if (c->stage) linearFree(c->stage);
    free(open_url);
    free(c);
    if (!aptShouldClose()) {
        gfxSetScreenFormat(GFX_TOP, old_fmt);
        gfxSetWide(false);
        gfxSet3D(old_3d);
        if (fmt_changed) clear_top(TOP_W);
    }
    if (err[0]) { vp_log("error: %s", err); ret = -1; }
    return ret;
}
