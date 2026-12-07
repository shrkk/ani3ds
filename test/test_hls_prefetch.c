#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../vp/hls_prefetch.h"

int main(void)
{
    /* 1. Lowercase host extraction */
    char host[128];
    hls_url_host("https://ST1.HabibiKun.XYZ:443/6ade33/001.jpg?x=1", host, sizeof host);
    assert(strcmp(host, "st1.habibikun.xyz:443") == 0);
    hls_url_host("http://Example.COM/a/b", host, sizeof host);
    assert(strcmp(host, "example.com") == 0);

    /* 2. URL resolution (absolute, protocol-relative, root-relative, relative) */
    char u[512];
    const char *pl_url = "https://hls.krussdomi.com/manifest/abc123/def456/playlist.m3u8";
    hls_resolve_seg_url(pl_url, "//st1.habibikun.xyz/abc123/001.jpg", u, sizeof u);
    assert(strcmp(u, "https://st1.habibikun.xyz/abc123/001.jpg") == 0);
    hls_resolve_seg_url(pl_url, "/cdn/002.ts", u, sizeof u);
    assert(strcmp(u, "https://hls.krussdomi.com/cdn/002.ts") == 0);
    hls_resolve_seg_url(pl_url, "seg-003.ts?m=1", u, sizeof u);
    assert(strcmp(u, "https://hls.krussdomi.com/manifest/abc123/def456/seg-003.ts?m=1") == 0);
    hls_resolve_seg_url(pl_url, "https://nekotube.cc/seg.png", u, sizeof u);
    assert(strcmp(u, "https://nekotube.cc/seg.png") == 0);

    /* 3. Media playlist parsing vs master playlist rejection */
    const char *master =
        "#EXTM3U\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360\n360.m3u8\n";
    assert(hls_is_media_playlist(master, strlen(master)) == 0);

    const char *media =
        "#EXTM3U\r\n"
        "#EXT-X-VERSION:6\r\n"
        "#EXTINF:13.013,\r\n"
        "//st1.advancedairesearchlab.xyz/id/000.jpg\r\n"
        "#EXTINF:3.169,\r\n"
        "//st1.habibikun.xyz/id/001.jpg\r\n"
        "#EXTINF:4.254,\r\n"
        "002.jpg\r\n";
    assert(hls_is_media_playlist(media, strlen(media)) == 1);

    hls_pair_table_t *t = calloc(1, sizeof *t);
    assert(t);
    assert(hls_pairs_parse(t, pl_url, media, strlen(media)) == 2);
    const char *n0 = hls_pairs_next(t, "https://st1.advancedairesearchlab.xyz/id/000.jpg");
    assert(n0 && strcmp(n0, "https://st1.habibikun.xyz/id/001.jpg") == 0);
    const char *n1 = hls_pairs_next(t, "https://st1.habibikun.xyz/id/001.jpg");
    assert(n1 && strcmp(n1, "https://hls.krussdomi.com/manifest/abc123/def456/002.jpg") == 0);
    assert(hls_pairs_next(t, "https://hls.krussdomi.com/manifest/abc123/def456/002.jpg") == NULL);

    /* 4. Circular table overwrite and reset without leaks */
    for (int i = 0; i < HLS_PAIR_MAX + 50; i++) {
        char c[64], nx[64];
        snprintf(c, sizeof c, "https://host/seg_%d.ts", i);
        snprintf(nx, sizeof nx, "https://host/seg_%d.ts", i + 1);
        hls_pairs_put(t, c, nx);
    }
    assert(hls_pairs_next(t, "https://host/seg_0.ts") == NULL);
    assert(hls_pairs_next(t, "https://host/seg_1050.ts") != NULL);
    hls_pairs_reset(t);
    assert(hls_pairs_next(t, "https://host/seg_1050.ts") == NULL);
    free(t);

    puts("hls_prefetch URL resolution, host extraction, and table wrap: PASS");
    return 0;
}
