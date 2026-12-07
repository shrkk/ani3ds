#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/heap_config.h"
#include "../vp/sw_video.h"

static void test_heap_split(void)
{
    uint32_t app = 0, lin = 0;

    /* Old 3DS (64 MiB maxCommit, ~55 MiB remaining): app heap gets ~41 MiB, linear gets 14 MiB */
    compute_3ds_heaps(64u << 20, 55u << 20, &app, &lin);
    assert(lin == (14u << 20));
    assert(app == (41u << 20));

    /* Old 3DS tighter .3dsx environment (~36 MiB remaining): linear capped to 1/3 (~12 MiB) */
    compute_3ds_heaps(64u << 20, 36u << 20, &app, &lin);
    assert(lin == (12u << 20));
    assert(app == (24u << 20));

    /* New 3DS (124 MiB maxCommit, ~115 MiB remaining): standard 32 MiB linear, ~83 MiB app */
    compute_3ds_heaps(124u << 20, 115u << 20, &app, &lin);
    assert(lin == (32u << 20));
    assert(app == (83u << 20));

    /* New 3DS 178 MiB mode: app heap clamped to 96 MiB OS_HEAP_AREA limit */
    compute_3ds_heaps(178u << 20, 168u << 20, &app, &lin);
    assert(app == (96u << 20));
    assert(lin == (72u << 20));
}

static void test_sw_geom_and_y2r(void)
{
    sw_video_geom g;

    /* 360p (640x360) */
    assert(sw_video_compute_geom(640, 360, 0, &g) == 0);
    assert(g.ds2 == 0 && g.pic_w == 640 && g.pic_h == 360 && g.src_w == 640 && g.src_h == 360);
    assert(sw_y2r_transfer_lines(g.src_w, g.src_h) == 8);

    /* 480p (854x480): src_w rounded up to multiple of 8 */
    assert(sw_video_compute_geom(854, 480, 0, &g) == 0);
    assert(g.ds2 == 0 && g.pic_w == 854 && g.pic_h == 480 && g.src_w == 856 && g.src_h == 480);
    assert(sw_y2r_transfer_lines(g.src_w, g.src_h) == 8);

    /* Non-divisible-by-4 height (480x270 -> src_h 272): transfer lines >= 4 */
    assert(sw_video_compute_geom(480, 270, 0, &g) == 0);
    assert(g.pic_w == 480 && g.pic_h == 270 && g.src_w == 480 && g.src_h == 272);
    assert(sw_y2r_transfer_lines(g.src_w, g.src_h) == 8);

    /* 426x242 (2 * odd height -> src_h 244, divisible by 4, not 8) */
    assert(sw_video_compute_geom(426, 242, 0, &g) == 0);
    assert(g.pic_w == 426 && g.pic_h == 242 && g.src_w == 432 && g.src_h == 244);
    assert(sw_y2r_transfer_lines(g.src_w, g.src_h) == 4);

    /* Cinema-wide 1152x480 on Old 3DS: downsampled 2x to fit <= 1024 Y2R limit */
    assert(sw_video_compute_geom(1152, 480, 0, &g) == 0);
    assert(g.ds2 == 1 && g.pic_w == 576 && g.pic_h == 240 && g.src_w == 576 && g.src_h == 240);

    /* 720p rejected on Old 3DS, allowed with 2x downsample on New 3DS */
    assert(sw_video_compute_geom(1280, 720, 0, &g) < 0);
    assert(sw_video_compute_geom(1280, 720, 1, &g) == 0);
    assert(g.ds2 == 1 && g.pic_w == 640 && g.pic_h == 360 && g.src_w == 640 && g.src_h == 360);
    assert(sw_video_compute_geom(1920, 1080, 1, &g) < 0);

    /* Direct strided Y2R parameters: skip CPU YUV packing when linesize >= src_w */
    int yg = -1, ug = -1, vg = -1;
    assert(sw_video_compute_geom(854, 480, 0, &g) == 0);
    assert(sw_y2r_direct_params(&g, 896, 448, 448, &yg, &ug, &vg) == 1);
    assert(yg == 40 && ug == 20 && vg == 20);
    assert(sw_y2r_direct_params(&g, 856, 428, 428, &yg, &ug, &vg) == 1);
    assert(yg == 0 && ug == 0 && vg == 0);
    assert(sw_y2r_direct_params(&g, 854, 428, 428, &yg, &ug, &vg) == 0);
    assert(sw_y2r_direct_params(&g, 32768, 448, 448, &yg, &ug, &vg) == 0);
    assert(sw_video_compute_geom(480, 270, 0, &g) == 0);
    assert(sw_y2r_direct_params(&g, 512, 256, 256, &yg, &ug, &vg) == 0);
    assert(sw_video_compute_geom(1152, 480, 0, &g) == 0);
    assert(sw_y2r_direct_params(&g, 1152, 576, 576, &yg, &ug, &vg) == 0);
}

static void test_pack_and_c_fallback(void)
{
    /* Test strided YUV420P packing (10x6 with FFmpeg padding linesize=32/16 -> src_w=16, src_h=8) */
    sw_video_geom g;
    assert(sw_video_compute_geom(10, 6, 0, &g) == 0);
    assert(g.pic_w == 10 && g.pic_h == 6 && g.src_w == 16 && g.src_h == 8);

    uint8_t y_in[32 * 6], u_in[16 * 3], v_in[16 * 3];
    memset(y_in, 0xAA, sizeof y_in);
    memset(u_in, 128, sizeof u_in);
    memset(v_in, 128, sizeof v_in);
    for (int r = 0; r < 6; r++) {
        for (int c = 0; c < 10; c++) y_in[r * 32 + c] = (uint8_t)(r * 10 + c);
    }
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 5; c++) {
            u_in[r * 16 + c] = (uint8_t)(40 + r * 5 + c);
            v_in[r * 16 + c] = (uint8_t)(200 - r * 5 - c);
        }
    }

    uint8_t *packed = malloc((size_t)g.src_w * g.src_h * 3 / 2);
    assert(packed);
    sw_pack_yuv420p(y_in, 32, u_in, 16, v_in, 16, &g, packed);

    /* Verify active pixels and edge replication in right + bottom padding */
    assert(packed[0] == 0);
    assert(packed[9] == 9);
    assert(packed[10] == 9 && packed[15] == 9); /* right padding matches col 9 */
    assert(packed[5 * 16 + 3] == 53);
    assert(packed[6 * 16 + 3] == 53 && packed[7 * 16 + 3] == 53); /* bottom padding matches row 5 */
    assert(packed[7 * 16 + 15] == 59);

    uint8_t *pu = packed + 16 * 8;
    uint8_t *pv = pu + 8 * 4;
    assert(pu[0] == 40 && pu[4] == 44 && pu[7] == 44);
    assert(pu[3 * 8 + 4] == 54 && pu[3 * 8 + 7] == 54);
    assert(pv[0] == 200 && pv[4] == 196 && pv[7] == 196);
    free(packed);

    /* Fast path when pic == src and linesize == dst_w (tightly contiguous) */
    sw_video_geom gc;
    assert(sw_video_compute_geom(16, 8, 0, &gc) == 0);
    uint8_t cy[16 * 8], cu[8 * 4], cv[8 * 4], cp[16 * 8 * 3 / 2];
    for (int i = 0; i < 16 * 8; i++) cy[i] = (uint8_t)i;
    memset(cu, 77, sizeof cu);
    memset(cv, 199, sizeof cv);
    sw_pack_yuv420p(cy, 16, cu, 8, cv, 8, &gc, cp);
    assert(memcmp(cp, cy, sizeof cy) == 0);
    assert(memcmp(cp + sizeof cy, cu, sizeof cu) == 0);
    assert(memcmp(cp + sizeof cy + sizeof cu, cv, sizeof cv) == 0);

    /* Test 2x downsample packing (1152x480 -> 576x240) */
    sw_video_geom gd;
    assert(sw_video_compute_geom(1152, 480, 0, &gd) == 0);
    uint8_t *dy = malloc(1152 * 480), *du = malloc(576 * 240), *dv = malloc(576 * 240);
    uint8_t *dst = malloc((size_t)gd.src_w * gd.src_h * 3 / 2);
    assert(dy && du && dv && dst);
    memset(dy, 100, 1152 * 480);
    dy[0] = 80; dy[1] = 100; dy[1152] = 100; dy[1153] = 120; /* avg = 100 */
    memset(du, 128, 576 * 240);
    memset(dv, 128, 576 * 240);
    sw_pack_yuv420p(dy, 1152, du, 576, dv, 576, &gd, dst);
    assert(dst[0] == 100);
    free(dy); free(du); free(dv); free(dst);

    /* Test C RGB565 fallback white & black */
    uint16_t rgb[16 * 8];
    memset(y_in, 235, sizeof y_in);
    memset(u_in, 128, sizeof u_in);
    memset(v_in, 128, sizeof v_in);
    sw_yuv420p_to_rgb565_c(y_in, 32, u_in, 16, v_in, 16, &g, 0, rgb);
    assert(rgb[0] == 0xFFFF && rgb[7 * 16 + 15] == 0xFFFF);
    memset(y_in, 16, sizeof y_in);
    sw_yuv420p_to_rgb565_c(y_in, 32, u_in, 16, v_in, 16, &g, 0, rgb);
    assert(rgb[0] == 0x0000 && rgb[7 * 16 + 15] == 0x0000);

    /* Test YUV422P C fallback */
    uint8_t u422[16 * 6], v422[16 * 6];
    memset(y_in, 255, sizeof y_in);
    memset(u422, 128, sizeof u422);
    memset(v422, 128, sizeof v422);
    sw_yuv422p_to_rgb565_c(y_in, 32, u422, 16, v422, 16, &g, 1, rgb);
    assert(rgb[0] == 0xFFFF);
}

int main(void)
{
    test_heap_split();
    test_sw_geom_and_y2r();
    test_pack_and_c_fallback();
    puts("sw_video heap, geometry, Y2R, and C fallback: PASS");
    return 0;
}
