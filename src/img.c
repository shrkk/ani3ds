/* see img.h. Two worker threads (core 2 on the New 3DS) download and decode; the main thread
 * only copies finished pictures into textures. The newest request goes first, requests that
 * were not drawn for a while are dropped, so scrolling past many covers stays cheap. */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <turbojpeg.h>
#include <png.h>
#include "img.h"
#include "net.h"
#include "thread_cfg.h"

#define NENT 200
#define NWORK 2
#define TEX_BUDGET_N3DS (10u << 20)   /* GPU copies (linear memory) */
#define TEX_BUDGET_O3DS (6u << 20)
#define RAW_BUDGET_N3DS (3u << 20)    /* downloaded files kept in the heap for re-decoding */
#define RAW_BUDGET_O3DS (2u << 20)
#define FADE_MS 180

enum { E_EMPTY, E_IDLE, E_QUEUED, E_LOADING, E_DECODED, E_READY, E_FAILED };

typedef struct {
    u32 hash;
    u8 kind, state;
    u32 want;               /* frame it was last asked for */
    u64 shown;              /* when it went on the GPU (fade-in); when it failed */
    u8 fails;
    u8 *raw;                /* the downloaded file */
    size_t nraw;
    u32 *pix;               /* decoded and tiled, waiting for the main thread */
    int tw, th, iw, ih;
    C3D_Tex tex;
    Tex3DS_SubTexture sub;
    C2D_Image img;
    char url[176];
} ent_t;

static ent_t g_e[NENT];
static void raw_budget(size_t budget);
static LightLock g_lock;
static LightEvent g_work;
static Thread g_th[NWORK];
static volatile int g_quit, g_stop;
static int g_on = 1, g_init, g_fade, g_o3ds;
static u32 g_frame = 1000;
static size_t g_tex, g_raw;
static int g_new;

static size_t tex_budget(void) { return g_o3ds ? TEX_BUDGET_O3DS : TEX_BUDGET_N3DS; }
static size_t raw_budget_cap(void) { return g_o3ds ? RAW_BUDGET_O3DS : RAW_BUDGET_N3DS; }

static u32 fnv(const char *s)
{
    u32 h = 2166136261u;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

/* ask the image hosts for the size that is shown (AniList "small" covers are 100x141,
 * TMDB w500 backdrops / w300 stills): little to download, decoded quickly */
static void sized_url(const char *u, int kind, char *out, size_t cap)
{
    snprintf(out, cap, "%s", u);
    char *p, rest[176];
    if (kind == IMG_COVER && (p = strstr(out, "/media/anime/cover/"))) {
        char *s = p + strlen("/media/anime/cover/"), *e = strchr(s, '/');
        if (e) { snprintf(rest, sizeof rest, "%s", e); snprintf(s, cap - (s - out), "small%s", rest); }
    } else if ((p = strstr(out, "image.tmdb.org/t/p/"))) {
        char *s = p + strlen("image.tmdb.org/t/p/"), *e = strchr(s, '/');
        const char *sz = kind == IMG_STILL ? "w300" : kind == IMG_BACKDROP ? (g_o3ds ? "w500" : "w780") : "w500";
        if (e) { snprintf(rest, sizeof rest, "%s", e); snprintf(s, cap - (s - out), "%s%s", sz, rest); }
    }
}

static void kind_max(int kind, int *mw, int *mh)
{
    switch (kind) {
    case IMG_COVER: *mw = 128; *mh = 192; break;
    case IMG_BACKDROP: *mw = g_o3ds ? 400 : 800; *mh = g_o3ds ? 240 : 480; break;
    case IMG_COVER_BG: *mw = g_o3ds ? 256 : 512; *mh = g_o3ds ? 256 : 768; break;
    default: *mw = 256; *mh = 128; break;
    }
}

/* ------------------------------------------------------------ decoding (worker threads) */
static u8 *jpeg_dec(const u8 *d, size_t n, int mw, int mh, int *ow, int *oh)
{
    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    if (!tj) return NULL;
    u8 *out = NULL;
    if (!tj3DecompressHeader(tj, d, n)) {
        int W = tj3Get(tj, TJPARAM_JPEGWIDTH), H = tj3Get(tj, TJPARAM_JPEGHEIGHT);
        int nsf = 0;
        tjscalingfactor *sf = tj3GetScalingFactors(&nsf);
        tjscalingfactor best = { 1, 8 };
        int bw = 0;
        /* the largest decode (<= 1:1) that fits, DCT scaling makes the smaller ones nearly free */
        for (int i = 0; i < nsf; i++) {
            if (sf[i].num > sf[i].denom) continue;
            int sw = TJSCALED(W, sf[i]), sh = TJSCALED(H, sf[i]);
            if (sw <= mw && sh <= mh && sw > bw) { best = sf[i]; bw = sw; }
        }
        if (W > 0 && H > 0 && W <= 4096 && H <= 4096) {
            tj3SetScalingFactor(tj, best);
            tj3Set(tj, TJPARAM_FASTDCT, 1);
            tj3Set(tj, TJPARAM_FASTUPSAMPLE, 1);
            int sw = TJSCALED(W, best), sh = TJSCALED(H, best);
            out = malloc((size_t)sw * sh * 3);
            if (out && tj3Decompress8(tj, d, n, out, sw * 3, TJPF_RGB) && tj3GetErrorCode(tj) != TJERR_WARNING) {
                free(out);
                out = NULL;
            }
            if (out) { *ow = sw; *oh = sh; }
        }
    }
    tj3Destroy(tj);
    return out;
}

static u8 *png_dec(const u8 *d, size_t n, int *ow, int *oh)
{
    png_image im;
    memset(&im, 0, sizeof im);
    im.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&im, d, n)) return NULL;
    if (im.width > 2048 || im.height > 2048) { png_image_free(&im); return NULL; }
    im.format = PNG_FORMAT_RGBA;
    u8 *out = malloc(PNG_IMAGE_SIZE(im));
    if (!out || !png_image_finish_read(&im, NULL, out, 0, NULL)) { free(out); png_image_free(&im); return NULL; }
    *ow = im.width;
    *oh = im.height;
    return out;
}

/* average k x k blocks so it fits mw x mh */
static u8 *shrink(const u8 *s, int comp, int *w, int *h, int mw, int mh)
{
    int k = 1;
    while ((*w + k - 1) / k > mw || (*h + k - 1) / k > mh) k++;
    int nw = *w / k, nh = *h / k;
    if (nw < 1 || nh < 1) return NULL;
    u8 *o = malloc((size_t)nw * nh * comp);
    if (!o) return NULL;
    for (int y = 0; y < nh; y++)
        for (int x = 0; x < nw; x++)
            for (int c = 0; c < comp; c++) {
                unsigned sum = 0;
                for (int dy = 0; dy < k; dy++)
                    for (int dx = 0; dx < k; dx++) sum += s[((size_t)(y * k + dy) * *w + x * k + dx) * comp + c];
                o[((size_t)y * nw + x) * comp + c] = sum / (k * k);
            }
    *w = nw;
    *h = nh;
    return o;
}

/* into the GPU's tiled RGBA8 layout (8x8 tiles, Morton order inside). Covers get rounded corners;
 * one extra row and column repeat the edge so filtering at the border does not pull in black. */
static u32 *to_tex(const u8 *src, int comp, int w, int h, int kind, int *otw, int *oth)
{
    int tw = 8, th = 8;
    while (tw < w) tw <<= 1;
    while (th < h) th <<= 1;
    u32 *pix = calloc((size_t)tw * th, 4);
    if (!pix) return NULL;
    float r = kind == IMG_COVER ? w * 0.07f : 0;
    for (int y = 0; y < th && y <= h; y++) {
        int sy = y < h ? y : h - 1;
        for (int x = 0; x < tw && x <= w; x++) {
            int sx = x < w ? x : w - 1;
            const u8 *p = src + ((size_t)sy * w + sx) * comp;
            u32 a = comp == 4 ? p[3] : 255;
            if (r > 0) {
                float fx = sx + 0.5f, fy = sy + 0.5f, dx = 0, dy = 0;
                if (fx < r) dx = r - fx; else if (fx > w - r) dx = fx - (w - r);
                if (fy < r) dy = r - fy; else if (fy > h - r) dy = fy - (h - r);
                if (dx > 0 && dy > 0) {
                    float cov = r - sqrtf(dx * dx + dy * dy) + 0.5f;
                    if (cov <= 0) a = 0;
                    else if (cov < 1) a = (u32)(a * cov);
                }
            }
            int i = ((y >> 3) * (tw >> 3) + (x >> 3)) * 64 +
                    ((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3));
            pix[i] = (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | a;
        }
    }
    *otw = tw;
    *oth = th;
    return pix;
}

static u32 *decode(const u8 *d, size_t n, int kind, int *tw, int *th, int *iw, int *ih)
{
    int mw, mh, w = 0, h = 0, comp = 3;
    kind_max(kind, &mw, &mh);
    u8 *px = NULL;
    if (n > 3 && d[0] == 0xFF && d[1] == 0xD8) px = jpeg_dec(d, n, mw, mh, &w, &h);
    else if (n > 8 && !memcmp(d, "\x89PNG", 4)) { px = png_dec(d, n, &w, &h); comp = 4; }
    if (!px) return NULL;
    if (w > mw || h > mh) {
        u8 *s = shrink(px, comp, &w, &h, mw, mh);
        free(px);
        px = s;
        if (!px) return NULL;
    }
    u32 *t = to_tex(px, comp, w, h, kind, tw, th);
    free(px);
    *iw = w;
    *ih = h;
    return t;
}

/* ------------------------------------------------------------ workers */
/* lock held: the queued picture that was asked for last; ones not drawn for ~1.5 s are dropped */
static ent_t *pick(void)
{
    ent_t *best = NULL;
    for (int i = 0; i < NENT; i++) {
        ent_t *e = &g_e[i];
        if (e->state != E_QUEUED) continue;
        if (g_frame - e->want > 90) { e->state = E_IDLE; continue; }
        if (!best || e->want > best->want) best = e;
    }
    return best;
}

static void worker(void *arg)
{
    (void)arg;
    CURL *client = NULL;
    for (;;) {
        LightEvent_Wait(&g_work);
        if (g_quit) break;
        LightLock_Lock(&g_lock);
        ent_t *e = g_stop ? NULL : pick();
        if (!e) {
            LightEvent_Clear(&g_work);
            LightLock_Unlock(&g_lock);
            continue;
        }
        e->state = E_LOADING;
        char url[176];
        memcpy(url, e->url, sizeof url);
        int kind = e->kind;
        const u8 *raw = e->raw;   /* not freed while E_LOADING */
        size_t nraw = e->nraw;
        LightLock_Unlock(&g_lock);

        u8 *got = NULL;
        size_t ngot = 0;
        if (!raw) {
            long st = 0;
            char err[128];
            if (!client) client = curl_easy_init();
            got = (u8 *)net_image_get(client, url, &st, &ngot, err, sizeof err);
            if (got && st != 200) { free(got); got = NULL; }
            raw = got;
            nraw = ngot;
        }
        int tw = 0, th = 0, iw = 0, ih = 0;
        u32 *pix = raw ? decode(raw, nraw, kind, &tw, &th, &iw, &ih) : NULL;

        LightLock_Lock(&g_lock);
        if (got) {
            if (pix) { e->raw = got; e->nraw = ngot; g_raw += ngot; }
            else free(got);
        }
        if (pix) {
            e->pix = pix;
            e->tw = tw; e->th = th; e->iw = iw; e->ih = ih;
            e->state = E_DECODED;
            g_new = 1;
        } else {
            e->state = E_FAILED;
            e->fails++;
            e->shown = osGetTime();
        }
        LightLock_Unlock(&g_lock);
    }
    if (client) curl_easy_cleanup(client);
}

void img_init(void)
{
    if (g_init) return;
    LightLock_Init(&g_lock);
    LightEvent_Init(&g_work, RESET_STICKY);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    g_o3ds = !n3ds;
    int nwork = n3ds ? NWORK : 1;
    ani_thread_cfg cfg = ani_thread_config(ANI_THREAD_IMG, n3ds ? 1 : 0, 0, prio);
    for (int i = 0; i < nwork; i++) {
        g_th[i] = threadCreate(worker, NULL, 96 * 1024, cfg.prio, cfg.core, false);
        if (!g_th[i] && cfg.fallback_core != cfg.core)
            g_th[i] = threadCreate(worker, NULL, 96 * 1024, cfg.fallback_prio, cfg.fallback_core, false);
    }
    g_init = 1;
}

int img_exit(void)
{
    if (!g_init) return 0;
    img_drop_textures();
    g_quit = 1;
    LightEvent_Signal(&g_work);
    int all = 1;
    for (int i = 0; i < NWORK; i++)
        if (g_th[i]) {
            if (threadJoin(g_th[i], 3000000000ULL) == 0) threadFree(g_th[i]);
            else all = 0;   /* still in a download: leave it, the process ends anyway */
        }
    if (all)
        for (int i = 0; i < NENT; i++) { free(g_e[i].raw); free(g_e[i].pix); g_e[i].raw = NULL; g_e[i].pix = NULL; }
    g_init = 0;
    return all ? 0 : 1;
}

void img_enable(int on) { g_on = on; }

/* ------------------------------------------------------------ main thread */
static ent_t *find(u32 h, const char *u, int kind)
{
    for (int i = 0; i < NENT; i++) {
        ent_t *e = &g_e[i];
        if (e->state != E_EMPTY && e->hash == h && e->kind == kind && !strcmp(e->url, u)) return e;
    }
    return NULL;
}

/* a free entry, else the one asked for longest ago that is only remembered (no texture, not busy) */
static ent_t *slot(void)
{
    ent_t *o = NULL;
    for (int i = 0; i < NENT; i++) {
        ent_t *e = &g_e[i];
        if (e->state == E_EMPTY) return e;
        if ((e->state == E_IDLE || e->state == E_FAILED) && (!o || e->want < o->want)) o = e;
    }
    if (o) {
        if (o->raw) { free(o->raw); g_raw -= o->nraw; }
        o->raw = NULL;
        o->nraw = 0;
        o->state = E_EMPTY;
    }
    return o;
}

const C2D_Image *img_get(const char *url, int kind, float *alpha)
{
    if (alpha) *alpha = 1;
    if (!g_init || !g_on || !url || !url[0]) return NULL;
    char u[176];
    sized_url(url, kind, u, sizeof u);
    u32 h = fnv(u);
    const C2D_Image *r = NULL;
    LightLock_Lock(&g_lock);
    ent_t *e = find(h, u, kind);
    if (!e && (e = slot())) {
        memset(e, 0, sizeof *e);
        e->hash = h;
        e->kind = kind;
        snprintf(e->url, sizeof e->url, "%s", u);
        e->state = E_IDLE;
    }
    if (e) {
        e->want = g_frame;
        if (e->state == E_FAILED && e->fails < 3 && osGetTime() - e->shown > 8000u * e->fails) e->state = E_IDLE;
        if (e->state == E_IDLE && !g_stop) { e->state = E_QUEUED; LightEvent_Signal(&g_work); }
        else if (e->state == E_QUEUED) LightEvent_Signal(&g_work);
        else if (e->state == E_READY) {
            r = &e->img;
            u64 t = osGetTime() - e->shown;
            if (t < FADE_MS) { g_fade = 1; if (alpha) *alpha = t / (float)FADE_MS; }
        }
    }
    LightLock_Unlock(&g_lock);
    return r;
}

void img_frame(void) { g_frame++; g_fade = 0; }
int img_fading(void) { return g_fade; }

int img_poll(void)
{
    if (!g_init) return 0;
    int n = 0;
    LightLock_Lock(&g_lock);
    if (g_new) {
        g_new = 0;
        for (int i = 0; i < NENT; i++) {
            ent_t *e = &g_e[i];
            if (e->state != E_DECODED) continue;
            if (g_stop || !C3D_TexInit(&e->tex, e->tw, e->th, GPU_RGBA8)) {
                free(e->pix);
                e->pix = NULL;
                e->state = g_stop ? E_IDLE : E_FAILED;
                continue;
            }
            memcpy(e->tex.data, e->pix, (size_t)e->tw * e->th * 4);
            C3D_TexFlush(&e->tex);
            C3D_TexSetFilter(&e->tex, GPU_LINEAR, GPU_LINEAR);
            C3D_TexSetWrap(&e->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
            free(e->pix);
            e->pix = NULL;
            e->sub.width = e->iw;
            e->sub.height = e->ih;
            e->sub.left = 0;
            e->sub.top = 1.0f;
            e->sub.right = (float)e->iw / e->tw;
            e->sub.bottom = 1.0f - (float)e->ih / e->th;
            e->img.tex = &e->tex;
            e->img.subtex = &e->sub;
            e->shown = osGetTime();
            e->state = E_READY;
            g_tex += (size_t)e->tw * e->th * 4;
            n++;
        }
    }
    while (g_tex > tex_budget()) {   /* GPU copies not drawn in the last frames, oldest first */
        ent_t *o = NULL;
        for (int i = 0; i < NENT; i++) {
            ent_t *e = &g_e[i];
            if (e->state == E_READY && g_frame - e->want > 2 && (!o || e->want < o->want)) o = e;
        }
        if (!o) break;
        C3D_TexDelete(&o->tex);
        g_tex -= (size_t)o->tw * o->th * 4;
        o->state = E_IDLE;
    }
    raw_budget(raw_budget_cap());
    LightLock_Unlock(&g_lock);
    return n;
}

void img_drop_textures(void)
{
    if (!g_init) return;
    LightLock_Lock(&g_lock);
    g_stop = 1;
    for (int i = 0; i < NENT; i++) {
        ent_t *e = &g_e[i];
        if (e->state == E_READY) { C3D_TexDelete(&e->tex); e->state = E_IDLE; }
        else if (e->state == E_DECODED) { free(e->pix); e->pix = NULL; e->state = E_IDLE; }
        else if (e->state == E_QUEUED) e->state = E_IDLE;
    }
    g_tex = 0;
    LightLock_Unlock(&g_lock);
}

static void raw_budget(size_t budget)   /* lock held */
{
    while (g_raw > budget) {
        ent_t *o = NULL;
        for (int i = 0; i < NENT; i++) {
            ent_t *e = &g_e[i];
            if (e->raw && e->state != E_LOADING && (!o || e->want < o->want)) o = e;
        }
        if (!o) break;
        free(o->raw);
        g_raw -= o->nraw;
        o->raw = NULL;
        o->nraw = 0;
        if (o->state == E_IDLE || o->state == E_FAILED) o->state = E_EMPTY;
    }
}

void img_trim(size_t keep)
{
    if (!g_init) return;
    LightLock_Lock(&g_lock);
    raw_budget(keep);
    LightLock_Unlock(&g_lock);
}

void img_resume(void)
{
    LightLock_Lock(&g_lock);
    g_stop = 0;
    LightLock_Unlock(&g_lock);
}
