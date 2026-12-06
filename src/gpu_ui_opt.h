#ifndef ANI3DS_GPU_UI_OPT_H
#define ANI3DS_GPU_UI_OPT_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>

/* Pack 8-bit RGB into little-endian PICA200 RGB565. */
static inline uint16_t gpu_pack_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((uint16_t)(r >> 3) << 11) |
                      ((uint16_t)(g >> 2) << 5) |
                      (uint16_t)(b >> 3));
}

/* Pack 8-bit RGB + 1-bit opacity into little-endian PICA200 RGB5A1. */
static inline uint16_t gpu_pack_rgb5a1(uint8_t r, uint8_t g, uint8_t b, int opaque)
{
    return (uint16_t)(((uint16_t)(r >> 3) << 11) |
                      ((uint16_t)(g >> 3) << 6) |
                      ((uint16_t)(b >> 3) << 1) |
                      (opaque ? 1u : 0u));
}

/* Base index of row y inside an 8x8 Morton-tiled texture of width tex_w (multiple of 8). */
static inline size_t gpu_morton_row_base(int y, int tex_w)
{
    return (size_t)(y >> 3) * (size_t)(tex_w >> 3) * 64u +
           (size_t)(((y & 1) << 1) | ((y & 2) << 2) | ((y & 4) << 3));
}

/* Offset of column x within a Morton-tiled row base. */
static inline size_t gpu_morton_col_off(int x)
{
    return (size_t)((x >> 3) * 64 + ((x & 1) | ((x & 2) << 1) | ((x & 4) << 2)));
}

static inline size_t gpu_morton_index(int x, int y, int tex_w)
{
    return gpu_morton_row_base(y, tex_w) + gpu_morton_col_off(x);
}

/* IMG_COVER (0) and IMG_STILL (2) need alpha (rounded corners / PNG transparency);
 * IMG_BACKDROP (1) and IMG_COVER_BG (3) are opaque RGB565. */
static inline int gpu_img_is_rgb5a1(int kind)
{
    return kind == 0 || kind == 2;
}

static inline size_t gpu_tex_bytes_16bpp(int tw, int th)
{
    if (tw <= 0 || th <= 0) return 0;
    return (size_t)tw * (size_t)th * 2u;
}

/* Tile linear RGB (comp=3) or RGBA (comp=4) image into 16-bit PICA200 Morton-tiled
 * RGB5A1 or RGB565, repeating one border row/column for linear clamp filtering. */
static inline void gpu_tile_rgba_to_16(const uint8_t *src, int comp, int w, int h,
                                       int tw, int th, float corner_r, int rgb5a1,
                                       uint16_t *dst)
{
    for (int y = 0; y < th && y <= h; y++) {
        int sy = y < h ? y : h - 1;
        size_t rb = gpu_morton_row_base(y, tw);
        for (int x = 0; x < tw && x <= w; x++) {
            int sx = x < w ? x : w - 1;
            const uint8_t *p = src + ((size_t)sy * (size_t)w + (size_t)sx) * (size_t)comp;
            size_t idx = rb + gpu_morton_col_off(x);
            if (!rgb5a1) {
                dst[idx] = gpu_pack_rgb565(p[0], p[1], p[2]);
                continue;
            }
            uint32_t a = comp == 4 ? p[3] : 255u;
            if (corner_r > 0.0f) {
                float fx = sx + 0.5f, fy = sy + 0.5f, dx = 0.0f, dy = 0.0f;
                if (fx < corner_r) dx = corner_r - fx;
                else if (fx > w - corner_r) dx = fx - (w - corner_r);
                if (fy < corner_r) dy = corner_r - fy;
                else if (fy > h - corner_r) dy = fy - (h - corner_r);
                if (dx > 0.0f && dy > 0.0f) {
                    float cov = corner_r - sqrtf(dx * dx + dy * dy) + 0.5f;
                    if (cov <= 0.0f) a = 0;
                    else if (cov < 1.0f) a = (uint32_t)(a * cov);
                }
            }
            dst[idx] = gpu_pack_rgb5a1(p[0], p[1], p[2], a >= 128u);
        }
    }
}

/* Pace texture uploads on Old 3DS so burst decodes do not stall UI scrolling. */
static inline int img_poll_upload_limit(int o3ds, int total_entries)
{
    return o3ds ? 2 : total_entries;
}

/* Bytes per pixel for libctru GSPGPU_FramebufferFormat values. */
static inline size_t gpu_gsp_fmt_bpp(int fmt)
{
    switch (fmt) {
    case 0: return 4; /* GSP_RGBA8_OES */
    case 1: return 3; /* GSP_BGR8_OES */
    case 2:           /* GSP_RGB565_OES */
    case 3:           /* GSP_RGB5A1_OES */
    case 4:           /* GSP_RGBA4_OES */
    default: return 2;
    }
}

static inline size_t gpu_fb_clear_bytes(int scr_w, int scr_h, size_t bpp)
{
    if (scr_w <= 0 || scr_h <= 0) return 0;
    return (size_t)scr_w * (size_t)scr_h * bpp;
}

/* Opaque fullscreen video overwrites all top-screen pixels; after clearing both
 * double buffers, redundant full-screen C2D_TargetClear calls can be skipped. */
static inline int vp_should_clear_target(int vis_w, int vis_h, int top_w, int top_h, int cleared)
{
    if (vis_w != top_w || vis_h != top_h) return 1;
    return cleared < 2;
}

/* Dirty byte span to zero in the 512x128 RGBA8 Morton-tiled subtitle texture.
 * Rounds up to an 8-row tile boundary so partial bottom tiles are fully cleared,
 * and returns 0 on a 0 -> 0 transition to skip redundant 256 KB clears. */
static inline size_t vp_sub_clear_bytes(int rows, int prev_rows)
{
    if (rows < 0) rows = 0;
    if (rows > 128) rows = 128;
    if (prev_rows < 0) prev_rows = 0;
    if (prev_rows > 128) prev_rows = 128;
    int max_rows = rows > prev_rows ? rows : prev_rows;
    if (max_rows == 0) return 0;
    int tile_rows = (max_rows + 7) & ~7;
    if (tile_rows > 128) tile_rows = 128;
    return (size_t)tile_rows * 512u * 4u;
}

#endif
