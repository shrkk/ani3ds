#ifndef QUALITY_FIT_H
#define QUALITY_FIT_H
/* Shared HLS variant resolution matching and selection for scrape.c and vp.c.
 * Allows mod-16 padding slack (e.g. 640x368 for 360p, 480x272 for 240p/270p)
 * and cinema-wide aspect ratios up to 21:9. */

#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* Extract an HLS attribute value on a tag line without matching suffixes like
 * AVERAGE-BANDWIDTH= when looking for BANDWIDTH=. */
static inline int ani_hls_attr_str(const char *line, const char *key, char *out, size_t cap)
{
    if (!cap) return 0;
    out[0] = 0;
    if (!line || !key) return 0;
    size_t klen = strlen(key);
    const char *cur = line;
    while (*cur) {
        const char *p = strstr(cur, key);
        if (!p) return 0;
        if (p == line || p[-1] == ':' || p[-1] == ',' || p[-1] == ' ' || p[-1] == '\t') {
            p += klen;
            size_t n = 0;
            if (*p == '"') {
                p++;
                while (*p && *p != '"' && n + 1 < cap) out[n++] = *p++;
            } else {
                while (*p && *p != ',' && *p != '\r' && *p != '\n' && n + 1 < cap) out[n++] = *p++;
            }
            out[n] = 0;
            return 1;
        }
        cur = p + 1;
    }
    return 0;
}

static inline int ani_hls_attr_int(const char *line, const char *key)
{
    char buf[32];
    if (!ani_hls_attr_str(line, key, buf, sizeof buf) || !buf[0]) return 0;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf || v <= 0) return 0;
    return v > INT_MAX ? INT_MAX : (int)v;
}

static inline int ani_hls_is_h264(const char *codecs)
{
    if (!codecs || !codecs[0]) return 1;
    if (strstr(codecs, "hvc1") || strstr(codecs, "hev1") ||
        strstr(codecs, "av01") || strstr(codecs, "vp09") ||
        strstr(codecs, "dvh"))
        return 0;
    return strstr(codecs, "avc1") != NULL || strstr(codecs, "avc3") != NULL;
}

static inline int ani_hls_name_height(const char *inf)
{
    char name[64];
    if (!ani_hls_attr_str(inf, "NAME=", name, sizeof name) || !name[0]) return 0;
    for (const char *p = name; *p; p++) {
        if (*p < '0' || *p > '9') continue;
        if (p > name && ((p[-1] >= '0' && p[-1] <= '9') ||
                         (p[-1] >= 'a' && p[-1] <= 'z') ||
                         (p[-1] >= 'A' && p[-1] <= 'Z')))
            continue;
        char *end = NULL;
        long h = strtol(p, &end, 10);
        if (end && end > p && (*end == 'p' || *end == 'P')) {
            char after = end[1];
            if (!((after >= '0' && after <= '9') ||
                  (after >= 'a' && after <= 'z') ||
                  (after >= 'A' && after <= 'Z')) &&
                h >= 120 && h <= 2160)
                return (int)h;
        }
        p = end && end > p ? end - 1 : p;
    }
    return 0;
}

static inline int ani_hls_parse_inf(const char *inf, int *wout, int *hout, int *bwout,
                                    char *audio, size_t audio_cap)
{
    char codecs[256], res[32];
    ani_hls_attr_str(inf, "CODECS=", codecs, sizeof codecs);
    if (!ani_hls_is_h264(codecs)) return 0;
    int w = 0, h = 0;
    if (ani_hls_attr_str(inf, "RESOLUTION=", res, sizeof res) && res[0])
        sscanf(res, "%dx%d", &w, &h);
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    /* Some anime CDNs report a fake low RESOLUTION=640x360 alongside NAME="480p".
     * Respect whichever advertised height is larger so Old 3DS avoids stealth 480p. */
    int nh = ani_hls_name_height(inf);
    if (nh > h) {
        h = nh;
        if (nh >= 480 && w > 0 && w <= 640) w = 0;
    }
    if (wout) *wout = w;
    if (hout) *hout = h;
    if (bwout) *bwout = ani_hls_attr_int(inf, "BANDWIDTH=");
    if (audio && audio_cap) ani_hls_attr_str(inf, "AUDIO=", audio, audio_cap);
    return 1;
}

/* Old 3DS (and explicit <= 360p cap) prefers lower bitrate on resolution ties and
 * fallback variants to cut H.264 CABAC decode CPU load. New 3DS >= 480p stays highest-bitrate. */
static inline int ani_hls_prefer_low_bw(int max_h, int n3ds)
{
    return !n3ds || max_h <= 360;
}

static inline int ani_hls_variant_score(int w, int h, int max_h)
{
    if (h <= 0) return 1000;
    if (ani_variant_fits(w, h, max_h)) return 100000 + h;
    return h < 49000 ? 50000 - h : 1001;
}

static inline int ani_hls_variant_better(int score, int bw, int best_score, int best_bw,
                                         int max_h, int n3ds)
{
    if (score != best_score) return score > best_score;
    if (ani_hls_prefer_low_bw(max_h, n3ds))
        return bw > 0 && (best_bw <= 0 || bw < best_bw);
    return bw > best_bw;
}

typedef struct {
    char uri[2048];
    char audio[128];
    int width;
    int height;
    int bandwidth;
    int score;
} ani_hls_choice_t;

static inline int ani_hls_pick_variant(const char *m3u, int max_h, int n3ds, ani_hls_choice_t *out)
{
    if (!m3u || !out) return 0;
    memset(out, 0, sizeof *out);
    out->score = -1;
    char inf[1024] = "";
    int have_inf = 0;
    for (const char *l = m3u; *l;) {
        const char *e = l + strcspn(l, "\r\n");
        size_t L = (size_t)(e - l);
        if (L > 18 && !strncmp(l, "#EXT-X-STREAM-INF:", 18)) {
            snprintf(inf, sizeof inf, "%.*s", (int)(L < sizeof inf - 1 ? L : sizeof inf - 1), l);
            have_inf = 1;
        } else if (have_inf && L && l[0] != '#') {
            char audio[128] = "";
            int w = 0, h = 0, bw = 0;
            if (ani_hls_parse_inf(inf, &w, &h, &bw, audio, sizeof audio)) {
                int score = ani_hls_variant_score(w, h, max_h);
                if (ani_hls_variant_better(score, bw, out->score, out->bandwidth, max_h, n3ds)) {
                    out->score = score;
                    out->width = w;
                    out->height = h;
                    out->bandwidth = bw;
                    snprintf(out->uri, sizeof out->uri, "%.*s",
                             (int)(L < sizeof out->uri - 1 ? L : sizeof out->uri - 1), l);
                    snprintf(out->audio, sizeof out->audio, "%s", audio);
                }
            }
            have_inf = 0;
        }
        l = *e ? e + 1 : e;
        if (*l == '\n') l++;
    }
    return out->uri[0] != 0;
}
#endif
