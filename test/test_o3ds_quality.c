#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/net.h"
#include "../src/quality_fit.h"
#include "../src/scrape.h"

static void no_log(const char *fmt, ...) { (void)fmt; }
void (*net_log)(const char *fmt, ...) = no_log;
static int requests;

char *net_get2_final_on(CURL *worker, const char *url, const char *referer, const char *origin,
                        long *status, size_t *len, char *err, size_t errlen,
                        long timeout_ms, char *final_url, size_t final_cap)
{
    (void)referer; (void)origin; (void)timeout_ms; (void)err; (void)errlen;
    assert(worker);
    requests++;
    const char *master = NULL;
    if (strstr(url, "480only")) {
        master = "#EXTM3U\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=1200000,CODECS=\"avc1.42E01E\",RESOLUTION=854x480\n480.m3u8\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=2400000,CODECS=\"avc1.64001F\",RESOLUTION=1280x720\n720.m3u8\n";
    } else if (strstr(url, "240only")) {
        master = "#EXTM3U\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=350000,CODECS=\"avc1.42E01E\",RESOLUTION=426x240\n240.m3u8\n";
    } else if (strstr(url, "hevc360_480avc")) {
        master = "#EXTM3U\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=500000,CODECS=\"hvc1.1.6.L93.B0\",RESOLUTION=640x360\n360_hevc.m3u8\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=1200000,CODECS=\"avc1.42E01E\",RESOLUTION=854x480\n480.m3u8\n";
    } else if (strstr(url, "fake360_real480")) {
        master = "#EXTM3U\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=5500000,RESOLUTION=1920x1080,CODECS=\"avc1.4d401f,mp4a.40.2\",NAME=\"1080p\"\n1080.m3u8\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,CODECS=\"avc1.4d401f,mp4a.40.2\",NAME=\"480p\"\n480_fake.m3u8\n";
    } else if (strstr(url, "mod16")) {
        master = "#EXTM3U\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=700000,CODECS=\"avc1.42E01E\",RESOLUTION=640x368\n368.m3u8\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=2400000,CODECS=\"avc1.64001F\",RESOLUTION=1280x720\n720.m3u8\n";
    } else {
        master = "#EXTM3U\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=350000,CODECS=\"avc1.42E01E\",RESOLUTION=426x240\n240.m3u8\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=700000,CODECS=\"avc1.42E01E\",RESOLUTION=640x360\n360.m3u8\n"
                 "#EXT-X-STREAM-INF:BANDWIDTH=1200000,CODECS=\"avc1.42E01E\",RESOLUTION=854x480\n480.m3u8\n";
    }
    *status = 200;
    *len = strlen(master);
    snprintf(final_url, final_cap, "%s", url);
    return strdup(master);
}

int main(void)
{
    /* Tier clamping and cycling */
    assert(ani_clamp_maxq(240, 0) == 240);
    assert(ani_clamp_maxq(360, 0) == 360);
    assert(ani_clamp_maxq(480, 0) == 480);
    assert(ani_clamp_maxq(720, 0) == 480);
    assert(ani_clamp_maxq(240, 1) == 360);
    assert(ani_clamp_maxq(720, 1) == 720);

    assert(ani_next_maxq(240, 1, 0) == 360);
    assert(ani_next_maxq(360, 1, 0) == 480);
    assert(ani_next_maxq(480, 1, 0) == 240);
    assert(ani_next_maxq(360, -1, 0) == 240);
    assert(ani_next_maxq(360, 1, 1) == 480);
    assert(ani_next_maxq(480, 1, 1) == 720);
    assert(ani_next_maxq(720, 1, 1) == 360);

    /* Mod-16 height slack */
    assert(ani_variant_fits(640, 368, 360) == 1);
    assert(ani_variant_fits(854, 480, 360) == 0);
    assert(ani_variant_fits(426, 240, 240) == 1);

    /* HLS attribute parsing and codec filtering */
    const char *inf = "#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=500000,BANDWIDTH=900000,"
                      "CODECS=\"avc1.42E01E,mp4a.40.2\",RESOLUTION=640x360,AUDIO=\"a\"";
    char audio[32] = "";
    int w = 0, h = 0, bw = 0;
    assert(ani_hls_parse_inf(inf, &w, &h, &bw, audio, sizeof audio) == 1);
    assert(w == 640 && h == 360 && bw == 900000 && !strcmp(audio, "a"));
    assert(ani_hls_is_h264("dvh1.05.06") == 0);

    /* HLS bitrate tie-breaking on fitting variants (Old 3DS vs New 3DS) */
    const char *m3u_fit_ties =
        "#EXTM3U\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=300000,CODECS=\"avc1.42E01E\",RESOLUTION=426x240\n240.m3u8\n"
        "#EXT-X-STREAM-INF:CODECS=\"avc1.42E01E\",RESOLUTION=640x360\n360_nobw.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=900000,CODECS=\"avc1.42E01E\",RESOLUTION=640x360\n360_hi.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=450000,CODECS=\"avc1.42E01E\",RESOLUTION=640x360\n360_lo.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=350000,CODECS=\"avc1.42E01E\",RESOLUTION=854x480\n480_lo.m3u8\n";
    ani_hls_choice_t choice;
    assert(ani_hls_pick_variant(m3u_fit_ties, 360, 0, &choice) == 1);
    assert(!strcmp(choice.uri, "360_lo.m3u8") && choice.bandwidth == 450000);
    assert(ani_hls_pick_variant(m3u_fit_ties, 360, 1, &choice) == 1);
    assert(!strcmp(choice.uri, "360_lo.m3u8") && choice.bandwidth == 450000);

    /* HLS fallback above max_h: Old 3DS picks lowest non-zero bitrate at smallest fallback height;
     * New 3DS >= 480p preserves highest bitrate selection. */
    const char *m3u_fallback =
        "#EXTM3U\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=600000,CODECS=\"avc1.64001F\",RESOLUTION=1280x720\n720_lo.m3u8\n"
        "#EXT-X-STREAM-INF:CODECS=\"avc1.42E01E\",RESOLUTION=854x480\n480_nobw.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=1600000,CODECS=\"avc1.42E01E\",RESOLUTION=854x480\n480_hi.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=750000,CODECS=\"avc1.42E01E\",RESOLUTION=854x480\n480_lo.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=2400000,CODECS=\"avc1.64001F\",RESOLUTION=1280x720\n720_hi.m3u8\n";
    assert(ani_hls_pick_variant(m3u_fallback, 360, 0, &choice) == 1);
    assert(!strcmp(choice.uri, "480_lo.m3u8") && choice.bandwidth == 750000);
    assert(ani_hls_pick_variant(m3u_fallback, 480, 0, &choice) == 1);
    assert(!strcmp(choice.uri, "480_lo.m3u8") && choice.bandwidth == 750000);
    assert(ani_hls_pick_variant(m3u_fallback, 480, 1, &choice) == 1);
    assert(!strcmp(choice.uri, "480_hi.m3u8") && choice.bandwidth == 1600000);

    const char *m3u_720_fallback =
        "#EXTM3U\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=1200000,CODECS=\"avc1.64001F\",RESOLUTION=1280x720\n720_lo.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=2400000,CODECS=\"avc1.64001F\",RESOLUTION=1280x720\n720_hi.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=4000000,CODECS=\"avc1.640028\",RESOLUTION=1920x1080\n1080.m3u8\n";
    assert(ani_hls_pick_variant(m3u_720_fallback, 480, 1, &choice) == 1);
    assert(!strcmp(choice.uri, "720_hi.m3u8") && choice.bandwidth == 2400000);
    assert(ani_hls_pick_variant(m3u_720_fallback, 480, 0, &choice) == 1);
    assert(!strcmp(choice.uri, "720_lo.m3u8") && choice.bandwidth == 1200000);

    /* Unknown resolution variants follow the same Old 3DS low-bw vs New 3DS high-bw rule */
    const char *m3u_unknown_res =
        "#EXTM3U\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=1200000,CODECS=\"avc1.42E01E\"\nhi.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=500000,CODECS=\"avc1.42E01E\"\nlo.m3u8\n";
    assert(ani_hls_pick_variant(m3u_unknown_res, 360, 0, &choice) == 1);
    assert(!strcmp(choice.uri, "lo.m3u8") && choice.bandwidth == 500000);
    assert(ani_hls_pick_variant(m3u_unknown_res, 480, 1, &choice) == 1);
    assert(!strcmp(choice.uri, "hi.m3u8") && choice.bandwidth == 1200000);

    assert(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    char err[180];

    /* 1. Old 3DS 360p picks mod-16 640x368 */
    source_t *mod16 = calloc(1, sizeof *mod16);
    assert(mod16);
    strcpy(mod16[0].track, "sub");
    mod16[0].hls = 1;
    strcpy(mod16[0].url, "https://example.invalid/mod16.m3u8");
    assert(ani_pick(mod16, 1, 360, err, sizeof err) == 0);
    assert(mod16[0].height == 368);
    ani_sources_free(mod16, 1);

    /* 2. Old 3DS 360p falls back to 480p with ZERO extra HTTP fetches using cached master */
    source_t *s = calloc(2, sizeof *s);
    assert(s);
    strcpy(s[0].track, "sub"); s[0].hls = 1; strcpy(s[0].url, "https://example.invalid/bad_failed.m3u8"); s[0].height = -3;
    strcpy(s[1].track, "sub"); s[1].hls = 1; strcpy(s[1].url, "https://example.invalid/480only.m3u8");
    int before = requests;
    assert(ani_pick(s, 2, 360, err, sizeof err) == -1);
    assert(requests == before + 1);
    assert(s[1].height == -1 && s[1].master != NULL);

    ani_pick_reset_rejected(s, 2);
    assert(s[0].height == -3); /* failed playback stays skipped */
    assert(s[1].height == 0);
    assert(ani_pick(s, 2, 480, err, sizeof err) == 1);
    assert(requests == before + 1); /* reused cached master, no extra HTTP fetch */
    assert(s[1].height == 480);
    ani_sources_free(s, 2);

    /* 3. Same-provider 480p-only mirror must NOT suppress sibling mirror with 360p */
    source_t *sib = calloc(2, sizeof *sib);
    assert(sib);
    for (int i = 0; i < 2; i++) {
        strcpy(sib[i].track, "ssub");
        strcpy(sib[i].provider, "sun");
        strcpy(sib[i].referer, "https://sun.example/");
        strcpy(sib[i].origin, "https://sun.example");
        sib[i].subs_match = sib[i].hls = 1;
    }
    strcpy(sib[0].server, "hd-1");
    strcpy(sib[0].url, "https://example.invalid/480only.m3u8");
    strcpy(sib[1].server, "hd-2");
    strcpy(sib[1].url, "https://example.invalid/multi360.m3u8");
    before = requests;
    assert(ani_pick(sib, 2, 360, err, sizeof err) == 1);
    assert(requests == before + 2);
    assert(sib[0].height == -1 && sib[1].height == 360);
    ani_sources_free(sib, 2);

    /* 4. HEVC 360p + AVC 480p in ssub is rejected at 360p in favor of 240p sub mirror */
    source_t *grp = calloc(2, sizeof *grp);
    assert(grp);
    strcpy(grp[0].track, "ssub"); grp[0].subs_match = grp[0].hls = 1;
    strcpy(grp[0].url, "https://example.invalid/hevc360_480avc.m3u8");
    strcpy(grp[1].track, "sub"); grp[1].hls = 1;
    strcpy(grp[1].url, "https://example.invalid/240only.m3u8");
    assert(ani_pick(grp, 2, 360, err, sizeof err) == 1);
    assert(grp[0].height == -1 && grp[1].height == 240);
    ani_sources_free(grp, 2);

    /* 5. Duplicate 480p-only URL in same group fetches once and still retries cleanly at 480p */
    source_t *dup = calloc(2, sizeof *dup);
    assert(dup);
    for (int i = 0; i < 2; i++) {
        strcpy(dup[i].track, "sub");
        strcpy(dup[i].provider, i == 0 ? "sun" : "moon");
        dup[i].hls = 1;
        strcpy(dup[i].url, "https://example.invalid/480only.m3u8");
    }
    before = requests;
    assert(ani_pick(dup, 2, 360, err, sizeof err) == -1);
    assert(requests == before + 1);
    assert(dup[0].height == -1 && dup[1].height == -1);
    ani_pick_reset_rejected(dup, 2);
    assert(ani_pick(dup, 2, 480, err, sizeof err) == 0);
    assert(requests == before + 1);
    assert(dup[0].height == 480);
    ani_sources_free(dup, 2);

    /* 6. Lying NAME="480p" with RESOLUTION=640x360 is skipped on 360p so real 360p wins */
    const char *inf_lie = "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360,"
                          "CODECS=\"avc1.4d401f,mp4a.40.2\",AUDIO=\"aac\",NAME=\"480p\"";
    assert(ani_hls_parse_inf(inf_lie, &w, &h, &bw, audio, sizeof audio) == 1);
    assert(h == 480 && w == 0 && bw == 800000);
    source_t *lie = calloc(2, sizeof *lie);
    assert(lie);
    strcpy(lie[0].track, "ssub"); lie[0].subs_match = lie[0].hls = 1;
    strcpy(lie[0].provider, "bee");
    strcpy(lie[0].url, "https://example.invalid/fake360_real480.m3u8");
    strcpy(lie[1].track, "ssub"); lie[1].subs_match = lie[1].hls = 1;
    strcpy(lie[1].provider, "vid");
    strcpy(lie[1].url, "https://example.invalid/multi360.m3u8");
    assert(ani_pick(lie, 2, 360, err, sizeof err) == 1);
    assert(lie[0].height == -1 && lie[1].height == 360);
    ani_sources_free(lie, 2);

    curl_global_cleanup();
    puts("old 3ds quality tiers, mod-16 slack, and fallback retry: PASS");
    return 0;
}
