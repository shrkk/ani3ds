#ifndef ANI3DS_SW_VIDEO_H
#define ANI3DS_SW_VIDEO_H
/* Software video decoding helpers: geometry calculation, Y2R hardware parameter
 * selection, packed planar YUV staging, and C YUV->RGB565 fallback. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    int pic_w, pic_h;   /* visible picture size after optional 2x downsample */
    int src_w, src_h;   /* padded buffer size: src_w % 8 == 0, src_h % 4 == 0 */
    int ds2;            /* 1 if source width > 1024 (2x downsample for Y2R/GPU) */
} sw_video_geom;

static inline int sw_video_compute_geom(int w, int h, int n3ds, sw_video_geom *out)
{
    if (!out || w <= 0 || h <= 0) return -1;
    if (n3ds) {
        if (w > 1920 || h > 720) return -1;
    } else {
        if (w > 1152 || h > 496) return -1;
    }
    int ds2 = w > 1024;
    int pw = (ds2 ? w / 2 : w) & ~1;
    int ph = (ds2 ? h / 2 : h) & ~1;
    if (pw < 2 || ph < 2) return -1;
    int sw = (pw + 7) & ~7;
    int sh = (ph + 3) & ~3;
    if (sw > 1024 || sh > 1024) return -1;
    out->pic_w = pw;
    out->pic_h = ph;
    out->src_w = sw;
    out->src_h = sh;
    out->ds2 = ds2;
    return 0;
}

/* Pick a Y2R DMA receive transfer line count >= 2 dividing src_h (which is % 4 == 0)
 * so neither luma nor chroma (lines / 2) hits the 1-line Y2R interrupt quirk. */
static inline int sw_y2r_transfer_lines(int src_w, int src_h)
{
    if (src_w <= 0 || src_h <= 0 || (src_h & 3)) return 0;
    if ((src_h % 8) == 0 && (size_t)src_w * 2 * 8 < 32768) return 8;
    if ((src_h % 4) == 0 && (size_t)src_w * 2 * 4 < 32768) return 4;
    return 0;
}

/* Return 1 when FFmpeg's YUV420P planes can be fed directly to Y2R hardware via
 * transfer_gap without a CPU pack copy. */
static inline int sw_y2r_direct_params(const sw_video_geom *g, int y_ls, int u_ls, int v_ls,
                                       int *y_gap, int *u_gap, int *v_gap)
{
    if (!g || g->ds2 || g->pic_h != g->src_h) return 0;
    int sw = g->src_w, cw = sw / 2;
    if (y_ls < sw || u_ls < cw || v_ls < cw) return 0;
    if (y_ls >= 32768 || u_ls >= 32768 || v_ls >= 32768) return 0;
    if (y_gap) *y_gap = y_ls - sw;
    if (u_gap) *u_gap = u_ls - cw;
    if (v_gap) *v_gap = v_ls - cw;
    return 1;
}

static inline void sw_pad_plane_row(uint8_t *dst, int pic_cols, int dst_cols)
{
    if (dst_cols > pic_cols && pic_cols > 0)
        memset(dst + pic_cols, dst[pic_cols - 1], (size_t)(dst_cols - pic_cols));
}

static inline void sw_pad_plane_rows(uint8_t *plane, int pic_rows, int dst_rows, int dst_cols)
{
    if (pic_rows <= 0) return;
    const uint8_t *last = plane + (size_t)(pic_rows - 1) * dst_cols;
    for (int r = pic_rows; r < dst_rows; r++)
        memcpy(plane + (size_t)r * dst_cols, last, (size_t)dst_cols);
}

static inline void sw_copy_plane_packed(const uint8_t *src, int src_ls,
                                        uint8_t *dst, int pic_w, int pic_h,
                                        int dst_w, int dst_h)
{
    if (pic_w == dst_w && src_ls == dst_w) {
        memcpy(dst, src, (size_t)dst_w * pic_h);
    } else if (pic_w == dst_w) {
        for (int r = 0; r < pic_h; r++)
            memcpy(dst + (size_t)r * dst_w, src + (size_t)r * src_ls, (size_t)dst_w);
    } else {
        for (int r = 0; r < pic_h; r++) {
            uint8_t *row = dst + (size_t)r * dst_w;
            memcpy(row, src + (size_t)r * src_ls, (size_t)pic_w);
            sw_pad_plane_row(row, pic_w, dst_w);
        }
    }
    sw_pad_plane_rows(dst, pic_h, dst_h, dst_w);
}

/* Pack planar YUV420P (arbitrary FFmpeg linesize) into tightly packed src_w x src_h YUV420P.
 * Edge pixels are replicated into padding so GPU bilinear filtering never bleeds black. */
static inline void sw_pack_yuv420p(const uint8_t *y, int y_ls,
                                   const uint8_t *u, int u_ls,
                                   const uint8_t *v, int v_ls,
                                   const sw_video_geom *g, uint8_t *dst)
{
    int sw = g->src_w, sh = g->src_h;
    int pw = g->pic_w, ph = g->pic_h;
    uint8_t *dy = dst;
    uint8_t *du = dy + (size_t)sw * sh;
    uint8_t *dv = du + (size_t)(sw / 2) * (sh / 2);

    if (!g->ds2) {
        int cw = pw / 2, ch = ph / 2, scw = sw / 2, sch = sh / 2;
        sw_copy_plane_packed(y, y_ls, dy, pw, ph, sw, sh);
        sw_copy_plane_packed(u, u_ls, du, cw, ch, scw, sch);
        sw_copy_plane_packed(v, v_ls, dv, cw, ch, scw, sch);
    } else {
        for (int r = 0; r < ph; r++) {
            const uint8_t *r0 = y + (size_t)(r * 2) * y_ls;
            const uint8_t *r1 = y + (size_t)(r * 2 + 1) * y_ls;
            uint8_t *row = dy + (size_t)r * sw;
            for (int c = 0; c < pw; c++) {
                int x = c * 2;
                row[c] = (uint8_t)((r0[x] + r0[x + 1] + r1[x] + r1[x + 1] + 2) >> 2);
            }
            sw_pad_plane_row(row, pw, sw);
        }
        sw_pad_plane_rows(dy, ph, sh, sw);

        int cw = pw / 2, ch = ph / 2, scw = sw / 2, sch = sh / 2;
        for (int r = 0; r < ch; r++) {
            const uint8_t *su = u + (size_t)(r * 2) * u_ls;
            const uint8_t *sv = v + (size_t)(r * 2) * v_ls;
            uint8_t *ru = du + (size_t)r * scw;
            uint8_t *rv = dv + (size_t)r * scw;
            for (int c = 0; c < cw; c++) {
                ru[c] = su[c * 2];
                rv[c] = sv[c * 2];
            }
            sw_pad_plane_row(ru, cw, scw);
            sw_pad_plane_row(rv, cw, scw);
        }
        sw_pad_plane_rows(du, ch, sch, scw);
        sw_pad_plane_rows(dv, ch, sch, scw);
    }
}

static inline uint16_t sw_yuv_to_rgb565_px(int y, int u, int v, int full_range)
{
    int c = full_range ? y : (y - 16);
    if (c < 0) c = 0;
    int d = u - 128;
    int e = v - 128;
    int r, g, b;
    if (full_range) {
        r = (256 * c + 359 * e + 128) >> 8;
        g = (256 * c - 88 * d - 183 * e + 128) >> 8;
        b = (256 * c + 454 * d + 128) >> 8;
    } else {
        r = (298 * c + 409 * e + 128) >> 8;
        g = (298 * c - 100 * d - 208 * e + 128) >> 8;
        b = (298 * c + 516 * d + 128) >> 8;
    }
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

/* C fallback for YUV420P / YUVJ420P (or tight YUV420P) -> RGB565LE */
static inline void sw_yuv420p_to_rgb565_c(const uint8_t *y, int y_ls,
                                          const uint8_t *u, int u_ls,
                                          const uint8_t *v, int v_ls,
                                          const sw_video_geom *g, int full_range,
                                          uint16_t *dst)
{
    int sw = g->src_w, sh = g->src_h;
    int pw = g->pic_w, ph = g->pic_h;
    int step = g->ds2 ? 2 : 1;
    for (int r = 0; r < ph; r++) {
        const uint8_t *yr = y + (size_t)(r * step) * y_ls;
        const uint8_t *ur = u + (size_t)((r / 2) * step) * u_ls;
        const uint8_t *vr = v + (size_t)((r / 2) * step) * v_ls;
        uint16_t *out = dst + (size_t)r * sw;
        for (int c = 0; c < pw; c++) {
            int cx = (c / 2) * step;
            out[c] = sw_yuv_to_rgb565_px(yr[c * step], ur[cx], vr[cx], full_range);
        }
        for (int c = pw; c < sw; c++) out[c] = out[pw - 1];
    }
    const uint16_t *last = dst + (size_t)(ph - 1) * sw;
    for (int r = ph; r < sh; r++)
        memcpy(dst + (size_t)r * sw, last, (size_t)sw * 2);
}

/* C fallback for 8-bit YUV422P -> RGB565LE */
static inline void sw_yuv422p_to_rgb565_c(const uint8_t *y, int y_ls,
                                          const uint8_t *u, int u_ls,
                                          const uint8_t *v, int v_ls,
                                          const sw_video_geom *g, int full_range,
                                          uint16_t *dst)
{
    int sw = g->src_w, sh = g->src_h;
    int pw = g->pic_w, ph = g->pic_h;
    int step = g->ds2 ? 2 : 1;
    for (int r = 0; r < ph; r++) {
        const uint8_t *yr = y + (size_t)(r * step) * y_ls;
        const uint8_t *ur = u + (size_t)(r * step) * u_ls;
        const uint8_t *vr = v + (size_t)(r * step) * v_ls;
        uint16_t *out = dst + (size_t)r * sw;
        for (int c = 0; c < pw; c++) {
            int cx = (c / 2) * step;
            out[c] = sw_yuv_to_rgb565_px(yr[c * step], ur[cx], vr[cx], full_range);
        }
        for (int c = pw; c < sw; c++) out[c] = out[pw - 1];
    }
    const uint16_t *last = dst + (size_t)(ph - 1) * sw;
    for (int r = ph; r < sh; r++)
        memcpy(dst + (size_t)r * sw, last, (size_t)sw * 2);
}
#endif
