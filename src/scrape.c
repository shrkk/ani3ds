/*
 * miruro scraping, mirroring ani-cli 5.2.0 (miruro_search / miruro_episodes / miruro_media):
 *   search   GET /search?q=Q           -> page data items:[{id, external_ids:{anilist,mal}, title:{english,romaji}, ..}]
 *   episodes GET /watch/<id>/x?ep=1    -> episodes:[{number, title, image, description, ..}, ..], media:{details}
 *   media    GET /watch/<id>/x?ep=N    -> tracks:[{track:"ssub"|"sub"|"dub", providers:[{provider, subtitles:[..],
 *                                          servers:[{server, headers:{Origin,Referer}, streams:[{url, format}]}]}]}]
 *   home     GET /                     -> hero:[..], sub:[..], dub:[..] (latest episodes), airing:[..], upcoming:[..]
 * The data is SvelteKit's JavaScript (devalue) output, read with js.c. Text stays UTF-8.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include "scrape.h"
#include "net.h"
#include "js.h"
#include "quality_fit.h"

/* ------------------------------------------------------------ small helpers */

static void set_err(char *err, size_t n, const char *fmt, const char *a)
{
    if (err && n) snprintf(err, n, fmt, a ? a : "");
}

static void cpy(char *dst, size_t cap, const char *src) { snprintf(dst, cap, "%s", src ? src : ""); }

/* like cpy, but never cuts a UTF-8 sequence in half */
static void cpy8(char *dst, size_t cap, const char *src)
{
    if (!cap) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* synopsis to plain text: tags dropped (<br> counts as a line break), entities decoded,
 * runs of line breaks become one; cut at a character boundary with "..." when it does not fit */
static void clean_desc(char *dst, size_t cap, const char *src)
{
    static const struct { const char *e, *r; } ent[] = {
        { "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&quot;", "\"" }, { "&#039;", "'" }, { "&#39;", "'" },
        { "&apos;", "'" }, { "&nbsp;", " " }, { "&mdash;", "\xe2\x80\x94" }, { "&ndash;", "\xe2\x80\x93" },
        { "&hellip;", "\xe2\x80\xa6" },
    };
    size_t n = 0;
    int nl = 0;
    const char *p = src ? src : "";
    if (cap < 16) { if (cap) dst[0] = 0; return; }
    while (*p == ' ' || *p == '\n' || *p == '\r') p++;
    for (; *p && n + 12 < cap;) {
        if (*p == '<') {
            const char *e = strchr(p, '>');
            if (!e) break;
            if (!strncasecmp(p, "<br", 3)) nl++;
            p = e + 1;
            continue;
        }
        if (*p == '\r') { p++; continue; }
        if (*p == '\n') { nl++; p++; continue; }
        if (nl && n) dst[n++] = '\n';
        nl = 0;
        if (*p == '&') {
            size_t k;
            for (k = 0; k < sizeof ent / sizeof *ent; k++) {
                size_t L = strlen(ent[k].e);
                if (!strncmp(p, ent[k].e, L)) { size_t R = strlen(ent[k].r); memcpy(dst + n, ent[k].r, R); n += R; p += L; break; }
            }
            if (k < sizeof ent / sizeof *ent) continue;
        }
        dst[n++] = *p++;
    }
    if (*p) {   /* did not fit */
        size_t k = n;   /* drop a character cut in half */
        while (k > 0 && ((unsigned char)dst[k - 1] & 0xC0) == 0x80) k--;
        if (k > 0) {
            unsigned char c = dst[k - 1];
            size_t len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
            if (k - 1 + len > n) n = k - 1;
        } else n = 0;
        size_t sp = n;  /* end after a whole word if one ends in the last 30 bytes */
        while (sp > 0 && n - sp < 30 && dst[sp - 1] != ' ' && dst[sp - 1] != '\n') sp--;
        if (sp > 0 && n - sp < 30) n = sp;
        while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\n')) n--;
        memcpy(dst + n, "\xe2\x80\xa6", 3);
        n += 3;
    }
    while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\n')) n--;
    dst[n] = 0;
}

static void url_encode_query(const char *q, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (; *q && n + 4 < cap; q++) {
        unsigned char c = *q;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[n++] = c;
        else if (c == ' ') out[n++] = '+';
        else { out[n++] = '%'; out[n++] = hex[c >> 4]; out[n++] = hex[c & 15]; }
    }
    out[n] = 0;
}

static char *get_page_on(const char *url, const char *ref, const char *origin,
                         char *err, size_t errlen, CURL *worker, long timeout_ms)
{
    long st;
    char e[200];
    char *body = worker ? net_get2_final_on(worker, url, ref, origin, &st, NULL, e, sizeof e,
                                            timeout_ms, NULL, 0) :
                          net_get2(url, ref, origin, &st, NULL, e, sizeof e);
    if (!body) { set_err(err, errlen, "connection error: %s", e); return NULL; }
    if (strstr(body, "<title>Just a moment")) {
        free(body);
        set_err(err, errlen, "blocked by Cloudflare%s", "");
        return NULL;
    }
    if (st < 200 || st >= 300) {
        char s[16];
        snprintf(s, sizeof s, "%ld", st);
        free(body);
        set_err(err, errlen, "HTTP %s from site", s);
        return NULL;
    }
    return body;
}

static jdoc *get_data_on(const char *url, char *err, size_t errlen, CURL *worker, long timeout_ms)
{
    char *page = get_page_on(url, NULL, NULL, err, errlen, worker, timeout_ms);
    if (!page) return NULL;
    jdoc *d = js_page(page);
    free(page);
    if (!d || !js_roots(d)) { js_free(d); set_err(err, errlen, "site changed (no page data)%s", ""); return NULL; }
    return d;
}

static jdoc *get_data(const char *url, char *err, size_t errlen)
{
    return get_data_on(url, err, errlen, NULL, 30000L);
}

/* ------------------------------------------------------------ show entries */

static const char *nice_format(const char *f)
{
    static const struct { const char *in, *out; } m[] = {
        { "TV_SHORT", "Short" }, { "MOVIE", "Movie" }, { "SPECIAL", "Special" }, { "MUSIC", "Music" },
    };
    if (!f) return "";
    for (size_t i = 0; i < sizeof m / sizeof *m; i++) if (!strcmp(f, m[i].in)) return m[i].out;
    return f;
}

static const char *nice_status(const char *s)
{
    static const struct { const char *in, *out; } m[] = {
        { "RELEASING", "Airing" }, { "FINISHED", "Finished" }, { "NOT_YET_RELEASED", "Upcoming" },
        { "CANCELLED", "Cancelled" }, { "HIATUS", "Hiatus" },
    };
    if (!s) return "";
    for (size_t i = 0; i < sizeof m / sizeof *m; i++) if (!strcmp(s, m[i].in)) return m[i].out;
    return s;
}

/* the first of two member names that is there and not null (the site mixes snake_case and camelCase) */
static const jval *get2(const jval *o, const char *a, const char *b)
{
    const jval *v = js_get(o, a);
    if (v && js_type(v) != J_NULL) return v;
    return b ? js_get(o, b) : NULL;
}
static const char *str2(const jval *o, const char *a, const char *b) { return js_str(get2(o, a, b)); }
static int num2(const jval *o, const char *a, const char *b) { return (int)js_num(get2(o, a, b), 0); }

/* "2026-12-05T14:00:00.000Z" or a unix time -> "2026-12-05" */
static void day_of(const jval *v, char *out, size_t cap)
{
    out[0] = 0;
    const char *s = js_str(v);
    if (s) { snprintf(out, cap, "%.10s", s); return; }
    double t = js_num(v, 0);
    if (t > 0) {
        time_t tt = (time_t)t;
        struct tm *tm = gmtime(&tt);
        if (tm) strftime(out, cap, "%Y-%m-%d", tm);
    }
}

/* one show from any of the site's lists (search, home sections, a watch page's media) */
static int fill_anime(const jval *it, anime_t *a)
{
    const char *id = js_str(js_get(it, "animeId"));   /* latest-episode lists */
    if (!id) id = js_str(js_get(it, "id"));
    if (!id || !id[0]) return 0;
    memset(a, 0, sizeof *a);
    cpy(a->id, sizeof a->id, id);
    const jval *ext = get2(it, "external_ids", "externalIds");
    cpy(a->al, sizeof a->al, js_raw(js_at(js_get(ext, "anilist"), 0)));
    const jval *t = js_get(it, "title");
    const char *title = js_str(js_get(t, "english"));
    if (!title || !title[0]) title = js_str(js_get(t, "romaji"));
    if (!title || !title[0]) title = js_str(t);
    if (!title || !title[0]) title = id;
    cpy8(a->title, sizeof a->title, title);
    cpy(a->type, sizeof a->type, nice_format(js_str(js_get(it, "format"))));
    const jval *ec = get2(it, "episode_counts", "episodeCounts");
    a->sub = (int)js_num(js_get(ec, "sub"), 0);
    a->dub = (int)js_num(js_get(ec, "dub"), 0);

    const jval *ci = js_get(it, "coverImage");
    const char *cv = str2(it, "cover_url", "coverUrl");
    if (!cv) cv = js_str(js_get(ci, "large"));
    if (!cv) cv = js_str(js_get(ci, "extraLarge"));
    cpy(a->cover, sizeof a->cover, cv);
    const char *col = str2(it, "cover_color", "coverColor");
    if (!col) col = js_str(js_get(ci, "color"));
    if (col && col[0] == '#' && strlen(col) == 7) a->color = 0xFF000000u | (unsigned)strtoul(col + 1, NULL, 16);
    const char *bd = str2(it, "background_url", "backdropUrl");
    if (!bd) bd = js_str(js_get(it, "backgroundImage"));
    cpy(a->backdrop, sizeof a->backdrop, bd);
    cpy(a->banner, sizeof a->banner, str2(it, "banner_url", "bannerImage"));

    for (const jslot *s = js_first(js_get(it, "genres")); s; s = js_next(s)) {
        const char *g = js_str(js_val(s));
        size_t L = strlen(a->genres);
        if (!g || L + strlen(g) + 3 >= sizeof a->genres) continue;
        if (L) strcat(a->genres, ", ");
        strcat(a->genres, g);
    }
    cpy(a->status, sizeof a->status, nice_status(js_str(js_get(it, "status"))));
    int year = num2(it, "season_year", "seasonYear");
    const char *se = js_str(js_get(it, "season"));
    if (se && se[0] && year) {
        char s2[12];
        snprintf(s2, sizeof s2, "%s", se);
        for (int i = 1; s2[i]; i++) s2[i] = tolower((unsigned char)s2[i]);
        snprintf(a->season, sizeof a->season, "%s %d", s2, year);
    } else if (year) snprintf(a->season, sizeof a->season, "%d", year);
    a->score = num2(it, "average_score", "averageScore");
    a->eps = num2(it, "episode_count", "episodeCount");
    if (!a->eps && js_type(js_get(it, "episodes")) == J_NUM) a->eps = (int)js_num(js_get(it, "episodes"), 0);
    a->dur = num2(it, "episode_duration_minutes", "durationMinutes");
    if (!a->dur && js_type(js_get(it, "duration")) == J_NUM) a->dur = (int)js_num(js_get(it, "duration"), 0);
    a->latest = (int)js_num(js_get(it, "episode"), 0);
    const jval *na = get2(it, "next_airing", "nextAiring");
    if (!na) na = js_get(it, "nextAiringEpisode");
    if (na && js_type(na) == J_OBJ) {
        a->next_ep = num2(na, "episode_number", "episode");
        day_of(get2(na, "air_at", "airingAt"), a->next_at, sizeof a->next_at);
    }
    const jval *st = js_get(it, "studios");
    if (js_type(st) == J_ARR) cpy8(a->studio, sizeof a->studio, js_str(js_at(st, 0)));
    else {   /* {edges:[{isMain, node:{name}}]}: the main studio, else the first */
        const jval *edges = js_get(st, "edges");
        for (const jslot *s = js_first(edges); s; s = js_next(s)) {
            const jval *e = js_val(s);
            if (!a->studio[0] || js_true(js_get(e, "isMain"))) cpy8(a->studio, sizeof a->studio, js_str(js_get(js_get(e, "node"), "name")));
            if (js_true(js_get(e, "isMain"))) break;
        }
    }
    clean_desc(a->desc, sizeof a->desc, js_str(js_get(it, "description")));
    return 1;
}

static int read_list(const jval *arr, anime_t **out, int max)
{
    int cap = js_len(arr);
    if (cap > max) cap = max;
    *out = NULL;
    if (cap <= 0) return 0;
    anime_t *v = calloc(cap, sizeof *v);
    if (!v) return 0;
    int n = 0;
    for (const jslot *s = js_first(arr); s && n < cap; s = js_next(s))
        if (fill_anime(js_val(s), &v[n])) n++;
    if (!n) { free(v); return 0; }
    *out = v;
    return n;
}

/* ------------------------------------------------------------ search */

static int is_items(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "external_ids"); }

static int is_strv(const jval *v) { return js_type(v) == J_STR; }

int ani_search_page(const char *query, const char *cursor, anime_t **out, char *next, size_t ncap, char *err, size_t errlen)
{
    char q[512], c[768], url[1400];
    url_encode_query(query, q, sizeof q);
    if (cursor && *cursor) {
        url_encode_query(cursor, c, sizeof c);
        snprintf(url, sizeof url, ANI_BASE "/search?q=%s&cursor=%s", q, c);
    } else snprintf(url, sizeof url, ANI_BASE "/search?q=%s", q);
    *out = NULL;
    if (next && ncap) next[0] = 0;
    jdoc *d = get_data(url, err, errlen);
    if (!d) return -1;
    int n = read_list(js_find(d, "items", is_items), out, 200);
    if (next && ncap && n > 0 && js_true(js_find(d, "hasMore", NULL))) {
        const char *nc = js_str(js_find(d, "nextCursor", is_strv));
        if (nc && strlen(nc) < ncap) snprintf(next, ncap, "%s", nc);
    }
    js_free(d);
    if (!n) { set_err(err, errlen, "no results%s", ""); return 0; }
    return n;
}

int ani_search(const char *query, anime_t **out, char *err, size_t errlen)
{
    return ani_search_page(query, NULL, out, NULL, 0, err, errlen);
}

/* ------------------------------------------------------------ home page */

static int is_spot(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "coverUrl") && js_get(js_at(v, 0), "id"); }
static int is_latest(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "animeId"); }
static int is_list(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "cover_url"); }

int ani_home(home_t *h, char *err, size_t errlen)
{
    static const struct { const char *key; int (*ok)(const jval *); } sec[HOME_N] = {
        { "hero", is_spot }, { "sub", is_latest }, { "dub", is_latest }, { "airing", is_list }, { "upcoming", is_list },
    };
    memset(h, 0, sizeof *h);
    jdoc *d = get_data(ANI_BASE "/", err, errlen);
    if (!d) return -1;
    int any = 0;
    for (int i = 0; i < HOME_N; i++) {
        h->n[i] = read_list(js_find(d, sec[i].key, sec[i].ok), &h->v[i], 120);   /* everything the page has (~50 new episodes each) */
        any += h->n[i];
    }
    js_free(d);
    if (!any) { set_err(err, errlen, "site changed (no home sections)%s", ""); return -1; }
    return 0;
}

void ani_home_free(home_t *h)
{
    for (int i = 0; i < HOME_N; i++) free(h->v[i]);
    memset(h, 0, sizeof *h);
}

/* ------------------------------------------------------------ episodes + details */

static int is_episodes(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "number"); }
static int is_media(const jval *v) { return js_type(v) == J_OBJ && js_get(v, "title") && (js_get(v, "coverImage") || js_get(v, "episodeCounts")); }

static int cmp_ep(const void *a, const void *b)
{
    double d = atof(((const episode_t *)a)->num) - atof(((const episode_t *)b)->num);
    return d < 0 ? -1 : d > 0;
}

#define EP_DESC_MAX 400

int ani_show_on(CURL *worker, const char *id, anime_t *info, episode_t **out, char *err, size_t errlen)
{
    *out = NULL;
    char url[300];
    snprintf(url, sizeof url, ANI_BASE "/watch/%s/x?ep=1", id);
    jdoc *d = get_data_on(url, err, errlen, worker, 30000L);
    if (!d) return -1;
    const jval *m = info ? js_find(d, "media", is_media) : NULL;
    anime_t t;
    if (m && fill_anime(m, &t)) {   /* what the page has overrides, the rest (AniList id, list fields) stays */
#define MS(f) if (t.f[0]) memcpy(info->f, t.f, sizeof t.f)
#define MI(f) if (t.f) info->f = t.f
        MS(title); MS(type); MS(cover); MS(backdrop); MS(banner); MS(genres); MS(status); MS(season); MS(studio);
        MS(next_at); MS(desc);
        MI(sub); MI(dub); MI(score); MI(eps); MI(dur); MI(next_ep); MI(color);
#undef MS
#undef MI
    }
    const jval *eps = js_find(d, "episodes", is_episodes);
    int cap = js_len(eps), n = 0;
    size_t pool = 0;
    for (const jslot *s = js_first(eps); s; s = js_next(s)) {
        const char *ds = js_str(js_get(js_val(s), "description"));
        size_t L = ds ? strlen(ds) : 0;
        pool += (L < EP_DESC_MAX ? L : EP_DESC_MAX) + 16;
    }
    episode_t *v = malloc((cap + 1) * sizeof *v + pool + 1);
    if (!v) { js_free(d); set_err(err, errlen, "out of memory%s", ""); return -1; }
    char *pp = (char *)(v + cap + 1);
    for (const jslot *s = js_first(eps); s; s = js_next(s)) {
        const jval *e = js_val(s);
        const char *num = js_raw(js_get(e, "number"));
        if (!num || !num[0] || js_num(js_get(e, "number"), -1) < 0) continue;
        episode_t *x = &v[n++];
        memset(x, 0, sizeof *x);
        cpy(x->num, sizeof x->num, num);
        cpy8(x->title, sizeof x->title, js_str(js_get(e, "title")));
        cpy(x->img, sizeof x->img, js_str(js_get(e, "image")));
        day_of(js_get(e, "airDate"), x->air, sizeof x->air);
        x->dur = (int)js_num(js_get(e, "duration"), 0);
        x->filler = js_true(js_get(e, "filler"));
        const char *ds = js_str(js_get(e, "description"));
        size_t L = ds ? strlen(ds) : 0;
        clean_desc(pp, (L < EP_DESC_MAX ? L : EP_DESC_MAX) + 16, ds);
        x->desc = pp;
        pp += strlen(pp) + 1;
    }
    js_free(d);
    /* like ani-cli's sort -nu */
    qsort(v, n, sizeof *v, cmp_ep);
    int w = 0;
    for (int i = 0; i < n; i++)
        if (!w || atof(v[w - 1].num) != atof(v[i].num)) v[w++] = v[i];
    n = w;
    if (!n) { free(v); set_err(err, errlen, "no episodes found%s", ""); return 0; }
    *out = v;
    return n;
}

int ani_show(const char *id, anime_t *info, episode_t **out, char *err, size_t errlen)
{
    return ani_show_on(NULL, id, info, out, err, errlen);
}

int ani_episodes(const char *id, episode_t **out, char *err, size_t errlen)
{
    return ani_show(id, NULL, out, err, errlen);
}

/* ------------------------------------------------------------ media */

static int is_tracks(const jval *v) { return js_type(v) == J_ARR && js_get(js_at(v, 0), "track"); }

/* ani-cli: language en / en-XX / eng / English, or a label starting with English */
static int is_english(const jval *s)
{
    const char *l = js_str(js_get(s, "language")), *lb = js_str(js_get(s, "label"));
    if (l && (!strcmp(l, "en") || !strncmp(l, "en-", 3) || !strcmp(l, "eng") || !strcasecmp(l, "english"))) return 1;
    return lb && !strncasecmp(lb, "english", 7);
}

/* the first English track, or the last English one marked default */
static const char *english_subs(const jval *prov)
{
    const char *pick = NULL;
    for (const jslot *s = js_first(js_get(prov, "subtitles")); s; s = js_next(s)) {
        const jval *t = js_val(s);
        const char *f = js_str(js_get(t, "file"));
        if (!f || !f[0] || !is_english(t)) continue;
        if (!pick || js_true(js_get(t, "default"))) pick = f;
    }
    return pick;
}

static void origin_of(const char *url, char *out, size_t cap)
{
    const char *h = strstr(url, "://");
    if (!h) { out[0] = 0; return; }
    size_t n = (h + 3 - url) + strcspn(h + 3, "/?#");
    snprintf(out, cap, "%.*s", (int)n, url);
}

static int add_provider(const char *track, const jval *prov, int want_subs, source_t **v, int *n, int *cap)
{
    const char *subs = english_subs(prov);
    if ((want_subs == 1 && !subs) || (want_subs == 0 && subs)) return 0;
    const char *pname = js_str(js_get(prov, "provider"));
    int added = 0;
    for (const jslot *ss = js_first(js_get(prov, "servers")); ss; ss = js_next(ss)) {
        const jval *srv = js_val(ss);
        const char *name = js_str(js_get(srv, "server"));
        if (!name || !name[0]) continue;
        const jval *hd = js_get(srv, "headers");
        const char *ref = js_str(js_get(hd, "Referer")), *org = js_str(js_get(hd, "Origin"));
        for (const jslot *st = js_first(js_get(srv, "streams")); st; st = js_next(st)) {
            const jval *strm = js_val(st);
            const char *url = js_str(js_get(strm, "url"));
            if (!url || strncmp(url, "http", 4)) continue;
            if (*n == *cap) {
                int next = *cap * 2;
                source_t *larger = realloc(*v, next * sizeof **v);
                if (!larger) return -1;
                *v = larger;
                *cap = next;
            }
            source_t *s = &(*v)[(*n)++];
            memset(s, 0, sizeof *s);
            cpy(s->track, sizeof s->track, track);
            cpy(s->provider, sizeof s->provider, pname);
            cpy(s->server, sizeof s->server, name);
            cpy(s->url, sizeof s->url, url);
            cpy(s->referer, sizeof s->referer, ref);
            if (org && org[0]) cpy(s->origin, sizeof s->origin, org);
            else if (ref) origin_of(ref, s->origin, sizeof s->origin);
            cpy(s->subs, sizeof s->subs, subs);
            const jval *listed = js_get(prov, "subtitles");
            for (const jslot *it = js_first(listed); it; it = js_next(it)) {
                const char *file = js_str(js_get(js_val(it), "file"));
                if (file && file[0]) s->nsubtitle++;
            }
            if (s->nsubtitle) {
                s->subtitle = calloc(s->nsubtitle, sizeof *s->subtitle);
                if (!s->subtitle) return -1;
            }
            int index = 0;
            for (const jslot *it = js_first(listed); it; it = js_next(it)) {
                const jval *t = js_val(it);
                const char *file = js_str(js_get(t, "file"));
                const char *lang = js_str(js_get(t, "language"));
                const char *label = js_str(js_get(t, "label"));
                if (!file || !file[0]) continue;
                subtitle_track_t *sub = &s->subtitle[index++];
                cpy(sub->file, sizeof sub->file, file);
                cpy(sub->lang, sizeof sub->lang, lang && lang[0] ? lang : label && label[0] ? label : "unknown");
                cpy(sub->label, sizeof sub->label, label && label[0] ? label : sub->lang);
                sub->preferred = js_true(js_get(t, "default"));
            }
            const char *fmt = js_str(js_get(strm, "format"));
            s->hls = fmt ? strstr(fmt, "hls") != NULL : strstr(url, ".m3u8") != NULL;
            if (!s->hls) {   /* direct file: trust the listed quality ("720p"), unknown = may try */
                int q = atoi(js_raw(js_get(strm, "quality")) ? js_raw(js_get(strm, "quality")) : "");
                s->height = q > 0 ? q : 0;
            }
            added++;
        }
    }
    return added;
}

static int ani_sources_on(const char *id, const char *ep, const char *mode, source_t **out,
                          char *err, size_t errlen, CURL *worker, long timeout_ms)
{
    *out = NULL;
    char url[300];
    snprintf(url, sizeof url, ANI_BASE "/watch/%s/x?ep=%s", id, ep);
    jdoc *d = get_data_on(url, err, errlen, worker, timeout_ms);
    if (!d) return -1;
    const jval *tracks = js_find(d, "tracks", is_tracks);
    /* Collect all subtitle providers. The picker prioritizes sources with the selected
     * language, then English soft subtitles, hard subtitles, and sources without text. */
    static const struct { const char *track; int subs; } sub_order[] = { { "ssub", 1 }, { "sub", -1 }, { "ssub", 0 } },
                                                          dub_order[] = { { "dub", -1 } };
    int dub = !strcmp(mode, "dub");
    int passes = dub ? 1 : 3;
    int cap = 32, n = 0;
    source_t *v = calloc(cap, sizeof *v);
    if (!v) { js_free(d); set_err(err, errlen, "out of memory", ""); return -1; }
    for (int p = 0; p < passes; p++) {
        const char *want = dub ? dub_order[p].track : sub_order[p].track;
        int ws = dub ? dub_order[p].subs : sub_order[p].subs;
        for (const jslot *t = js_first(tracks); t; t = js_next(t)) {
            const jval *tr = js_val(t);
            const char *name = js_str(js_get(tr, "track"));
            if (!name || strcmp(name, want)) continue;
            for (const jslot *pv = js_first(js_get(tr, "providers")); pv; pv = js_next(pv))
                if (add_provider(name, js_val(pv), ws, &v, &n, &cap) < 0) {
                    js_free(d);
                    ani_sources_free(v, n);
                    set_err(err, errlen, "out of memory", "");
                    return -1;
                }
        }
    }
    js_free(d);
    if (!n) {
        free(v);
        if (!tracks) set_err(err, errlen, "miruro has no video for this episode%s", "");
        else set_err(err, errlen, "no %s source for this episode", mode);
        return -1;
    }
    *out = v;
    return n;
}

int ani_sources(const char *id, const char *ep, const char *mode, source_t **out, char *err, size_t errlen)
{
    return ani_sources_on(id, ep, mode, out, err, errlen, NULL, 30000L);
}

void ani_sources_free(source_t *v, int n)
{
    if (!v) return;
    for (int i = 0; i < n; i++) {
        free(v[i].master);
        free(v[i].subtitle);
    }
    free(v);
}

/* Miruro providers use several code systems for the same language. Some providers
 * also use short nonstandard codes such as "du" and "sw". The site labels in
 * those cases identify Dutch and Swedish respectively. */
static const char *canonical_language(const subtitle_track_t *track)
{
    static const struct { const char *from, *to; } aliases[] = {
        { "eng", "en" }, { "English", "en" }, { "ara", "ar" },
        { "ch", "zh" }, { "chi", "zh" }, { "cz", "cs" }, { "cze", "cs" },
        { "dan", "da" }, { "du", "nl" }, { "dut", "nl" },
        { "fin", "fi" }, { "fre", "fr" }, { "ger", "de" },
        { "gre", "el" }, { "gr", "el" }, { "heb", "he" },
        { "hin", "hi" }, { "hun", "hu" }, { "in", "id" },
        { "ind", "id" }, { "ita", "it" }, { "jpn", "ja" },
        { "kor", "ko" }, { "nob", "no" }, { "po", "pl" },
        { "pol", "pl" }, { "por", "pt" }, { "rum", "ro" },
        { "rus", "ru" }, { "sp", "es" }, { "spa", "es" },
        { "swe", "sv" }, { "tha", "th" }, { "tu", "tr" },
        { "tur", "tr" }, { "vie", "vi" }
    };
    if (!strcasecmp(track->lang, "sw") && !strncasecmp(track->label, "Swedish", 7))
        return "sv";
    for (size_t i = 0; i < sizeof aliases / sizeof aliases[0]; i++)
        if (!strcasecmp(track->lang, aliases[i].from)) return aliases[i].to;
    return track->lang;
}

/* Language is episode-local, but the user's last choice is retained in config.txt.
 * Preserve a working English fallback when the preferred language is absent. */
void ani_select_subtitles(source_t *v, int n, const char *language)
{
    subtitle_track_t requested = { 0 };
    cpy(requested.lang, sizeof requested.lang, language);
    const char *wanted = canonical_language(&requested);
    for (int i = 0; i < n; i++) {
        source_t *s = &v[i];
        const subtitle_track_t *best = NULL, *english = NULL;
        s->subs_match = 0;
        for (int j = 0; j < s->nsubtitle; j++) {
            const subtitle_track_t *t = &s->subtitle[j];
            const char *code = canonical_language(t);
            int match = !strcasecmp(code, wanted) ||
                        (!strncasecmp(code, wanted, strlen(wanted)) &&
                         code[strlen(wanted)] == '-');
            int en = !strcasecmp(code, "en") || !strncasecmp(t->label, "English", 7);
            if ((match || (!strcasecmp(wanted, "en") && en)) && (!best || t->preferred)) best = t;
            if (en && (!english || t->preferred)) english = t;
        }
        s->subs_match = best != NULL;
        const subtitle_track_t *selected = best ? best : english;
        snprintf(s->subs, sizeof s->subs, "%s", selected ? selected->file : "");
    }
}

/* Use the same provider list and language matching as playback. No HLS playlist or
 * media segment is probed, so each check is one watch-page request. */
int ani_episode_subtitle(CURL *worker, const char *id, const char *ep, const char *language,
                         subtitle_language_t *seen, int *nseen, int cap)
{
    source_t *sources = NULL;
    char err[160] = "";
    int count = ani_sources_on(id, ep, "sub", &sources, err, sizeof err, worker, 8000L);
    if (count < 1) {
        net_log("subtitle check ep=%s: %s", ep, err);
        if (!strcmp(err, "HTTP 429 from site")) return -3;
        return strstr(err, "no sub source") ? 0 : -1;
    }
    ani_select_subtitles(sources, count, language);
    int available = 0;
    for (int i = 0; i < count; i++) {
        const source_t *source = &sources[i];
        if (strcmp(source->track, "ssub")) continue;
        if (source->subs_match) available = 1;
        for (int t = 0; t < source->nsubtitle; t++) {
            const subtitle_track_t *track = &source->subtitle[t];
            const char *code = canonical_language(track);
            int known = 0;
            for (int k = 0; k < *nseen; k++)
                if (!strcasecmp(seen[k].lang, code)) { known = 1; break; }
            if (!known && *nseen < cap) {
                subtitle_language_t *entry = &seen[(*nseen)++];
                cpy(entry->lang, sizeof entry->lang, code);
                cpy(entry->label, sizeof entry->label, track->label);
            }
        }
    }
    ani_sources_free(sources, count);
    return available;
}

int ani_subtitle_languages(const source_t *v, int n, subtitle_track_t *out, int cap)
{
    int count = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < v[i].nsubtitle; j++) {
            const subtitle_track_t *t = &v[i].subtitle[j];
            const char *language = canonical_language(t);
            int found = 0;
            for (int k = 0; k < count; k++)
                if (!strcasecmp(out[k].lang, language)) {
                    if (strlen(t->label) < strlen(out[k].label))
                        cpy(out[k].label, sizeof out[k].label, t->label);
                    found = 1;
                    break;
                }
            if (!found && count < cap) {
                out[count] = *t;
                cpy(out[count].lang, sizeof out[count].lang, language);
                out[count].file[0] = 0;
                count++;
            }
        }
    return count;
}

/* best variant height that fits maxq in an HLS master playlist (same rules as the player's
 * hls_choose: H.264 only, <= maxq + 16 high, <= ani_max_width_for_height(maxq) wide) */
static int master_fit(const char *m3u, int maxq, int *wout)
{
    int best = -1, bw = 0, have_inf = 0, any = 0;
    char inf[1024] = "";
    for (const char *l = m3u; *l;) {
        const char *e = l + strcspn(l, "\r\n");
        size_t L = (size_t)(e - l);
        if (L > 18 && !strncmp(l, "#EXT-X-STREAM-INF:", 18)) {
            snprintf(inf, sizeof inf, "%.*s", (int)(L < sizeof inf - 1 ? L : sizeof inf - 1), l);
            have_inf = 1;
        } else if (have_inf && L && l[0] != '#') {
            any = 1;
            have_inf = 0;
            int w = 0, h = 0;
            if (ani_hls_parse_inf(inf, &w, &h, NULL, NULL, 0)) {
                if (!h) h = 1;   /* unknown size: the player decides */
                if (ani_variant_fits(w, h, maxq) && h > best) { best = h; bw = w; }
            }
        }
        l = *e ? e + 1 : e;
        if (*l == '\n') l++;
    }
    if (!any) best = 1;   /* a media playlist, not a master: one quality, size unknown */
    if (wout) *wout = bw;
    return best;
}

static int probe(source_t *s, int maxq, CURL *client)
{
    if (!s->hls) return s->height == 0 ? 1 :
                        s->height > ani_max_height_slack(maxq) ? -1 : s->height;
    if (s->master) return master_fit(s->master, maxq, &s->width);
    long st = 0;
    char e[200];
    size_t size = 0;
    char *m = net_get2_final_on(client, s->url, s->referer, s->origin, &st, &size, e, sizeof e,
                                12000L, s->final_url, sizeof s->final_url);
    if (!m || st != 200 || !strstr(m, "#EXTM3U")) {
        net_log("playlist rejected %s (HTTP %ld, %s)\n", s->url, st, e);
        free(m);
        return -2;
    }
    int h = master_fit(m, maxq, &s->width);
    if (size <= 65536) s->master = m;
    else free(m);
    return h;
}

static int source_group(const source_t *s)
{
    if (!strcmp(s->track, "dub")) return 0;
    if (!strcmp(s->track, "ssub") && s->subs_match) return 0;
    if (!strcmp(s->track, "ssub") && s->subs[0]) return 1;
    if (!strcmp(s->track, "sub")) return 2;
    return 3;
}

int ani_pick(source_t *v, int n, int maxq, char *err, size_t errlen)
{
    CURL *client = curl_easy_init();
    if (!client) { snprintf(err, errlen, "cannot start network request"); return -1; }
    int probes = 0, chosen = -1;
    for (int group = 0; group < 4; group++) {
        int best = -1;
        const source_t *mirror = NULL;
        for (int i = 0; i < n; i++) {
            source_t *s = &v[i];
            if (source_group(s) != group || s->height == -3 || s->height == -2)
                continue;
            /* One answering mirror establishes the provider's available qualities.
             * A failed mirror never suppresses another host. After playback fails,
             * its -3 state lets the next listed mirror be tried on the next pass. */
            if (mirror && !strcmp(mirror->provider, s->provider) &&
                !strcmp(mirror->referer, s->referer) &&
                !strcmp(mirror->origin, s->origin)) continue;
            int duplicate_failed = 0, duplicate_rejected = 0;
            for (int j = 0; j < i; j++)
                if (!strcmp(v[j].url, s->url) &&
                    !strcmp(v[j].referer, s->referer) &&
                    !strcmp(v[j].origin, s->origin)) {
                    if (v[j].height == -3 || v[j].height == -2) duplicate_failed = 1;
                    else if (v[j].height == -1) duplicate_rejected = 1;
                }
            if (duplicate_failed) { s->height = -3; continue; }
            if (duplicate_rejected) { s->height = -1; continue; }
            if (!s->hls && s->height > ani_max_height_slack(maxq)) s->height = -1;
            if (!s->height) {
                int need_net = s->hls && !s->master;
                if (need_net && probes == 8) { chosen = best >= 0 ? best : -2; goto done; }
                s->height = probe(s, maxq, client);
                if (need_net) probes++;
            }
            /* Only a mirror with a fitting variant establishes the provider's qualities;
             * a mirror rejected only for exceeding maxq must not hide a sibling mirror
             * on the same provider that actually offers <= maxq. */
            if (s->height == -1) continue;
            if (s->height >= maxq) { chosen = i; goto done; }
            if (s->height > 0) {
                mirror = s;
                if (best < 0 || s->height > v[best].height) best = i;
            }
        }
        if (best >= 0) { chosen = best; goto done; }
    }
    snprintf(err, errlen, "no reachable stream up to %dp from %d listed sources", maxq, n);
done:
    curl_easy_cleanup(client);
    return chosen;
}

void ani_pick_reset_rejected(source_t *v, int n)
{
    for (int i = 0; i < n; i++)
        if (v[i].height == -1) v[i].height = 0;
}
