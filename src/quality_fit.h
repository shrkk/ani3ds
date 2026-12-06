#ifndef QUALITY_FIT_H
#define QUALITY_FIT_H
/* Shared HLS variant resolution matching for scrape.c and vp.c.
 * Allows mod-16 padding slack (e.g. 640x368 for 360p, 480x272 for 240p/270p)
 * and cinema-wide aspect ratios up to 21:9. */

static inline int ani_max_width_for_height(int maxq)
{
    if (maxq <= 240) return 576;
    if (maxq <= 360) return 864;
    if (maxq <= 480) return 1152;
    return 1920;
}

static inline int ani_max_height_slack(int maxq)
{
    return maxq + 16;
}

static inline int ani_variant_fits(int w, int h, int maxq)
{
    if (h <= 0) return 1;
    return h <= ani_max_height_slack(maxq) && w <= ani_max_width_for_height(maxq);
}

static inline int ani_clamp_maxq(int q, int n3ds)
{
    if (n3ds) {
        if (q <= 360) return 360;
        if (q <= 480) return 480;
        return 720;
    }
    if (q <= 240) return 240;
    if (q <= 360) return 360;
    return 480;
}

static inline int ani_next_maxq(int q, int dir, int n3ds)
{
    static const int o3ds_tiers[3] = { 240, 360, 480 };
    static const int n3ds_tiers[3] = { 360, 480, 720 };
    const int *tiers = n3ds ? n3ds_tiers : o3ds_tiers;
    int cur = ani_clamp_maxq(q, n3ds);
    int idx = 0;
    for (int i = 0; i < 3; i++) {
        if (tiers[i] == cur) { idx = i; break; }
    }
    int next = (idx + (dir < 0 ? 2 : 1)) % 3;
    return tiers[next];
}
#endif
