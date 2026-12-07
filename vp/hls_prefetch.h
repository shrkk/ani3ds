#ifndef ANI3DS_HLS_PREFETCH_H
#define ANI3DS_HLS_PREFETCH_H
/* Lightweight HLS media playlist parser and next-segment lookup for vp_net.c,
 * plus lowercase host extraction for per-host CURL handle connection reuse. */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HLS_PAIR_MAX 1024

typedef struct {
    char *cur;
    char *next;
} hls_pair_entry_t;

typedef struct {
    hls_pair_entry_t entries[HLS_PAIR_MAX];
    size_t write_idx;
} hls_pair_table_t;

static inline void hls_url_host(const char *url, char *out, size_t cap)
{
    if (!cap) return;
    out[0] = 0;
    if (!url) return;
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    size_t n = 0;
    while (*p && *p != '/' && *p != '?' && *p != '#') {
        char c = *p++;
        if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
        if (n + 1 < cap) out[n++] = c;
    }
    out[n] = 0;
}

static inline int hls_is_media_playlist(const char *txt, size_t len)
{
    if (!txt || len < 7 || memcmp(txt, "#EXTM3U", 7) != 0) return 0;
    const char *extinf = strstr(txt, "#EXTINF:");
    if (!extinf) return 0;
    return strstr(txt, "#EXT-X-STREAM-INF:") == NULL;
}

static inline void hls_resolve_seg_url(const char *base_url, const char *ref, char *out, size_t cap)
{
    if (!cap) return;
    out[0] = 0;
    if (!ref || !ref[0]) return;
    if (!strncmp(ref, "http://", 7) || !strncmp(ref, "https://", 8)) {
        snprintf(out, cap, "%s", ref);
        return;
    }
    if (!base_url || !base_url[0]) {
        snprintf(out, cap, "%s", ref);
        return;
    }
    const char *sc = strstr(base_url, "://");
    if (!sc) {
        snprintf(out, cap, "%s", ref);
        return;
    }
    size_t scheme_len = (size_t)(sc - base_url);
    if (ref[0] == '/' && ref[1] == '/') {
        snprintf(out, cap, "%.*s:%s", (int)scheme_len, base_url, ref);
        return;
    }
    const char *auth = sc + 3;
    const char *path = strpbrk(auth, "/?#");
    size_t origin_len = path ? (size_t)(path - base_url) : strlen(base_url);
    if (ref[0] == '/') {
        snprintf(out, cap, "%.*s%s", (int)origin_len, base_url, ref);
        return;
    }
    const char *q = strpbrk(base_url, "?#");
    size_t pre_len = q ? (size_t)(q - base_url) : strlen(base_url);
    const char *slash = NULL;
    for (size_t i = origin_len; i < pre_len; i++) {
        if (base_url[i] == '/') slash = base_url + i;
    }
    if (slash) {
        snprintf(out, cap, "%.*s%s", (int)(slash - base_url + 1), base_url, ref);
    } else {
        snprintf(out, cap, "%.*s/%s", (int)origin_len, base_url, ref);
    }
}

static inline void hls_pairs_reset(hls_pair_table_t *t)
{
    if (!t) return;
    for (size_t i = 0; i < HLS_PAIR_MAX; i++) {
        free(t->entries[i].cur);
        free(t->entries[i].next);
        t->entries[i].cur = NULL;
        t->entries[i].next = NULL;
    }
    t->write_idx = 0;
}

static inline char *hls_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static inline void hls_pairs_put(hls_pair_table_t *t, const char *cur, const char *next)
{
    if (!t || !cur || !cur[0] || !next || !next[0] || !strcmp(cur, next)) return;
    for (size_t i = 0; i < HLS_PAIR_MAX; i++) {
        if (t->entries[i].cur && !strcmp(t->entries[i].cur, cur)) {
            char *nn = hls_strdup(next);
            if (!nn) return;
            free(t->entries[i].next);
            t->entries[i].next = nn;
            return;
        }
    }
    char *nc = hls_strdup(cur);
    char *nn = hls_strdup(next);
    if (!nc || !nn) {
        free(nc);
        free(nn);
        return;
    }
    size_t idx = t->write_idx % HLS_PAIR_MAX;
    free(t->entries[idx].cur);
    free(t->entries[idx].next);
    t->entries[idx].cur = nc;
    t->entries[idx].next = nn;
    t->write_idx = (idx + 1) % HLS_PAIR_MAX;
}

static inline const char *hls_pairs_next(const hls_pair_table_t *t, const char *cur)
{
    if (!t || !cur || !cur[0]) return NULL;
    for (size_t i = 0; i < HLS_PAIR_MAX; i++) {
        if (t->entries[i].cur && !strcmp(t->entries[i].cur, cur))
            return t->entries[i].next;
    }
    return NULL;
}

/* Parse a NUL-terminated #EXTM3U media playlist and index consecutive seg[i] -> seg[i+1]. */
static inline int hls_pairs_parse(hls_pair_table_t *t, const char *playlist_url,
                                  const char *txt, size_t len)
{
    if (!t || !playlist_url || !hls_is_media_playlist(txt, len)) return 0;
    char prev[2048] = "";
    char resolved[2048];
    int expect_seg = 0, added = 0;
    for (const char *l = txt; *l;) {
        const char *e = l + strcspn(l, "\r\n");
        size_t L = (size_t)(e - l);
        while (L && (l[L - 1] == ' ' || l[L - 1] == '\t')) L--;
        if (L > 0) {
            if (!strncmp(l, "#EXTINF:", 8)) {
                expect_seg = 1;
            } else if (l[0] != '#' && expect_seg) {
                char raw[2048];
                if (L < sizeof raw) {
                    memcpy(raw, l, L);
                    raw[L] = 0;
                    hls_resolve_seg_url(playlist_url, raw, resolved, sizeof resolved);
                    if (prev[0] && resolved[0]) {
                        hls_pairs_put(t, prev, resolved);
                        added++;
                    }
                    snprintf(prev, sizeof prev, "%s", resolved);
                }
                expect_seg = 0;
            }
        }
        l = *e ? e + 1 : e;
        if (*l == '\n') l++;
    }
    return added;
}
#endif
