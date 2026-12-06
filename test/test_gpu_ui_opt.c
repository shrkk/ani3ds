#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu_ui_opt.h"

static void test_pixel_packing(void)
{
    /* RGB565: 5-6-5 R-G-B */
    assert(gpu_pack_rgb565(0, 0, 0) == 0x0000u);
    assert(gpu_pack_rgb565(255, 255, 255) == 0xFFFFu);
    assert(gpu_pack_rgb565(255, 0, 0) == 0xF800u);
    assert(gpu_pack_rgb565(0, 255, 0) == 0x07E0u);
    assert(gpu_pack_rgb565(0, 4, 0) == 0x0020u); /* 6-bit green LSB */
    assert(gpu_pack_rgb565(0, 0, 255) == 0x001Fu);

    /* RGB5A1: 5-5-5-1 R-G-B-A */
    assert(gpu_pack_rgb5a1(0, 0, 0, 0) == 0x0000u);
    assert(gpu_pack_rgb5a1(0, 0, 0, 1) == 0x0001u);
    assert(gpu_pack_rgb5a1(255, 255, 255, 0) == 0xFFFEu);
    assert(gpu_pack_rgb5a1(255, 255, 255, 1) == 0xFFFFu);
    assert(gpu_pack_rgb5a1(255, 0, 0, 1) == 0xF801u);
    assert(gpu_pack_rgb5a1(0, 255, 0, 0) == 0x07C0u);
    assert(gpu_pack_rgb5a1(0, 255, 0, 1) == 0x07C1u);
    assert(gpu_pack_rgb5a1(0, 0, 255, 0) == 0x003Eu);
    assert(gpu_pack_rgb5a1(0, 0, 255, 1) == 0x003Fu);
}

static void test_morton_indexing(void)
{
    /* Within an 8x8 tile (tex_w = 16 -> 2 tiles per row). */
    assert(gpu_morton_index(0, 0, 16) == 0u);
    assert(gpu_morton_index(1, 0, 16) == 1u);
    assert(gpu_morton_index(0, 1, 16) == 2u);
    assert(gpu_morton_index(1, 1, 16) == 3u);
    assert(gpu_morton_index(2, 0, 16) == 4u);
    assert(gpu_morton_index(0, 2, 16) == 8u);
    assert(gpu_morton_index(4, 0, 16) == 16u);
    assert(gpu_morton_index(0, 4, 16) == 32u);
    assert(gpu_morton_index(7, 7, 16) == 63u);

    /* Next tile across and next tile down. */
    assert(gpu_morton_index(8, 0, 16) == 64u);
    assert(gpu_morton_index(0, 8, 16) == 128u);
    assert(gpu_morton_index(15, 15, 16) == 255u);

    /* Bijection across a 32x16 texture. */
    uint8_t seen[32 * 16];
    memset(seen, 0, sizeof seen);
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 32; x++) {
            size_t idx = gpu_morton_index(x, y, 32);
            assert(idx < sizeof seen);
            assert(seen[idx] == 0);
            seen[idx] = 1;
        }
    }
}

static void test_tile_16bpp_formats_and_corners(void)
{
    /* IMG_COVER (0) and IMG_STILL (2) -> RGB5A1; IMG_BACKDROP (1) and IMG_COVER_BG (3) -> RGB565. */
    assert(gpu_img_is_rgb5a1(0) == 1);
    assert(gpu_img_is_rgb5a1(1) == 0);
    assert(gpu_img_is_rgb5a1(2) == 1);
    assert(gpu_img_is_rgb5a1(3) == 0);
    assert(gpu_tex_bytes_16bpp(128, 256) == 128u * 256u * 2u);
    assert(gpu_tex_bytes_16bpp(0, 128) == 0u);

    /* Cover 30x40 in 32x64 RGB5A1 with rounded corners (r = 30 * 0.07 = 2.1). */
    const int w = 30, h = 40, tw = 32, th = 64;
    uint8_t *src = malloc((size_t)w * h * 3);
    assert(src != NULL);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint8_t *p = src + ((size_t)y * w + x) * 3;
            p[0] = (uint8_t)((x * 8) & 255);
            p[1] = (uint8_t)((y * 6) & 255);
            p[2] = 200;
        }
    }
    uint16_t *dst = calloc((size_t)tw * th, sizeof(uint16_t));
    assert(dst != NULL);
    gpu_tile_rgba_to_16(src, 3, w, h, tw, th, w * 0.07f, gpu_img_is_rgb5a1(0), dst);

    /* Extreme corners are transparent (alpha bit 0 == 0). */
    assert((dst[gpu_morton_index(0, 0, tw)] & 1u) == 0u);
    assert((dst[gpu_morton_index(w - 1, 0, tw)] & 1u) == 0u);
    assert((dst[gpu_morton_index(0, h - 1, tw)] & 1u) == 0u);
    assert((dst[gpu_morton_index(w - 1, h - 1, tw)] & 1u) == 0u);

    /* Interior pixel is opaque and matches packed RGB5A1. */
    const uint8_t *mid = src + ((size_t)20 * w + 15) * 3;
    assert(dst[gpu_morton_index(15, 20, tw)] == gpu_pack_rgb5a1(mid[0], mid[1], mid[2], 1));

    /* One-pixel edge clamp repeats (w-1, 20) at (w, 20) and leaves x=w+1 zero. */
    const uint8_t *edge = src + ((size_t)20 * w + (w - 1)) * 3;
    assert(dst[gpu_morton_index(w, 20, tw)] == gpu_pack_rgb5a1(edge[0], edge[1], edge[2], 1));
    assert(dst[gpu_morton_index(w + 1, 20, tw)] == 0u);

    /* IMG_STILL RGBA PNG preserves 1-bit alpha threshold without rounded corners. */
    uint8_t still_rgba[4 * 4 * 4];
    for (int i = 0; i < 16; i++) {
        still_rgba[i * 4 + 0] = 248;
        still_rgba[i * 4 + 1] = 128;
        still_rgba[i * 4 + 2] = 64;
        still_rgba[i * 4 + 3] = (i == 0) ? 0 : (i == 1) ? 127 : (i == 2) ? 128 : 255;
    }
    uint16_t still_dst[8 * 8];
    memset(still_dst, 0, sizeof still_dst);
    gpu_tile_rgba_to_16(still_rgba, 4, 4, 4, 8, 8, 0.0f, gpu_img_is_rgb5a1(2), still_dst);
    assert((still_dst[gpu_morton_index(0, 0, 8)] & 1u) == 0u);
    assert((still_dst[gpu_morton_index(1, 0, 8)] & 1u) == 0u);
    assert((still_dst[gpu_morton_index(2, 0, 8)] & 1u) == 1u);
    assert((still_dst[gpu_morton_index(3, 0, 8)] & 1u) == 1u);

    /* IMG_BACKDROP uses full 6-bit green RGB565. */
    uint8_t bg_rgb[8 * 8 * 3];
    for (int i = 0; i < 64; i++) {
        bg_rgb[i * 3 + 0] = 0;
        bg_rgb[i * 3 + 1] = 4;
        bg_rgb[i * 3 + 2] = 0;
    }
    uint16_t bg_dst[8 * 8];
    memset(bg_dst, 0, sizeof bg_dst);
    gpu_tile_rgba_to_16(bg_rgb, 3, 8, 8, 8, 8, 0.0f, gpu_img_is_rgb5a1(1), bg_dst);
    assert(bg_dst[gpu_morton_index(3, 5, 8)] == 0x0020u);

    free(dst);
    free(src);
}

static void test_o3ds_upload_pacing(void)
{
    assert(img_poll_upload_limit(1, 200) == 2);
    assert(img_poll_upload_limit(0, 200) == 200);

    /* Simulate 5 E_DECODED entries on Old 3DS across frames: 2 + 2 + 1, keeping g_new=1 until drained. */
    int states[6] = { 1, 1, 0, 1, 1, 1 }; /* 1 = E_DECODED, 2 = E_READY */
    int g_new = 1;
    int uploaded_per_frame[4] = { 0 };
    int frame = 0;
    while (g_new && frame < 4) {
        int n = 0;
        int limit = img_poll_upload_limit(1, 6);
        int more = 0;
        for (int i = 0; i < 6; i++) {
            if (states[i] != 1) continue;
            if (n >= limit) { more = 1; break; }
            states[i] = 2;
            n++;
        }
        g_new = more;
        uploaded_per_frame[frame++] = n;
    }
    assert(frame == 3);
    assert(uploaded_per_frame[0] == 2);
    assert(uploaded_per_frame[1] == 2);
    assert(uploaded_per_frame[2] == 1);
    assert(g_new == 0);
}

static void test_vp_rgb565_clear_and_sub_dirty(void)
{
    /* Screen format BPP and clear byte counts (RGB565 2-bpp vs BGR8 3-bpp vs RGBA8 4-bpp). */
    assert(gpu_gsp_fmt_bpp(0) == 4u);
    assert(gpu_gsp_fmt_bpp(1) == 3u);
    assert(gpu_gsp_fmt_bpp(2) == 2u);
    assert(gpu_gsp_fmt_bpp(3) == 2u);
    assert(gpu_gsp_fmt_bpp(4) == 2u);
    assert(gpu_fb_clear_bytes(400, 240, gpu_gsp_fmt_bpp(2)) == 400u * 240u * 2u);
    assert(gpu_fb_clear_bytes(800, 240, gpu_gsp_fmt_bpp(2)) == 800u * 240u * 2u);
    assert(gpu_fb_clear_bytes(400, 240, gpu_gsp_fmt_bpp(1)) == 400u * 240u * 3u);

    /* Fullscreen opaque playback clears first 2 frames only; letterbox/pillarbox always clears. */
    assert(vp_should_clear_target(400, 240, 400, 240, 0) == 1);
    assert(vp_should_clear_target(400, 240, 400, 240, 1) == 1);
    assert(vp_should_clear_target(400, 240, 400, 240, 2) == 0);
    assert(vp_should_clear_target(400, 240, 400, 240, 99) == 0);
    assert(vp_should_clear_target(400, 224, 400, 240, 2) == 1);
    assert(vp_should_clear_target(320, 240, 400, 240, 5) == 1);

    /* Subtitle dirty clear span: 0 -> 0 skips memset; non-zero rounds up to 8-row tile boundary. */
    assert(vp_sub_clear_bytes(0, 0) == 0u);
    assert(vp_sub_clear_bytes(-3, 0) == 0u);
    assert(vp_sub_clear_bytes(1, 0) == 8u * 512u * 4u);
    assert(vp_sub_clear_bytes(10, 10) == 16u * 512u * 4u);
    assert(vp_sub_clear_bytes(0, 24) == 24u * 512u * 4u);
    assert(vp_sub_clear_bytes(10, 24) == 24u * 512u * 4u);
    assert(vp_sub_clear_bytes(200, 0) == 128u * 512u * 4u);

    /* Verify that every Morton-tiled pixel written in rows [0, rows) falls inside clear_bytes. */
    for (int rows = 1; rows <= 128; rows++) {
        size_t clear_px = vp_sub_clear_bytes(rows, 0) / 4u;
        size_t max_idx = gpu_morton_index(399, rows - 1, 512);
        assert(max_idx < clear_px);
    }
}

int main(void)
{
    test_pixel_packing();
    test_morton_indexing();
    test_tile_16bpp_formats_and_corners();
    test_o3ds_upload_pacing();
    test_vp_rgb565_clear_and_sub_dirty();
    puts("gpu/ui optimization helpers: PASS");
    return 0;
}
