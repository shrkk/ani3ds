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

    curl_global_cleanup();
    puts("old 3ds quality tiers, mod-16 slack, and fallback retry: PASS");
    return 0;
}
