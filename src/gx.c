/* see gx.h */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "gx.h"

static C3D_RenderTarget *g_top, *g_bot;
static C2D_TextBuf g_tb;
static int g_ok, g_c3d, g_c2d, g_allow_wide = 1, g_want_wide, g_wide_on, g_shadow;
static float g_lf = 30;            /* line feed of the system font at scale 1 */
static float g_asc[128];           /* advance widths of ASCII at scale 1 */
static const char *g_ell = "\xe2\x80\xa6";

int gx_ready(void) { return g_ok; }

/* C2D_CreateScreenTarget is always 400 wide: the 800 px one by hand (like the player's) */
static C3D_RenderTarget *top_target(int wide)
{
    if (!wide) return C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    C3D_RenderTarget *t = C3D_RenderTargetCreate(SCR_H, TOP_W * 2, GPU_RB_RGBA8, GPU_RB_DEPTH16);
    if (t)
        C3D_RenderTargetSetOutput(t, GFX_TOP, GFX_LEFT,
            GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
            GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
            GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO));
    return t;
}

void gx_set_allow_wide(int allow)
{
    g_allow_wide = allow ? 1 : 0;
    if (!g_allow_wide) gx_set_wide(0);
}

void gx_set_wide(int on)
{
    if (!g_allow_wide) on = 0;
    g_want_wide = on;
    if (!g_ok || on == g_wide_on) return;
    C3D_RenderTargetDelete(g_top);   /* waits until the GPU is done with it */
    gfxSetWide(on);
    g_top = top_target(on);
    if (!g_top && on) { gfxSetWide(false); g_top = top_target(0); on = 0; }
    g_wide_on = on;
}

int gx_init(void)
{
    if (g_ok) return 0;
    gfxSetScreenFormat(GFX_TOP, GSP_BGR8_OES);
    gfxSetScreenFormat(GFX_BOTTOM, GSP_BGR8_OES);
    gfxSetDoubleBuffering(GFX_TOP, true);
    gfxSetDoubleBuffering(GFX_BOTTOM, true);
    gfxSet3D(false);
    gfxSetWide(g_want_wide);
    if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE)) return -1;
    g_c3d = 1;
    if (!C2D_Init(6144)) { gx_fini(); return -1; }
    g_c2d = 1;
    C2D_Prepare();
    g_wide_on = g_want_wide;
    g_top = top_target(g_wide_on);
    if (!g_top && g_wide_on) { gfxSetWide(false); g_wide_on = 0; g_top = top_target(0); }
    g_bot = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    if (!g_top || !g_bot) { gx_fini(); return -1; }
    if (!g_tb) g_tb = C2D_TextBufNew(8192);
    fontEnsureMapped();
    FINF_s *fi = fontGetInfo(NULL);
    if (fi) {
        g_lf = fi->lineFeed;
        if (fontGlyphIndexFromCodePoint(NULL, 0x2026) == fi->alterCharIndex) g_ell = "...";
    }
    for (int c = 0; c < 128; c++) {
        charWidthInfo_s *w = fontGetCharWidthInfo(NULL, fontGlyphIndexFromCodePoint(NULL, c < 32 ? ' ' : c));
        g_asc[c] = w ? w->charWidth : 8;
    }
    g_ok = 1;
    return 0;
}

void gx_fini(void)
{
    if (g_top) C3D_RenderTargetDelete(g_top);
    if (g_bot) C3D_RenderTargetDelete(g_bot);
    g_top = g_bot = NULL;
    if (g_c2d) C2D_Fini();
    if (g_c3d) C3D_Fini();
    if (g_wide_on) gfxSetWide(false);   /* the console (classic interface, playback status) is 400 px */
    g_ok = g_c2d = g_c3d = g_wide_on = 0;
}

void gx_frame_begin(void)
{
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    C2D_TextBufClear(g_tb);
}
void gx_target_top(u32 c)
{
    C2D_TargetClear(g_top, c);
    C2D_SceneBegin(g_top);
    C2D_ViewReset();   /* 800 px too: citro2d spreads the 400 x 240 layout over the wide target (twice the detail across) */
}
void gx_target_bottom(u32 c)
{
    C2D_TargetClear(g_bot, c);
    C2D_SceneBegin(g_bot);
    C2D_ViewReset();
}
void gx_shadow(int on) { g_shadow = on; }
void gx_frame_end(void) { C3D_FrameEnd(0); }

/* ------------------------------------------------------------ shapes */
void gx_rect(float x, float y, float w, float h, u32 c) { if (w > 0 && h > 0) C2D_DrawRectSolid(x, y, 0, w, h, c); }
void gx_vgrad(float x, float y, float w, float h, u32 t, u32 b) { if (w > 0 && h > 0) C2D_DrawRectangle(x, y, 0, w, h, t, t, b, b); }
void gx_hgrad(float x, float y, float w, float h, u32 l, u32 r) { if (w > 0 && h > 0) C2D_DrawRectangle(x, y, 0, w, h, l, r, l, r); }
void gx_circle(float x, float y, float r, u32 c) { C2D_DrawCircleSolid(x, y, 0, r, c); }
void gx_tri(float x1, float y1, float x2, float y2, float x3, float y3, u32 c) { C2D_DrawTriangle(x1, y1, c, x2, y2, c, x3, y3, c, 0); }

/* cos/sin of 0..90 degrees in 4 steps */
static const float k_c[5] = { 1.0f, 0.92388f, 0.70711f, 0.38268f, 0.0f };
static const float k_s[5] = { 0.0f, 0.38268f, 0.70711f, 0.92388f, 1.0f };

/* point i (0..4) of the quarter circle in quadrant q (0: +x..+y, 1: +y..-x, 2: -x..-y, 3: -y..+x) */
static void qpt(int q, int i, float r, float *x, float *y)
{
    float c = k_c[i] * r, s = k_s[i] * r;
    switch (q) {
    case 0: *x = c; *y = s; break;
    case 1: *x = -s; *y = c; break;
    case 2: *x = -c; *y = -s; break;
    default: *x = s; *y = -c; break;
    }
}

static void corner_fan(float cx, float cy, float r, int q, u32 c)
{
    float px, py, qx, qy;
    qpt(q, 0, r, &px, &py);
    for (int i = 1; i <= 4; i++) {
        qpt(q, i, r, &qx, &qy);
        C2D_DrawTriangle(cx, cy, c, cx + px, cy + py, c, cx + qx, cy + qy, c, 0);
        px = qx; py = qy;
    }
}

void gx_rrect(float x, float y, float w, float h, float r, u32 c)
{
    if (w <= 0 || h <= 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r < 1) { gx_rect(x, y, w, h, c); return; }
    gx_rect(x + r, y, w - 2 * r, h, c);
    gx_rect(x, y + r, r, h - 2 * r, c);
    gx_rect(x + w - r, y + r, r, h - 2 * r, c);
    corner_fan(x + r, y + r, r, 2, c);
    corner_fan(x + w - r, y + r, r, 3, c);
    corner_fan(x + w - r, y + h - r, r, 0, c);
    corner_fan(x + r, y + h - r, r, 1, c);
}

static void corner_ring(float cx, float cy, float r, float t, int q, u32 c)
{
    float po[2], pi[2], qo[2], qi[2];
    qpt(q, 0, r, &po[0], &po[1]);
    qpt(q, 0, r - t, &pi[0], &pi[1]);
    for (int i = 1; i <= 4; i++) {
        qpt(q, i, r, &qo[0], &qo[1]);
        qpt(q, i, r - t, &qi[0], &qi[1]);
        C2D_DrawTriangle(cx + po[0], cy + po[1], c, cx + qo[0], cy + qo[1], c, cx + pi[0], cy + pi[1], c, 0);
        C2D_DrawTriangle(cx + pi[0], cy + pi[1], c, cx + qo[0], cy + qo[1], c, cx + qi[0], cy + qi[1], c, 0);
        memcpy(po, qo, sizeof po);
        memcpy(pi, qi, sizeof pi);
    }
}

void gx_frame_rr(float x, float y, float w, float h, float r, float t, u32 c)
{
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r < t) r = t;
    gx_rect(x + r, y, w - 2 * r, t, c);
    gx_rect(x + r, y + h - t, w - 2 * r, t, c);
    gx_rect(x, y + r, t, h - 2 * r, c);
    gx_rect(x + w - t, y + r, t, h - 2 * r, c);
    corner_ring(x + r, y + r, r, t, 2, c);
    corner_ring(x + w - r, y + r, r, t, 3, c);
    corner_ring(x + w - r, y + h - r, r, t, 0, c);
    corner_ring(x + r, y + h - r, r, t, 1, c);
}

/* ------------------------------------------------------------ text */
static u32 next_cp(const char **ps)
{
    const unsigned char *p = (const unsigned char *)*ps;
    u32 c = *p++;
    if (c >= 0xC0) {
        int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
        c &= 0x3F >> n;
        for (; n && (*p & 0xC0) == 0x80; n--) c = c << 6 | (*p++ & 0x3F);
    } else if (c >= 0x80) c = '?';
    *ps = (const char *)p;
    return c;
}

static float cp_w(u32 cp)
{
    if (cp < 128) return g_asc[cp];
    charWidthInfo_s *w = fontGetCharWidthInfo(NULL, fontGlyphIndexFromCodePoint(NULL, cp));
    return w ? w->charWidth : 8;
}

/* width of s up to end (or NUL / newline), scale 1 */
static float span_w(const char *s, const char *end)
{
    float w = 0;
    while (*s && *s != '\n' && (!end || s < end)) w += cp_w(next_cp(&s));
    return w;
}

float gx_line_h(float scale) { return g_lf * scale; }

float gx_text_w(const char *s, float scale)
{
    float best = 0;
    if (!s) return 0;
    for (;;) {
        float w = span_w(s, NULL);
        if (w > best) best = w;
        const char *nl = strchr(s, '\n');
        if (!nl) break;
        s = nl + 1;
    }
    return best * scale;
}

static void draw(float x, float y, float scale, u32 c, const char *s, u32 flags)
{
    if (!s || !*s || !g_ok) return;
    C2D_Text t;
    C2D_TextParse(&t, g_tb, s);
    if (g_shadow) C2D_DrawText(&t, C2D_WithColor | flags, x + 1, y + 1, 0, scale, scale, C2D_Color32(0, 0, 0, (c >> 24) * 3 / 4));
    C2D_DrawText(&t, C2D_WithColor | flags, x, y, 0, scale, scale, c);
}

void gx_text(float x, float y, float scale, u32 c, const char *s) { draw(x, y, scale, c, s, 0); }
void gx_text_r(float r, float y, float scale, u32 c, const char *s) { draw(r, y, scale, c, s, C2D_AlignRight); }
void gx_text_c(float m, float y, float scale, u32 c, const char *s) { draw(m, y, scale, c, s, C2D_AlignCenter); }

float gx_text_fit(float x, float y, float scale, u32 c, const char *s, float maxw)
{
    if (!s || !*s) return 0;
    float lim = maxw / scale + 0.5f, w = span_w(s, NULL);   /* first line */
    const char *nl = strchr(s, '\n');
    if (w <= lim && !nl) { draw(x, y, scale, c, s, 0); return w * scale; }
    char buf[512];
    if (w <= lim) {   /* the first line fits: only that one */
        size_t n = nl - s;
        if (n > sizeof buf - 1) n = sizeof buf - 1;
        memcpy(buf, s, n);
        buf[n] = 0;
        draw(x, y, scale, c, buf, 0);
        return w * scale;
    }
    float ew = span_w(g_ell, NULL), acc = 0;
    const char *p = s;
    while (*p && *p != '\n') {
        const char *q = p;
        float cw = cp_w(next_cp(&q));
        if (acc + cw + ew > lim) break;
        acc += cw;
        p = q;
    }
    size_t n = p - s;
    if (n > sizeof buf - 8) n = sizeof buf - 8;
    while (n > 0 && s[n - 1] == ' ') n--;
    memcpy(buf, s, n);
    strcpy(buf + n, g_ell);
    draw(x, y, scale, c, buf, 0);
    return (acc + ew) * scale;
}

/* ------------------------------------------------------------ word wrap */
typedef struct { size_t n, cap; char *o; } ob;
static int ob_put(ob *b, const char *s, size_t n)
{
    if (b->n + n + 1 >= b->cap) return 0;
    memcpy(b->o + b->n, s, n);
    b->n += n;
    b->o[b->n] = 0;
    return 1;
}

/* the current (last) line made to fit lim together with an ellipsis */
static void ellipsize(ob *b, size_t line_start, float lim)
{
    float ew = span_w(g_ell, NULL);
    for (;;) {
        float w = span_w(b->o + line_start, NULL);
        if (w + ew <= lim || b->n <= line_start) break;
        size_t k = b->n;   /* drop the last character */
        while (k > line_start && ((unsigned char)b->o[k - 1] & 0xC0) == 0x80) k--;
        if (k > line_start) k--;
        b->n = k;
        b->o[k] = 0;
    }
    while (b->n > line_start && b->o[b->n - 1] == ' ') b->o[--b->n] = 0;
    ob_put(b, g_ell, strlen(g_ell));
}

int gx_wrap(char *out, size_t cap, const char *s, float scale, float maxw, int maxlines)
{
    ob b = { 0, cap, out };
    if (!cap) return 0;
    out[0] = 0;
    if (!s || !*s || maxlines < 1) return 0;
    float lim = maxw / scale, sw = cp_w(' '), lw = 0;
    int lines = 1;
    size_t ls = 0;
    const char *p = s;
    while (*p) {
        if (*p == ' ') { p++; continue; }
        if (*p == '\n') {
            p++;
            while (*p == ' ') p++;
            if (!*p) break;
            if (lines == maxlines) { ellipsize(&b, ls, lim); break; }
            ob_put(&b, "\n", 1);
            ls = b.n; lw = 0; lines++;
            continue;
        }
        const char *q = p;
        while (*q && *q != ' ' && *q != '\n') q++;
        float ww = span_w(p, q), gap = lw > 0 ? sw : 0;
        if (lw + gap + ww <= lim) {
            if (gap) ob_put(&b, " ", 1);
            if (!ob_put(&b, p, q - p)) break;
            lw += gap + ww;
            p = q;
            continue;
        }
        if (lw > 0) {   /* word goes to the next line */
            if (lines == maxlines) { ellipsize(&b, ls, lim); break; }
            ob_put(&b, "\n", 1);
            ls = b.n; lw = 0; lines++;
            continue;
        }
        /* a word longer than the line: as many characters as fit, the rest on the next line */
        while (p < q) {
            const char *r = p;
            float cw = cp_w(next_cp(&r));
            if (lw + cw > lim && lw > 0) break;
            if (!ob_put(&b, p, r - p)) { p = q; break; }
            lw += cw;
            p = r;
        }
        if (p < q) {
            if (lines == maxlines) { ellipsize(&b, ls, lim); break; }
            ob_put(&b, "\n", 1);
            ls = b.n; lw = 0; lines++;
        }
    }
    return lines;
}

/* recent layouts, so the same paragraph is not measured again every frame */
typedef struct { u32 h; float sc, mw; int ml, lines; u32 used; char o[1100]; } lay_t;
static lay_t g_lay[10];
static u32 g_lay_clock;

static u32 fnv(const char *s)
{
    u32 h = 2166136261u;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

int gx_text_wrap(float x, float y, float scale, u32 c, const char *s, float maxw, int maxlines)
{
    if (!s || !*s) return 0;
    u32 h = fnv(s);
    lay_t *l = NULL, *old = &g_lay[0];
    for (int i = 0; i < 10; i++) {
        lay_t *e = &g_lay[i];
        if (e->used && e->h == h && e->sc == scale && e->mw == maxw && e->ml == maxlines) { l = e; break; }
        if (e->used < old->used) old = e;
    }
    if (!l) {
        l = old;
        l->h = h; l->sc = scale; l->mw = maxw; l->ml = maxlines;
        l->lines = gx_wrap(l->o, sizeof l->o, s, scale, maxw, maxlines);
    }
    l->used = ++g_lay_clock;
    draw(x, y, scale, c, l->o, 0);
    return l->lines;
}

/* ------------------------------------------------------------ images */
void gx_image(const C2D_Image *img, float x, float y, float w, float h, float alpha)
{
    if (!img || !img->tex || !img->subtex) return;
    float sx = w / img->subtex->width, sy = h / img->subtex->height;
    if (alpha < 0.999f) {
        C2D_ImageTint t;
        C2D_AlphaImageTint(&t, alpha);
        C2D_DrawImageAt(*img, x, y, 0, &t, sx, sy);
    } else C2D_DrawImageAt(*img, x, y, 0, NULL, sx, sy);
}

void gx_image_fill(const C2D_Image *img, float x, float y, float w, float h, float alpha, float dark)
{
    if (!img || !img->tex || !img->subtex || w <= 0 || h <= 0) return;
    const Tex3DS_SubTexture *s = img->subtex;
    Tex3DS_SubTexture st = *s;
    float iw = s->width, ih = s->height, ra = w / h, ia = iw / ih;
    if (ia > ra) {          /* wider than the box: cut the sides */
        float cw = ih * ra, du = (s->right - s->left) * (cw / iw);
        st.left = (s->left + s->right - du) / 2;
        st.right = st.left + du;
        st.width = (u16)(cw + 0.5f);
    } else {                /* taller: cut top and bottom */
        float ch = iw / ra, dv = (s->top - s->bottom) * (ch / ih);
        float off = ((s->top - s->bottom) - dv) / 2;
        st.top = s->top - off;
        st.bottom = st.top - dv;
        st.height = (u16)(ch + 0.5f);
    }
    if (!st.width || !st.height) return;
    C2D_Image im = { img->tex, &st };
    C2D_ImageTint t;
    C2D_PlainImageTint(&t, C2D_Color32(0, 0, 0, (u8)(alpha * 255)), dark);
    C2D_DrawImageAt(im, x, y, 0, &t, w / st.width, h / st.height);
}
