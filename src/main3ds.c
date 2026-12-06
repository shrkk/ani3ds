/*
 * ani3ds - ani-cli for the 3DS (New 3DS MVD hardware + Old 3DS/2DS software + Y2R).
 * Same source and flow as ani-cli 5.2.0 (miruro -> provider servers -> HLS),
 * soft subtitles on screen.
 *
 * Graphical interface: gui.c. This file: settings, history, playback glue and the classic
 * text interface (top screen: lists, bottom screen: help, status, log).
 * Files: sdmc:/3ds/ani3ds/{history.txt,covers.txt,config.txt,log.txt}
 */
#include <3ds.h>
#include <3ds/allocator/mappable.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <malloc.h>
#include <sys/stat.h>
#include <math.h>
#include <errno.h>
#include "net.h"
#include "scrape.h"
#include "subs.h"
#include "overlay.h"
#include "vp.h"
#include "gx.h"
#include "app.h"
#include "heap_config.h"
#include "quality_fit.h"

/* libctru's default main stack is 32 KB; ffmpeg's stream probing decodes
 * H.264 on this thread and needs more (crashed in ff_h264 at 0.1). */
u32 __stacksize__ = 1024 * 1024;

#define DIR "sdmc:/3ds/ani3ds"
#define SOC_SIZE 0x100000
#define ROWS 24                 /* list rows on the top screen */

extern char *fake_heap_start;
extern char *fake_heap_end;
extern u32 __ctru_heap;
extern u32 __ctru_linear_heap;
extern u32 __ctru_heap_size;
extern u32 __ctru_linear_heap_size;

void __system_allocateHeaps(void)
{
    Handle reslimit = 0;
    if (R_FAILED(svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE)))
        svcBreak(USERBREAK_PANIC);

    s64 maxCommit = 0, currentCommit = 0;
    ResourceLimitType reslimitType = RESLIMIT_COMMIT;
    svcGetResourceLimitLimitValues(&maxCommit, reslimit, &reslimitType, 1);
    svcGetResourceLimitCurrentValues(&currentCommit, reslimit, &reslimitType, 1);
    svcCloseHandle(reslimit);

    u32 remaining = (u32)(maxCommit - currentCommit) & ~0xFFFu;
    compute_3ds_heaps((u32)maxCommit, remaining, &__ctru_heap_size, &__ctru_linear_heap_size);

    if (R_FAILED(svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0x0,
                                  __ctru_heap_size, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE)))
        svcBreak(USERBREAK_PANIC);
    if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0x0, 0x0,
                                  __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR, MEMPERM_READ | MEMPERM_WRITE)))
        svcBreak(USERBREAK_PANIC);

    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char *)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}

static PrintConsole top, bot;   /* bot: rows 0-17 of the bottom screen (help, log) */
static PrintConsole setc;       /* rows 18-29: touch settings, playback status */
#define SET_Y 18                /* first character row of setc */
static FILE *g_logf;

/* ------------------------------------------------------------ state */
/* key: "al:<anilist>:<miruro id>" (ani-cli keys history on AniList, the miruro id is only a cache),
 * "mi:<miruro id>" for shows without AniList id; anything else is a 0.1.x hianime slug */
hist_t g_hist[HIST_MAX];
int g_nhist;

int g_n3ds;
int g_is_2ds;
char g_mode[8] = "sub";
int g_subs_on = 1;
int g_maxq = 360;        /* largest stream height to pick (360 default on Old 3DS, 480 on New 3DS) */
int g_wide = 0;                 /* 800 px top screen (New 3DS / Old 3DS XL, disabled on 2DS) */
int g_subsize = 100;     /* subtitle size in percent (D-pad up/down while playing) */
int g_bot_off;                  /* bottom screen backlight off (SELECT) */
int g_ui_text;                  /* classic text interface (config ui=text) */
int g_pics = 1;                 /* cover pictures in the graphical interface */
static const char *g_help = "";  /* help text of the current screen, to redraw it */

static anime_t *g_res;          /* search results */
static int g_nres;
static char g_query[256];
static char g_res_next[512];      /* cursor of the next results page ("" none) */

anime_t g_show;                 /* the show whose episodes are listed */
episode_t *g_eps;
int g_neps;

static subs_t g_subs;           /* current subtitle track */
static char g_subs_url[1024];   /* ... and where it came from */
char g_sub_lang[32] = "en";    /* the preferred language */
/* Languages observed in the site's soft-subtitle tracks on the test console. */
subtitle_language_t g_site_langs[SUB_LANGUAGE_MAX] = {
    { "en", "English" }, { "pl", "Portuguese (Brazil)" },
    { "ru", "Russian (Russia)" }, { "zh", "Chinese (Simplified)" },
    { "ar", "Arabic (Saudi Arabia)" }, { "ge", "German (Germany)" },
    { "es", "Spanish (Latin America)" }, { "fr", "French (France)" },
    { "it", "Italian (Italy)" }, { "de", "German" },
    { "pt", "Portuguese" }, { "id", "Indonesian" },
    { "ma", "Malay" }, { "th", "Thai" },
    { "vi", "Vietnamese" }, { "may", "Malay" }
};
int g_nsite_langs = 16;

int observe_subtitle_language(const char *code, const char *label)
{
    (void)code;
    (void)label;
    return 0; /* scanning checks availability, never changes settings choices */
}
static char g_checkpoint_ep[16];
static u64 g_last_checkpoint;
static source_t *g_src;         /* servers of the current episode */
static int g_nsrc;

/* ------------------------------------------------------------ output */
static void present(void)
{
    if (aptShouldClose()) return;
    gfxFlushBuffers();
    gfxSwapBuffers();
    gspWaitForVBlank();
}

static LightLock g_loglock;

/* The GUI changes logging between playback sessions. Background jobs may still write. */
int app_set_logging(int enabled)
{
    if (enabled == vp_debug) return 0;
    LightLock_Lock(&g_loglock);
    if (enabled) {
        g_logf = fopen(DIR "/log.txt", "w");
        if (!g_logf) {
            LightLock_Unlock(&g_loglock);
            return -1;
        }
        fputs("ani3ds " VERSION " debug\n", g_logf);
        fflush(g_logf);
    } else {
        fclose(g_logf);
        g_logf = NULL;
    }
    vp_debug = enabled;
    LightLock_Unlock(&g_loglock);
    return 0;
}

static void log_put(const char *s)   /* to log.txt, under the lock */
{
    LightLock_Lock(&g_loglock);
    if (g_logf) {
        fputs(s, g_logf);
        if (!s[0] || s[strlen(s) - 1] != '\n') fputc('\n', g_logf);
        fflush(g_logf);
    }
    LightLock_Unlock(&g_loglock);
}

void app_log(const char *fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    log_put(b);
}

static void logf_(const char *fmt, ...)
{
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    if (b[0] && strcmp(b, "\n")) log_put(b);
    if (g_gui) return;   /* the graphical interface owns the screens (no console framebuffer) */
    consoleSelect(&bot);
    printf("%.118s", b);
    consoleSelect(&top);
}

/* ------------------------------------------------------------ touch settings */
enum { S_MODE, S_SUBS, S_MAXQ, S_WIDE, S_SCREEN, S_SUBSIZE, S_COUNT };
typedef struct { int id, row; } slot_t;   /* row: setc row of the setting's text */
static int g_hit_row[S_COUNT] = { -9, -9, -9, -9, -9, -9 };   /* screen text row (0-29) where each setting was drawn */
/* no bottom screen slot: it goes off only while a video plays, with SELECT */
static const slot_t menu_slots[] = { { S_MODE, 1 }, { S_SUBS, 3 }, { S_MAXQ, 5 }, { S_WIDE, 7 }, { S_SUBSIZE, 9 } };
static const slot_t play_slots[] = { { S_SUBS, 4 }, { S_WIDE, 6 }, { S_SUBSIZE, 8 } };
#define NSLOTS(v) ((int)(sizeof v / sizeof *v))

static int g_switch_ui;   /* SELECT in the classic interface: every screen backs out, home() switches */

static Thread backlight_thread;
static LightEvent backlight_request;
static int backlight_on, backlight_stop;
static int playback_config_dirty;

static void set_bottom_light(int on)
{
    if (R_FAILED(gspLcdInit())) return;
    if (on) GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
    else GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM);
    gspLcdExit();
}

static void backlight_worker(void *arg)
{
    (void)arg;
    for (;;) {
        LightEvent_Wait(&backlight_request);
        int stopping = __atomic_load_n(&backlight_stop, __ATOMIC_ACQUIRE);
        set_bottom_light(__atomic_load_n(&backlight_on, __ATOMIC_ACQUIRE));
        if (stopping) return;
    }
}

void bottom_light(int on)
{
    if (!backlight_thread) { set_bottom_light(on); return; }
    __atomic_store_n(&backlight_on, on, __ATOMIC_RELEASE);
    LightEvent_Signal(&backlight_request);
}

static void apply_setting(int id, int during_playback)
{
    switch (id) {
    case S_MODE: strcpy(g_mode, strcmp(g_mode, "sub") ? "sub" : "dub"); break;
    case S_SUBS: g_subs_on = !g_subs_on; break;
    case S_MAXQ: g_maxq = ani_next_maxq(g_maxq, 1, g_n3ds); break;
    case S_WIDE: if (g_is_2ds) return; g_wide = !g_wide; break;
    case S_SCREEN: g_bot_off = !g_bot_off; bottom_light(!g_bot_off); return;
    case S_SUBSIZE: g_subsize = 100; overlay_set_size(100); break;   /* the "reset" button */
    }
    if (during_playback) playback_config_dirty = 1;
    else save_config();
}

/* setting under the touched point, or -1: the nearest drawn setting within one text row
 * (8 px) above or below its text, so the tap area is centred on what you see */
static int touched_slot(const slot_t *v, int n)
{
    touchPosition t;
    hidTouchRead(&t);
    int best = -1, bd = 99;
    for (int i = 0; i < n; i++) {
        int cy = g_hit_row[v[i].id] * 8 + 4;     /* centre of the text row in pixels */
        int d = t.py > cy ? t.py - cy : cy - t.py;
        if (d <= 12 && d < bd) { bd = d; best = v[i].id; }
    }
    return best;
}

static void draw_slots(const slot_t *v, int n)
{
    static const char *name[] = { "Audio", "Subtitles", "Max quality", "Top screen", "Bottom screen", "Subtitle size" };
    consoleSelect(&setc);
    for (int i = 0; i < n; i++) {
        const char *a, *b;
        int first;
        if (v[i].id == S_SUBSIZE) {   /* value + reset button; D-pad up/down changes it while playing */
            printf("\x1b[%d;1H\x1b[2K  %-14s%3d%%  \x1b[30;47m reset \x1b[0m \x1b[2m\x18\x19 D-pad\x1b[0m", v[i].row + 1,
                   name[S_SUBSIZE], g_subsize);
            g_hit_row[S_SUBSIZE] = (setc.windowY - 1) + (setc.cursorY - 1);
            continue;
        }
        if (v[i].id == S_MAXQ) {
            static const int o3[3] = { 240, 360, 480 };
            static const int n3[3] = { 360, 480, 720 };
            const int *ts = g_n3ds ? n3 : o3;
            printf("\x1b[%d;1H\x1b[2K  %-14s", v[i].row + 1, name[S_MAXQ]);
            for (int t = 0; t < 3; t++)
                printf("%s %dp \x1b[0m ", g_maxq == ts[t] ? "\x1b[30;47m" : "\x1b[2m", ts[t]);
            g_hit_row[S_MAXQ] = (setc.windowY - 1) + (setc.cursorY - 1);
            continue;
        }
        if (v[i].id == S_WIDE && g_is_2ds) {
            printf("\x1b[%d;1H\x1b[2K  %-14s\x1b[2m400 px (2DS)\x1b[0m", v[i].row + 1, name[S_WIDE]);
            g_hit_row[S_WIDE] = -9;
            continue;
        }
        switch (v[i].id) {
        case S_MODE: a = "sub"; b = "dub"; first = !strcmp(g_mode, "sub"); break;
        case S_SUBS: a = "on"; b = "off"; first = g_subs_on; break;
        case S_WIDE: a = "400 px"; b = "800 px"; first = !g_wide; break;
        default: a = "on"; b = "off"; first = !g_bot_off; break;
        }
        printf("\x1b[%d;1H\x1b[2K  %-14s%s %s \x1b[0m %s %s \x1b[0m", v[i].row + 1, name[v[i].id],
               first ? "\x1b[30;47m" : "\x1b[2m", a, first ? "\x1b[2m" : "\x1b[30;47m", b);
        g_hit_row[v[i].id] = (setc.windowY - 1) + (setc.cursorY - 1);   /* 0-based screen row of the text */
    }
    consoleSelect(&top);
}

static void menu_settings(void)
{
    for (int i = 0; i < S_COUNT; i++) g_hit_row[i] = -9;
    consoleSelect(&setc);
    consoleClear();
    draw_slots(menu_slots, NSLOTS(menu_slots));
}

static void bottom_help(const char *lines)
{
    g_help = lines;
    consoleSelect(&setc);
    consoleClear();
    if (*lines) menu_settings();   /* empty help = playback / message screens */
    consoleSelect(&bot);
    consoleClear();
    printf("\x1b[36;1mani3ds " VERSION "\x1b[0m  \x1b[33m%s\x1b[0m  subs \x1b[33m%s\x1b[0m  max \x1b[33m%dp\x1b[0m\n", g_mode, g_subs_on ? "on" : "off", g_maxq);
    printf("\x1b[2m---------------------------------------\x1b[0m\n");
    if (*lines) {   /* no second rule when there is no help text (playback screen) */
        printf("%s", lines);
        printf("\x1b[2m---------------------------------------\x1b[0m\n");
    }
    consoleSelect(&top);
}

static void busy(const char *what)
{
    if (g_gui) { gui_busy(what); return; }
    consoleSelect(&bot);
    printf("\x1b[33m%s...\x1b[0m\n", what);
    consoleSelect(&top);
    present();
}

/* titles are UTF-8, the console font is CP437: a converted copy (4 rotating buffers) */
static const char *con(const char *s)
{
    static char b[4][256];
    static int k;
    char *o = b[k++ & 3];
    snprintf(o, 256, "%s", s ? s : "");
    text_437(o);
    return o;
}

/* history titles written by 0.2.x are CP437: back to UTF-8 (valid UTF-8 is left alone) */
static int utf8_ok(const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        int n;
        if (*p < 0x80) n = 0;
        else if (*p >= 0xC2 && *p <= 0xDF) n = 1;
        else if (*p >= 0xE0 && *p <= 0xEF) n = 2;
        else if (*p >= 0xF0 && *p <= 0xF4) n = 3;
        else return 0;
        p++;
        while (n--) { if ((*p & 0xC0) != 0x80) return 0; p++; }
    }
    return 1;
}

static void utf8_fix(char *s, size_t cap)
{
    static const unsigned short cp437[128] = {
        0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
        0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
        0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
        0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
        0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
        0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
        0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
        0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
    };
    if (utf8_ok(s)) return;
    char o[600];
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && n + 4 < sizeof o && n + 4 < cap; p++) {
        unsigned c = *p < 0x80 ? *p : cp437[*p - 0x80];
        if (c < 0x80) o[n++] = c;
        else if (c < 0x800) { o[n++] = 0xC0 | c >> 6; o[n++] = 0x80 | (c & 63); }
        else { o[n++] = 0xE0 | c >> 12; o[n++] = 0x80 | ((c >> 6) & 63); o[n++] = 0x80 | (c & 63); }
    }
    o[n] = 0;
    memcpy(s, o, n + 1);
}

/* fit a string into n columns */
static void fit(char *out, const char *in, int n)
{
    int L = strlen(in);
    if (L <= n) { strcpy(out, in); return; }
    memcpy(out, in, n - 2);
    strcpy(out + n - 2, "..");
}

/* ------------------------------------------------------------ files */
void save_config(void)
{
    FILE *f = fopen(DIR "/config.txt", "w");
    if (!f) return;
    fprintf(f, "mode=%s\nsubs=%d\nmaxq=%d\nwide=%d\nsubsize=%d\nui=%s\npics=%d\nvol=%d\nsublang=%s\nlogging=%d\n",
            g_mode, g_subs_on, g_maxq, g_wide, g_subsize, g_ui_text ? "text" : "gui", g_pics, vp_gain, g_sub_lang, vp_debug);
    fclose(f);
}

static void load_config(void)
{
    FILE *f = fopen(DIR "/config.txt", "r");
    if (!f) return;
    char l[128];
    int logging = 0;
    while (fgets(l, sizeof l, f)) {
        if (!strncmp(l, "mode=dub", 8)) strcpy(g_mode, "dub");
        if (!strncmp(l, "mode=sub", 8)) strcpy(g_mode, "sub");
        if (!strncmp(l, "subs=", 5)) g_subs_on = atoi(l + 5) != 0;
        if (!strncmp(l, "sublang=", 8)) {
            l[strcspn(l, "\r\n")] = 0;
            if (l[8] && strspn(l + 8, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") == strlen(l + 8))
                snprintf(g_sub_lang, sizeof g_sub_lang, "%s", l + 8);
        }
        if (!strncmp(l, "maxq=", 5)) g_maxq = ani_clamp_maxq(atoi(l + 5), g_n3ds);
        if (!strncmp(l, "wide=", 5)) g_wide = g_is_2ds ? 0 : (atoi(l + 5) != 0);
        if (!strncmp(l, "subsize=", 8)) { overlay_set_size(atoi(l + 8)); g_subsize = overlay_size(); }
        if (!strncmp(l, "ui=text", 7)) g_ui_text = 1;
        if (!strncmp(l, "ui=gui", 6)) g_ui_text = 0;
        if (!strncmp(l, "pics=", 5)) g_pics = atoi(l + 5) != 0;
        if (!strncmp(l, "vol=", 4)) { int v = atoi(l + 4); vp_gain = v < 25 ? 25 : v > 400 ? 400 : v; }
        if (!strncmp(l, "logging=", 8)) logging = atoi(l + 8) == 1;
    }
    fclose(f);
    app_set_logging(logging);
    int found = 0;
    for (int i = 0; i < g_nsite_langs; i++)
        if (!strcasecmp(g_sub_lang, g_site_langs[i].lang)) { found = 1; break; }
    if (!found) strcpy(g_sub_lang, "en"); /* old hardcoded choices were not site-verified */
}

static int positions_wait_idle(unsigned ms);
void load_history(void)
{
    /* On interface switching, the in-memory history is authoritative if the
     * SD writer has not finished. Never replace it with an older snapshot. */
    if (!positions_wait_idle(2000)) return;
    g_nhist = 0;
    FILE *f = fopen(DIR "/history.txt", "r");
    if (!f) return;
    char l[512];
    while (g_nhist < HIST_MAX && fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        char *t1 = strchr(l, '\t');
        if (!t1) continue;
        *t1++ = 0;
        char *t2 = strchr(t1, '\t');
        if (!t2) continue;
        *t2++ = 0;
        hist_t *h = &g_hist[g_nhist++];
        snprintf(h->key, sizeof h->key, "%s", l);
        snprintf(h->ep, sizeof h->ep, "%s", t1);
        snprintf(h->title, sizeof h->title, "%s", t2);
        h->cover[0] = 0;
        h->pos = 0;
        utf8_fix(h->title, sizeof h->title);
    }
    fclose(f);
    /* the covers the graphical interface shows: an own file, so history.txt keeps its format */
    f = fopen(DIR "/covers.txt", "r");
    if (f) while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        char *t = strchr(l, '\t');
        if (!t) continue;
        *t++ = 0;
        for (int i = 0; i < g_nhist; i++)
            if (!strcmp(g_hist[i].key, l)) snprintf(g_hist[i].cover, sizeof g_hist[i].cover, "%s", t);
    }
    if (f) fclose(f);
    f = fopen(DIR "/positions.txt", "r");
    if (!f) f = fopen(DIR "/positions.bak", "r");
    if (!f) return;
    while (fgets(l, sizeof l, f)) {
        char key[160], ep[16];
        double pos;
        if (sscanf(l, "%159[^\t]\t%15[^\t]\t%lf", key, ep, &pos) != 3 || !isfinite(pos) || pos < 0) continue;
        for (int i = 0; i < g_nhist; i++)
            if (!strcmp(g_hist[i].key, key) && !strcmp(g_hist[i].ep, ep)) {
                g_hist[i].pos = pos;
                break;
            }
    }
    fclose(f);
}

typedef struct {
    int count;
    struct { char key[160], ep[16]; double pos; } rows[HIST_MAX];
} positions_snapshot;
static Thread g_positions_thread;
static LightLock g_positions_lock;
static CondVar g_positions_cv;
static positions_snapshot *g_positions_pending;
static int g_positions_busy, g_positions_stop;

static void positions_write(const positions_snapshot *s)
{
    FILE *f = fopen(DIR "/positions.tmp", "w");
    if (!f) return;
    int ok = 1;
    for (int i = 0; i < s->count; i++)
        if (s->rows[i].pos > 3 &&
            fprintf(f, "%s\t%s\t%.0f\n", s->rows[i].key, s->rows[i].ep, s->rows[i].pos) < 0)
            ok = 0;
    if (fclose(f) != 0) ok = 0;
    if (!ok) { remove(DIR "/positions.tmp"); return; }
    /* If only the backup survived a previous interruption, do not delete it
     * before the new primary exists. A single worker owns these paths. */
    struct stat st;
    if (stat(DIR "/positions.txt", &st) == 0) {
        remove(DIR "/positions.bak");
        if (rename(DIR "/positions.txt", DIR "/positions.bak") != 0) return;
    } else if (errno != ENOENT) return;
    if (rename(DIR "/positions.tmp", DIR "/positions.txt") == 0)
        remove(DIR "/positions.bak");
    else
        rename(DIR "/positions.bak", DIR "/positions.txt");
}

static void positions_worker(void *arg)
{
    (void)arg;
    for (;;) {
        LightLock_Lock(&g_positions_lock);
        while (!g_positions_pending && !g_positions_stop)
            CondVar_WaitTimeout(&g_positions_cv, &g_positions_lock, 1000000000LL);
        positions_snapshot *s = g_positions_pending;
        g_positions_pending = NULL;
        if (!s && g_positions_stop) { LightLock_Unlock(&g_positions_lock); return; }
        g_positions_busy = 1;
        LightLock_Unlock(&g_positions_lock);
        positions_write(s);
        free(s);
        LightLock_Lock(&g_positions_lock);
        g_positions_busy = 0;
        LightLock_Unlock(&g_positions_lock);
    }
}

static int positions_wait_idle(unsigned ms)
{
    if (!g_positions_thread) return 1;
    u64 deadline = osGetTime() + ms;
    for (;;) {
        LightLock_Lock(&g_positions_lock);
        int idle = !g_positions_pending && !g_positions_busy;
        LightLock_Unlock(&g_positions_lock);
        if (idle) return 1;
        if (osGetTime() >= deadline) return 0;
        svcSleepThread(10000000);
    }
}

static void save_positions(void)
{
    positions_snapshot *s = calloc(1, sizeof *s);
    if (!s) return;
    s->count = g_nhist;
    for (int i = 0; i < s->count; i++) {
        snprintf(s->rows[i].key, sizeof s->rows[i].key, "%s", g_hist[i].key);
        snprintf(s->rows[i].ep, sizeof s->rows[i].ep, "%s", g_hist[i].ep);
        s->rows[i].pos = g_hist[i].pos;
    }
    if (!g_positions_thread) {
        LightLock_Init(&g_positions_lock);
        CondVar_Init(&g_positions_cv);
        s32 prio = 0x30;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        g_positions_thread = threadCreate(positions_worker, NULL, 32 * 1024,
                                           prio < 0x3e ? prio + 2 : 0x3f, -2, false);
        if (!g_positions_thread) { free(s); return; }
    }
    LightLock_Lock(&g_positions_lock);
    positions_snapshot *old = g_positions_pending;
    g_positions_pending = s;
    CondVar_Broadcast(&g_positions_cv);
    LightLock_Unlock(&g_positions_lock);
    free(old); /* replaced pending snapshot was never taken by the worker */
}

static void positions_shutdown(void)
{
    if (!g_positions_thread) return;
    LightLock_Lock(&g_positions_lock);
    g_positions_stop = 1;
    CondVar_Broadcast(&g_positions_cv);
    LightLock_Unlock(&g_positions_lock);
    if (threadJoin(g_positions_thread, 5000000000ULL) != 0) {
        /* A stuck SD service must not race normal libc/FS shutdown. The last
         * committed snapshot/backup remains intact as far as the FS permits. */
        svcExitProcess();
        for (;;) svcSleepThread(1000000000LL);
    }
    threadFree(g_positions_thread);
    g_positions_thread = NULL;
}

void save_history(void)
{
    FILE *f = fopen(DIR "/history.txt", "w");
    if (!f) return;
    for (int i = 0; i < g_nhist; i++) fprintf(f, "%s\t%s\t%s\n", g_hist[i].key, g_hist[i].ep, g_hist[i].title);
    fclose(f);
    f = fopen(DIR "/covers.txt", "w");
    if (!f) return;
    for (int i = 0; i < g_nhist; i++) if (g_hist[i].cover[0]) fprintf(f, "%s\t%s\n", g_hist[i].key, g_hist[i].cover);
    fclose(f);
    save_positions();
}

void make_key(const anime_t *a, char *out, size_t cap)
{
    if (a->al[0]) snprintf(out, cap, "al:%s:%s", a->al, a->id);
    else snprintf(out, cap, "mi:%s", a->id);
}

/* 1 = current format (al / id filled), 0 = a 0.1.x hianime entry */
int parse_key(const char *key, anime_t *a)
{
    a->al[0] = a->id[0] = 0;
    if (!strncmp(key, "al:", 3)) {
        const char *c = strchr(key + 3, ':');
        int n = c ? (int)(c - key - 3) : (int)strlen(key + 3);
        snprintf(a->al, sizeof a->al, "%.*s", n, key + 3);
        if (c) snprintf(a->id, sizeof a->id, "%s", c + 1);
        return 1;
    }
    if (!strncmp(key, "mi:", 3)) { snprintf(a->id, sizeof a->id, "%s", key + 3); return 1; }
    return 0;
}

int hist_find(const anime_t *a)
{
    for (int i = 0; i < g_nhist; i++) {
        anime_t h;
        if (!parse_key(g_hist[i].key, &h)) continue;
        if (a->al[0] && h.al[0] ? !strcmp(a->al, h.al) : (h.id[0] && !strcmp(a->id, h.id))) return i;
    }
    return -1;
}

/* move/insert the show to the top with its last watched episode */
static void history_update(const anime_t *a, const char *ep)
{
    hist_t h;
    int i = hist_find(a);
    make_key(a, h.key, sizeof h.key);
    snprintf(h.title, sizeof h.title, "%s", a->title);
    snprintf(h.ep, sizeof h.ep, "%s", ep);
    snprintf(h.cover, sizeof h.cover, "%s", a->cover[0] ? a->cover : i >= 0 ? g_hist[i].cover : "");
    h.pos = i >= 0 && !strcmp(g_hist[i].ep, ep) ? g_hist[i].pos : 0;
    if (i < 0) { if (g_nhist < HIST_MAX) g_nhist++; i = g_nhist - 1; }
    memmove(&g_hist[1], &g_hist[0], i * sizeof h);
    g_hist[0] = h;
    save_history();
}

const char *history_ep(const anime_t *a)
{
    int i = hist_find(a);
    return i >= 0 ? g_hist[i].ep : NULL;
}

/* ------------------------------------------------------------ generic list */
typedef void (*row_fn)(int i, char *out, int width);

/* draws `n` rows with selection `sel`, scrolled so sel is visible */
static void draw_list(const char *title, int n, int sel, row_fn row, const char *footer)
{
    consoleSelect(&top);
    consoleClear();
    char t[51];
    fit(t, con(title), 50);
    printf("\x1b[1;1H\x1b[36;1m%s\x1b[0m\n", t);
    printf("\x1b[2m-------------------------------------------------\x1b[0m");
    int first = sel - ROWS / 2;
    if (first > n - ROWS) first = n - ROWS;
    if (first < 0) first = 0;
    for (int r = 0; r < ROWS && first + r < n; r++) {
        int i = first + r;
        char line[64];
        row(i, line, 47);
        if (i == sel) { int L = strlen(line); while (L < 48) line[L++] = ' '; line[L] = 0; }
        printf("\x1b[%d;1H%s%s\x1b[0m", 3 + r, i == sel ? "\x1b[30;47m>" : " ", line);
    }
    if (n > ROWS) printf("\x1b[28;1H\x1b[2m%d/%d\x1b[0m", sel + 1, n);
    if (footer) printf("\x1b[29;1H%s", footer);
    present();
}

/* standard list navigation; returns key that ended it (A/B/X/Y/START/SELECT) */
static u32 list_nav(int *sel, int n, u32 k)
{
    if (!n) return 0;
    if (k & KEY_DOWN) *sel = (*sel + 1) % n;
    if (k & KEY_UP) *sel = (*sel - 1 + n) % n;
    if (k & KEY_RIGHT) { *sel += ROWS; if (*sel >= n) *sel = n - 1; }
    if (k & KEY_LEFT) { *sel -= ROWS; if (*sel < 0) *sel = 0; }
    if (k & KEY_R) { *sel += 100; if (*sel >= n) *sel = n - 1; }
    if (k & KEY_L) { *sel -= 100; if (*sel < 0) *sel = 0; }
    return k & (KEY_A | KEY_B | KEY_X | KEY_Y | KEY_START | KEY_SELECT);
}

static u32 wait_keys(void)
{
    while (aptMainLoop()) {
        if (g_switch_ui) return KEY_B | KEY_START;
        hidScanInput();
        u32 k = hidKeysDown();
        if (k & KEY_SELECT) { g_switch_ui = 1; return KEY_B | KEY_START; }   /* graphical interface */
        if ((k & KEY_TOUCH) && *g_help) {
            int id = touched_slot(menu_slots, NSLOTS(menu_slots));
            if (id >= 0) { apply_setting(id, 0); bottom_help(g_help); return KEY_TOUCH; }   /* callers redraw */
            k &= ~KEY_TOUCH;
        }
        if (k) return k;
        u32 h = hidKeysHeld();
        static int rep;
        if (h & (KEY_UP | KEY_DOWN)) { if (++rep > 18 && rep % 3 == 0) return h & (KEY_UP | KEY_DOWN); }
        else rep = 0;
        gspWaitForVBlank();
    }
    return KEY_START;
}

/* ------------------------------------------------------------ player glue */
static double g_dur, g_pos;
static int g_next_req;
static void checkpoint(double pos, int done)
{
    int i = hist_find(&g_show);
    if (i < 0 || strcmp(g_hist[i].ep, g_checkpoint_ep)) return;
    if (done) pos = 0;
    else if (!isfinite(pos) || pos <= 3 || (g_dur > 0 && pos >= g_dur - 15)) return;
    g_hist[i].pos = pos;
    save_positions();
    g_last_checkpoint = osGetTime();
}

static volatile int g_playing, g_woke;   /* lid opened again while the player ran */
static volatile int g_asleep;            /* lid closed while playing: the position is frozen */
static double g_sleep_pos;               /* where the picture was when the lid closed */
static volatile int g_reopen;            /* screen width changed during playback */

/* newest player log line; written by any thread, shown by the main thread */
static char g_lastlog[160];
static volatile int g_lastlog_new;

/* New 3DS: 804 MHz + L2 cache (unless nol2 exists). Old 3DS: 30% of Core 1 via APT. */
static int g_l2;
static void cpu_config(void)
{
    if (!g_n3ds) {
        Result r = APT_SetAppCpuTimeLimit(30);
        app_log("cpu: O3DS 268MHz, core1=30%% (r=%08lx)", r);
        return;
    }
    FILE *f = fopen(DIR "/nol2", "r");
    g_l2 = f == NULL;
    if (f) fclose(f);
    Result r = -1;
    if (R_SUCCEEDED(ptmSysmInit())) { r = PTMSYSM_ConfigureNew3DSCPU(g_l2 ? 3 : 1); ptmSysmExit(); }
    app_log("cpu: N3DS 804MHz, L2 %s (r=%08lx)", g_l2 ? "on" : "off", r);
}
static void cpu_hook(APT_HookType t, void *p)
{
    (void)p;
    if (t == APTHOOK_ONRESTORE || t == APTHOOK_ONWAKEUP) cpu_config();
    /* the console slept with the lid closed (the app is not runnable in sleep): Wi-Fi was off,
     * so the open connections are dead. Stop the player; play_episode reopens at the same spot. */
    /* lid closed: note where the picture is right now and stop the player, so nothing after this
     * point (late audio buffers, a clock jump at wake-up) can move the position forward */
    if (t == APTHOOK_ONSLEEP && g_playing && !g_asleep) {
        g_sleep_pos = g_pos;
        g_asleep = 1;
        vp_quit_req = 1;
        vp_net_abort = 1;
    }
    if (t == APTHOOK_ONWAKEUP && g_playing) {
        g_woke = 1;
        vp_quit_req = 1;
        vp_net_abort = 1;
    }
    if (t == APTHOOK_ONWAKEUP && g_bot_off) bottom_light(0);
}

/* after sleep the console needs a few seconds to rejoin the access point */
static int wait_wifi(int secs)
{
    for (int i = 0; i < secs * 10; i++) {
        u32 st = 0;
        if (R_SUCCEEDED(ACU_GetWifiStatus(&st)) && st) return 1;
        svcSleepThread(100000000LL);
    }
    return 0;
}

static void vp_status_cb(const char *title, const vp_state *st)
{
    int p = (int)st->pos, d = (int)st->dur;
    g_dur = st->dur;
    if ((!st->buffering || st->pos > 0) && !g_asleep && (st->pos > 0 || g_pos < 3)) {
        g_pos = st->pos;
        if (!st->buffering && st->pos > 3 &&
            osGetTime() - g_last_checkpoint > 30000) checkpoint(g_pos, 0);
    }
    if (g_bot_off) return;
    consoleSelect(&bot);
    if (g_lastlog_new) {
        g_lastlog_new = 0;
        printf("\x1b[5;1H\x1b[0J%s", g_lastlog);
    }
    consoleSelect(&setc);   /* status on the lower part, touch settings under it */
    printf("\x1b[1;1H\x1b[2K\x1b[33mframes/s  drawn %2d  new %2d  decoded %2d%s\x1b[0m",
           st->fps_drawn, st->fps_new, st->fps_dec, st->sw_dec ? "  SW" : (g_l2 ? "" : "  noL2"));
    printf("\x1b[2;1H\x1b[2K\x1b[36m%s %d:%02d", st->paused ? "PAUSED " : st->buffering ? "loading" : "playing", p / 60, p % 60);
    if (d > 0) printf("/%d:%02d", d / 60, d % 60);
    if (st->seek_to >= 0) {   /* L/R presses being added up */
        int t = (int)st->seek_to;
        printf(" \x1b[33;1m-> %d:%02d\x1b[0m\x1b[36m", t / 60, t % 60);
    }
    printf(" %dp %.0fk buf %ds\x1b[0m", st->height, st->net_kbps, (int)st->buffered);
    printf("\x1b[3;1H\x1b[2KA pause B stop </> 10s L/R 1min (sums)");
    printf("\x1b[4;1H\x1b[2KX next  START go to min  SELECT screen");
    draw_slots(play_slots, NSLOTS(play_slots));
    consoleSelect(&setc);   /* volume under the touch settings, like the subtitle size */
    printf("\x1b[11;1H\x1b[2K  %-14s%3d%%  \x1b[2mZL - / ZR +\x1b[0m", "Volume", vp_gain);
    consoleSelect(&top);
    /* The video GPU owns the top screen. Only flush the console's RGB565 buffer. */
    u16 width, height;
    u8 *fb = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &width, &height);
    GSPGPU_FlushDataCache(fb, width * height * 2);
}

/* may run on the player's network/decoder threads: file + buffer only, no console */
static void vp_log_cb(const char *l)
{
    log_put(l);
    snprintf(g_lastlog, sizeof g_lastlog, "%.118s", l);
    g_lastlog_new = 1;
}

/* ZL / ZR: "Volume 150%" in place of the subtitles for a moment */
static const char *g_vol_txt;
static u64 g_vol_until;
static const char *sub_text(double pts)
{
    if (g_vol_txt && osGetTime() < g_vol_until) return g_vol_txt;
    return g_subs_on ? subs_at(&g_subs, pts) : NULL;
}

static void vp_overlay_cb(u16 *fb, double pts)
{
    overlay_draw(fb, sub_text(pts));
}

static void vp_tick_cb(u32 k, double pts)
{
    if (k & KEY_Y) { g_subs_on = !g_subs_on; playback_config_dirty = 1; }
    if (k & (KEY_DUP | KEY_DDOWN)) {   /* subtitle size in 25 % steps */
        overlay_set_size(g_subsize + (k & KEY_DUP ? 25 : -25));
        g_subsize = overlay_size();
        playback_config_dirty = 1;
    }
    if (k & (KEY_ZL | KEY_ZR)) {   /* volume in 25 % steps, up to 4x for quiet videos */
        int v = vp_gain + (k & KEY_ZR ? 25 : -25);
        vp_gain = v < 25 ? 25 : v > 400 ? 400 : v;
        playback_config_dirty = 1;
        static char vt[2][24];   /* a new pointer each time, so the overlay redraws it */
        static int vi;
        vi ^= 1;
        snprintf(vt[vi], sizeof vt[vi], "Volume %d%%", vp_gain);
        g_vol_txt = vt[vi];
        g_vol_until = osGetTime() + 1500;
    }
    if (k & KEY_X) { g_next_req = 1; vp_quit_req = 1; }
    if (k & KEY_SELECT) apply_setting(S_SCREEN, 1);
    if (k & KEY_TOUCH) {
        int id = touched_slot(play_slots, NSLOTS(play_slots));
        if (id >= 0) apply_setting(id, 1);
        if (id == S_WIDE) { g_reopen = 1; vp_quit_req = 1; }   /* reopened at the same spot */
    }
}

static const u8 *vp_submask_cb(double pts, int *rows, int *changed)
{
    return overlay_mask(sub_text(pts), rows, changed);
}

static const vp_ui g_ui = { vp_log_cb, vp_status_cb, vp_overlay_cb, vp_tick_cb, vp_submask_cb };

static void consoles_init(void)
{
    gfxSetWide(false);   /* the 8x8 console is 400 px wide (the graphical interface may have used 800) */
    gfxSet3D(false);
    consoleInit(GFX_TOP, &top);
    consoleInit(GFX_BOTTOM, &bot);
    consoleInit(GFX_BOTTOM, &setc);
    consoleSetWindow(&bot, 1, 1, 40, SET_Y);                  /* (1-based) */
    consoleSetWindow(&setc, 1, SET_Y + 1, 40, 30 - SET_Y);
    consoleSelect(&bot);
    app_log("consoles: wide %d, top fmt %d", gfxIsWide(), gfxGetScreenFormat(GFX_TOP));
}

/* the bottom screen's head while playing */
static void play_header(const episode_t *e)
{
    consoleSelect(&bot);
    printf("\x1b[36m%.40s\x1b[0m\nEpisode %s %.30s\n", con(g_show.title), e->num, con(e->title));
    consoleSelect(&top);
}

/* graphical interface -> player: the classic status console on the bottom screen */
static void video_screens(const episode_t *e)
{
    gui_suspend();
    consoleInit(GFX_BOTTOM, &bot);
    consoleInit(GFX_BOTTOM, &setc);
    consoleSetWindow(&bot, 1, 1, 40, SET_Y);
    consoleSetWindow(&setc, 1, SET_Y + 1, 40, 30 - SET_Y);
    for (int i = 0; i < S_COUNT; i++) g_hit_row[i] = -9;
    consoleSelect(&bot);
    printf("\x1b[36;1mani3ds " VERSION "\x1b[0m  \x1b[33m%s\x1b[0m  subs \x1b[33m%s\x1b[0m  max \x1b[33m%dp\x1b[0m\n", g_mode, g_subs_on ? "on" : "off", g_maxq);
    printf("\x1b[2m---------------------------------------\x1b[0m\n");
    play_header(e);
}

/* resolve + play episode index ei; returns 0 played, 1 next requested/finished, <0 error */
int play_episode(int ei, char *msg, size_t msglen)
{
    episode_t *e = &g_eps[ei];
    char title[260], err[200];
    snprintf(title, sizeof title, "%s - Episode %s", g_show.title, e->num);
    if (!g_gui) {
        bottom_help("");
        play_header(e);
        consoleClear();
        printf("\x1b[12;1H   Fetching episode %s (%s)...\n   B is ignored until the stream opens.", e->num, g_mode);
        present();
    }

    g_subs_url[0] = 0;
    subs_free(&g_subs);
    overlay_reset();
    int old = hist_find(&g_show);
    double resume = old >= 0 && !strcmp(g_hist[old].ep, e->num) ? g_hist[old].pos : 0;
    if (resume > 3) logf_("saved position %d:%02d\n", (int)resume / 60, (int)resume % 60);
    snprintf(g_checkpoint_ep, sizeof g_checkpoint_ep, "%s", e->num);
    g_last_checkpoint = osGetTime();
    int fails = 0, drops = 0, started = 0;
    u64 startup_began = osGetTime();
    for (;;) {
        busy("finding servers");
        ani_sources_free(g_src, g_nsrc > 0 ? g_nsrc : 0);
        g_src = NULL;
        g_nsrc = 0;
        u64 source_start = osGetTime();
        g_nsrc = ani_sources(g_show.id, e->num, g_mode, &g_src, err, sizeof err);
        app_log("startup source list %lums (%d listed)", (unsigned long)(osGetTime() - source_start), g_nsrc);
        if (g_nsrc <= 0) { snprintf(msg, msglen, "Episode %s: %s", e->num, err); return -1; }
        logf_("%d servers\n", g_nsrc);
        ani_select_subtitles(g_src, g_nsrc, g_sub_lang);
        int try_maxq = g_maxq;
        for (;;) {
            if (!started && osGetTime() - startup_began > 180000) {
                snprintf(msg, msglen, "Playback startup timed out after trying %d sources", fails);
                return -1;
            }
            busy("checking streams");
            u64 pick_start = osGetTime();
            int k = ani_pick(g_src, g_nsrc, try_maxq, err, sizeof err);
            app_log("startup stream checks %lums (maxq %d, result %d)", (unsigned long)(osGetTime() - pick_start), try_maxq, k);
            if (k == -2) { logf_("checking more listed servers\n"); continue; }
            if (k < 0 && try_maxq < 480) {
                try_maxq = try_maxq < 360 ? 360 : 480;
                ani_pick_reset_rejected(g_src, g_nsrc);
                logf_("retrying sources up to %dp\n", try_maxq);
                continue;
            }
            if (k < 0) { snprintf(msg, msglen, "Episode %s: %s", e->num, err); return -1; }
            source_t *s = &g_src[k];
            if (vp_debug) {
                app_log("server %s %s/%s %dp", s->track, s->provider, s->server, s->height);
                app_log("stream %s", s->url);
                app_log("referer %s origin %s", s->referer, s->origin);
                app_log("subs %s", s->subs);
            }
            logf_("server %s/%s %dp (%s)\n", s->provider, s->server, s->height,
                  !strcmp(s->track, "ssub") ? (s->subs[0] ? "soft subs" : "no subs") : !strcmp(s->track, "sub") ? "hard subs" : "dub");
            if (strcmp(g_subs_url, s->subs)) {   /* subtitles belong to the provider */
                subs_free(&g_subs);
                overlay_reset();
                snprintf(g_subs_url, sizeof g_subs_url, "%s", s->subs);
                if (s->subs[0]) {
                    busy("loading subtitles");
                    long st = 0;
                    char *v = NULL;
                    u64 subtitle_start = osGetTime();
                    CURL *subtitle_client = curl_easy_init();
                    /* the subtitle host may only accept the Referer of another server of the same
                     * provider (bee: megaplay works, vidtube gets 403) */
                    for (int i = -1; i < g_nsrc && !(v && st == 200); i++) {
                        const source_t *h = i < 0 ? s : &g_src[i];
                        if (i >= 0 && (strcmp(h->provider, s->provider) || strcmp(h->subs, s->subs) || !strcmp(h->referer, s->referer))) continue;
                        free(v);
                        v = net_get2_final_on(subtitle_client, s->subs, h->referer, h->origin,
                                               &st, NULL, err, sizeof err, 30000L, NULL, 0);
                    }
                    if (subtitle_client) curl_easy_cleanup(subtitle_client);
                    app_log("startup subtitle fetch %lums (HTTP %ld)",
                            (unsigned long)(osGetTime() - subtitle_start), st);
                    if (v && st == 200) logf_("subtitles: %d lines\n", subs_parse(&g_subs, v));
                    else logf_("subtitles failed (%ld %s)\n", st, v ? "" : err);
                    free(v);
                }
            }
            history_update(&g_show, e->num);
            busy(resume > 0 ? "reopening video" : "opening video");

            g_dur = 0;
            g_pos = resume;
            g_next_req = 0;
            g_woke = 0;
            g_asleep = 0;
            g_reopen = 0;
            vp_wide = g_is_2ds ? 0 : g_wide;
            vp_set_ui(&g_ui);
            vp_max_h = try_maxq;
            vp_master_text = s->master;
            vp_master_url = s->final_url[0] ? s->final_url : s->url;
            snprintf(vp_origin, sizeof vp_origin, "%s", s->origin);
            vp_start_at = resume;
            char perr[160];
            if (g_gui) video_screens(e);
            g_playing = 1;
            int r = vp_play(s->url, s->referer, title, perr, sizeof perr);
            g_playing = 0;
            if (playback_config_dirty) {
                playback_config_dirty = 0;
                save_config();
            }
            if (g_pos > resume + 3) started = 1;
            checkpoint(g_pos, 0);
            vp_start_at = 0;
            vp_master_text = vp_master_url = NULL;
            if (aptShouldClose()) return 0;
            if (g_gui) gui_resume();
            else consoleInit(GFX_TOP, &top);  /* the player owned the top screen */
            if (g_asleep) { g_woke = 1; g_pos = g_sleep_pos; }   /* stopped for sleep: continue where the lid closed */
            if (g_reopen && !g_woke) {
                resume = g_pos > 1 ? g_pos - 1 : 0;
                logf_("screen %d px, continuing at %d:%02d\n", g_wide ? 800 : 400, (int)resume / 60, (int)resume % 60);
                continue;
            }
            if (g_woke) {
                g_woke = 0;
                g_asleep = 0;
                resume = g_pos > 3 ? g_pos - 2 : 0;
                if (g_gui) {
                    static char wb[80];
                    snprintf(wb, sizeof wb, "Welcome back - continuing at %d:%02d (waiting for Wi-Fi)", (int)resume / 60, (int)resume % 60);
                    busy(wb);
                } else {
                    consoleClear();
                    printf("\x1b[12;1H   Welcome back - continuing at %d:%02d\n   (waiting for Wi-Fi)", (int)resume / 60, (int)resume % 60);
                    present();
                }
                logf_("woke up, continuing at %d:%02d\n", (int)resume / 60, (int)resume % 60);
                if (!wait_wifi(30)) { snprintf(msg, msglen, "No Wi-Fi after sleep (stopped at %d:%02d)", (int)resume / 60, (int)resume % 60); return -1; }
                break;   /* fresh server links: the old ones may have expired while asleep */
            }
            if (r < 0 && g_dur > 0 && g_pos > g_dur - 15) r = 0;   /* broke off in the end credits: count as played */
            if (r < 0 && !strncmp(perr, "stream ended early", 18) && ++drops <= 3) {
                /* the connection broke off for longer than the player waits: same server again,
                 * at the same spot, once Wi-Fi is there */
                resume = g_pos > 3 ? g_pos - 2 : 0;
                logf_("%s - reconnecting at %d:%02d\n", perr, (int)resume / 60, (int)resume % 60);
                busy("connection lost - waiting for Wi-Fi");
                if (!wait_wifi(60)) { snprintf(msg, msglen, "No Wi-Fi (stopped at %d:%02d)", (int)resume / 60, (int)resume % 60); return -1; }
                continue;
            }
            if (r < 0) {
                logf_("\x1b[31m%s\x1b[0m\n", perr);
                if (g_pos > 10) resume = g_pos - 2;   /* it played for a while: continue on another server */
                s->height = -3;
                if (++fails < g_nsrc && fails < 10 &&
                    (started || osGetTime() - startup_began < 180000)) continue;
                snprintf(msg, msglen, "Playback failed: %s", perr);
                return -1;
            }
            if (g_next_req || (g_dur > 0 && g_pos >= g_dur - 15)) checkpoint(0, 1);
            snprintf(msg, msglen, "Played episode %s", e->num);
            return g_next_req ? 1 : 0;
        }
    }
}

/* back in a menu after playing: the bottom screen is only off while a video plays */
static void bottom_on(void)
{
    if (g_bot_off) { g_bot_off = 0; bottom_light(1); }
}

/* ani-cli's post-episode menu */
static void episode_session(int ei)
{
    char msg[256];
    for (;;) {
        int r = play_episode(ei, msg, sizeof msg);
        if (aptShouldClose()) return;
        if (r == 1 && ei + 1 < g_neps) { ei++; continue; }   /* X during playback: straight to next */
        bottom_on();
        static const char *opts[] = { "next", "replay", "previous", "select episode", "back to search" };
        int sel = (r < 0 || ei + 1 >= g_neps) ? 1 : 0;
        for (;;) {
            consoleSelect(&top);
            consoleClear();
            char t[51];
            fit(t, con(g_show.title), 50);
            printf("\x1b[1;1H\x1b[36;1m%s\x1b[0m\n", t);
            printf("Episode %s of %d  (%s)\n\n", g_eps[ei].num, g_neps, g_mode);
            printf("%s%s\x1b[0m\n\n", r < 0 ? "\x1b[31m" : "\x1b[32m", msg);
            for (int i = 0; i < 5; i++) {
                int dis = (i == 0 && ei + 1 >= g_neps) || (i == 2 && ei == 0);
                printf("  %s%s %s\x1b[0m\n", i == sel ? "\x1b[30;47m>" : " ", dis ? "\x1b[2m" : "", opts[i]);
            }
            present();
            bottom_help("Up/Down choose, A ok, B episode list\n");
            u32 k = wait_keys();
            if (k & KEY_DOWN) sel = (sel + 1) % 5;
            if (k & KEY_UP) sel = (sel + 4) % 5;
            if (k & (KEY_B | KEY_START)) return;
            if (k & KEY_A) {
                if (sel == 0 && ei + 1 < g_neps) { ei++; break; }
                if (sel == 1) break;
                if (sel == 2 && ei > 0) { ei--; break; }
                if (sel == 3) return;
                if (sel == 4) { g_neps = -1; return; }   /* signals "leave the show" */
            }
        }
    }
}

/* ------------------------------------------------------------ screens */
static void ep_row(int i, char *out, int w)
{
    char t[64];
    fit(t, con(g_eps[i].title), w - 8);
    snprintf(out, w + 1, "%5s  %s", g_eps[i].num, t);
}

/* like ani-cli's history: find the show's current miruro id by searching its title for the AniList id */
static int resolve_anilist(anime_t *a, char *err, size_t errlen)
{
    anime_t *r;
    busy("finding the show again");
    int n = ani_search(a->title, &r, err, errlen);
    for (int i = 0; i < n; i++)
        if (!strcmp(r[i].al, a->al)) { *a = r[i]; free(r); return 0; }
    if (n > 0) { free(r); snprintf(err, errlen, "not found again by its title"); }
    return -1;
}

static void show_screen(const anime_t *a)
{
    g_show = *a;
    char err[200];
    busy("loading episodes");
    free(g_eps); g_eps = NULL;
    g_neps = g_show.id[0] ? ani_episodes(g_show.id, &g_eps, err, sizeof err) : -1;
    if (g_neps <= 0 && g_show.al[0] && !resolve_anilist(&g_show, err, sizeof err)) {
        busy("loading episodes");
        g_neps = ani_episodes(g_show.id, &g_eps, err, sizeof err);
    }
    if (g_neps <= 0) {
        bottom_help("");
        logf_("\x1b[31m%s: %s\x1b[0m\n", con(g_show.title), err);
        present();
        return;
    }
    /* start on the episode after the last one watched */
    int sel = 0;
    const char *last = history_ep(&g_show);
    if (last) for (int i = 0; i < g_neps; i++) if (!strcmp(g_eps[i].num, last)) { sel = i + 1 < g_neps ? i + 1 : i; break; }
    for (;;) {
        char title[260];
        snprintf(title, sizeof title, "%s  (%d eps)", g_show.title, g_neps);
        draw_list(title, g_neps, sel, ep_row, last ? "\x1b[2mcursor starts after your last watched episode\x1b[0m" : NULL);
        bottom_help("A play   B back\nUp/Down move, Left/Right page\nL/R jump 100 episodes\n");
        u32 k = list_nav(&sel, g_neps, wait_keys());
        if (k & (KEY_B | KEY_START)) return;
        if (k & KEY_A) {
            episode_session(sel);
            if (g_neps < 0) return;
            last = history_ep(&g_show);
            if (last) for (int i = 0; i < g_neps; i++) if (!strcmp(g_eps[i].num, last)) { sel = i; break; }
        }
    }
}

static void res_row(int i, char *out, int w)
{
    if (i >= g_nres) { snprintf(out, w + 1, "%-*s", w, "   ... more results"); return; }   /* the "load more" row */
    char t[64], info[24];
    if (g_res[i].dub) snprintf(info, sizeof info, "%d/%d", g_res[i].sub, g_res[i].dub);
    else snprintf(info, sizeof info, "%d", g_res[i].sub);
    char ty[8];
    snprintf(ty, sizeof ty, "%.5s", g_res[i].type);
    char *sp = strchr(ty, ' ');
    if (sp) *sp = 0;
    int tw = w - 15;
    fit(t, con(g_res[i].title), tw);
    snprintf(out, w + 1, "%-*s %-5s %8s", tw, t, ty, info);
}

static int ask_query(void)
{
    SwkbdState kb;
    char buf[256];
    swkbdInit(&kb, SWKBD_TYPE_WESTERN, 2, sizeof buf - 1);
    swkbdSetHintText(&kb, "Search anime");
    swkbdSetInitialText(&kb, g_query);
    swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    if (swkbdInputText(&kb, buf, sizeof buf) != SWKBD_BUTTON_CONFIRM || !buf[0]) return 0;
    snprintf(g_query, sizeof g_query, "%s", buf);
    return 1;
}

/* the site's next page of results (24 each), added to the list; 0 = nothing new */
static int search_more(void)
{
    char err[200], next[512];
    anime_t *r;
    busy("loading more results");
    int n = ani_search_page(g_query, g_res_next, &r, next, sizeof next, err, sizeof err);
    if (n <= 0) { logf_("\x1b[31mmore results: %s\x1b[0m\n", err); return 0; }
    anime_t *nv = realloc(g_res, (g_nres + n) * sizeof *g_res);
    if (!nv) { free(r); g_res_next[0] = 0; return 0; }
    g_res = nv;
    int add = 0;
    for (int i = 0; i < n; i++) {
        int dup = 0;
        for (int k = 0; k < g_nres + add && !dup; k++) dup = !strcmp(g_res[k].id, r[i].id);
        if (!dup) g_res[g_nres + add++] = r[i];
    }
    free(r);
    g_nres += add;
    snprintf(g_res_next, sizeof g_res_next, "%s", add ? next : "");
    return add;
}

static void search_screen(void)
{
    if (!ask_query()) return;
    char err[200];
    busy("searching");
    free(g_res); g_res = NULL;
    g_nres = ani_search_page(g_query, NULL, &g_res, g_res_next, sizeof g_res_next, err, sizeof err);
    if (g_nres <= 0) { bottom_help(""); logf_("\x1b[31m'%s': %s\x1b[0m\n", con(g_query), err); return; }
    int sel = 0;
    for (;;) {
        char title[300];
        int rows = g_nres + (g_res_next[0] ? 1 : 0);   /* last row: more results, like the site's endless list */
        snprintf(title, sizeof title, "Results for \"%s\"", g_query);
        draw_list(title, rows, sel, res_row, "\x1b[2mnumbers: episodes sub/dub\x1b[0m");
        bottom_help("A open   B back   X new search\n");
        u32 raw = wait_keys();
        u32 k = list_nav(&sel, rows, raw);
        if (sel == g_nres && g_res_next[0] && ((raw & (KEY_DOWN | KEY_RIGHT | KEY_R)) || (k & KEY_A))) {
            search_more();   /* moved down onto the last row, or A on it: load the next page */
            if (sel >= g_nres) sel = g_nres - 1;
            continue;
        }
        if (sel >= g_nres && (k & KEY_A)) continue;
        if (k & (KEY_B | KEY_START)) return;
        if (k & KEY_X) { search_screen(); return; }
        if (k & KEY_A) {
            show_screen(&g_res[sel]);
            if (g_neps < 0) return;
        }
    }
}

static void hist_row(int i, char *out, int w)
{
    char t[64];
    fit(t, con(g_hist[i].title), w - 10);
    snprintf(out, w + 1, "%-*s  ep %s", w - 10, t, g_hist[i].ep);
}

/* a 0.1.x entry keeps a hianime slug: find the show on miruro by its title (asking when it is
 * not an exact match), then rewrite the entry with the new key and keep the episode */
static void legacy_open(int hi)
{
    hist_t old = g_hist[hi];
    char err[200];
    busy("finding the show on the new site");
    free(g_res); g_res = NULL;
    g_nres = ani_search(old.title, &g_res, err, sizeof err);
    if (g_nres <= 0) { bottom_help(""); logf_("\x1b[31m'%s': %s\x1b[0m\nY removes the entry\n", con(old.title), err); return; }
    int pick = -1;
    for (int i = 0; i < g_nres && pick < 0; i++) if (!strcasecmp(g_res[i].title, old.title)) pick = i;
    if (pick < 0) {
        int sel = 0;
        for (;;) {
            char title[300];
            snprintf(title, sizeof title, "Which one is \"%s\"?", old.title);
            draw_list(title, g_nres, sel, res_row, "\x1b[2mold history entry: pick the show once\x1b[0m");
            bottom_help("A this one   B back\n");
            u32 k = list_nav(&sel, g_nres, wait_keys());
            if (k & (KEY_B | KEY_START)) return;
            if (k & KEY_A) { pick = sel; break; }
        }
    }
    anime_t a = g_res[pick];
    int dup = hist_find(&a);
    if (dup >= 0 && dup != hi) {   /* already watched with 0.2: drop the old entry */
        memmove(&g_hist[hi], &g_hist[hi + 1], (g_nhist - hi - 1) * sizeof g_hist[0]);
        g_nhist--;
    } else {
        make_key(&a, g_hist[hi].key, sizeof g_hist[hi].key);
        snprintf(g_hist[hi].title, sizeof g_hist[hi].title, "%s", a.title);
    }
    save_history();
    show_screen(&a);
}

/* 0 = leave the app, 1 = switch to the graphical interface */
static int home(void)
{
    int sel = 0;
    for (;;) {
        if (g_switch_ui) { g_switch_ui = 0; g_ui_text = 0; save_config(); return 1; }
        load_history();
        if (sel >= g_nhist) sel = g_nhist ? g_nhist - 1 : 0;
        if (g_nhist) draw_list("ani3ds - continue watching", g_nhist, sel, hist_row, NULL);
        else {
            consoleSelect(&top);
            consoleClear();
            printf("\x1b[1;1H\x1b[36;1mani3ds " VERSION "\x1b[0m  - ani-cli for the 3DS\n\n");
            printf("Nothing watched yet.\n\nPress \x1b[33mX\x1b[0m to search for an anime.\n");
            present();
        }
        bottom_help(g_nhist ? "A continue   X search\nY remove from history\nSTART exit\nSELECT graphical interface\nSettings: tap below\n"
                            : "X search\nSTART exit\nSELECT graphical interface\nSettings: tap below\n");
        u32 raw = wait_keys();
        if (g_switch_ui) continue;
        u32 k = list_nav(&sel, g_nhist, raw & ~(KEY_L | KEY_R));
        if (!g_nhist) k = raw;
        if (k & KEY_START) return 0;
        if (k & KEY_X) search_screen();
        if ((k & KEY_Y) && g_nhist) {
            memmove(&g_hist[sel], &g_hist[sel + 1], (g_nhist - sel - 1) * sizeof g_hist[0]);
            g_nhist--;
            save_history();
        }
        if ((k & KEY_A) && g_nhist) {
            anime_t a;
            memset(&a, 0, sizeof a);
            snprintf(a.title, sizeof a.title, "%s", g_hist[sel].title);
            if (parse_key(g_hist[sel].key, &a)) show_screen(&a);
            else legacy_open(sel);
            sel = 0;
        }
    }
}

int tls_check_run(void);

int main(int argc, char **argv)
{
    gfxInitDefault();
    LightEvent_Init(&backlight_request, RESET_ONESHOT);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    backlight_thread = threadCreate(backlight_worker, NULL, 16 * 1024,
                                   prio < 0x3f ? prio + 1 : prio, -2, false);
    LightLock_Init(&g_loglock);
    consoles_init();
    mkdir("sdmc:/3ds", 0777);
    mkdir(DIR, 0777);
    romfsInit();
    {
        bool n3ds = false;
        APT_CheckNew3DS(&n3ds);
        g_n3ds = n3ds ? 1 : 0;
        u8 model = 0;
        if (R_SUCCEEDED(cfguInit())) {
            if (R_SUCCEEDED(CFGU_GetSystemModel(&model)) &&
                (model == CFG_MODEL_2DS || model == CFG_MODEL_N2DSXL))
                g_is_2ds = 1;
            cfguExit();
        }
        g_maxq = g_n3ds ? 480 : 360;
        g_wide = (g_n3ds && !g_is_2ds) ? 1 : 0;
        gx_set_allow_wide(!g_is_2ds);
    }
    load_config();
    static aptHookCookie cpu_cookie;
    cpu_config();
    aptHook(&cpu_cookie, cpu_hook, NULL);
    net_log = logf_;

    consoleSelect(&bot);
    printf("ani3ds starting...\n");
    printf("mode: %s%s\n", g_n3ds ? "New 3DS (MVD)" : "Old 3DS (SW+Y2R)", g_is_2ds ? " [2DS]" : "");
    u32 *socbuf = memalign(0x1000, SOC_SIZE);
    Result rc = socbuf ? socInit(socbuf, SOC_SIZE) : -1;
    if (R_FAILED(rc)) printf("\x1b[31msocInit failed: %08lx\x1b[0m\n", (unsigned long)rc);
    {   /* TLS randomness: the portlib's mbedtls_hardware_poll takes it from ssl:C (and does not
         * check errors), so that service must be open before the first https request */
        Result sr = sslcInit(0);
        u8 rb[16] = { 0 };
        Result gr = R_SUCCEEDED(sr) ? sslcGenerateRandomData(rb, sizeof rb) : -1;
        int nz = 0;
        for (int i = 0; i < 16; i++) nz |= rb[i];
        app_log("ssl:C %08lx, random %08lx %s", (unsigned long)sr, (unsigned long)gr, nz ? "ok" : "EMPTY");
        if (R_FAILED(sr) || R_FAILED(gr) || !nz) printf("\x1b[31mno secure random numbers (ssl:C)\x1b[0m\n");
    }
    acInit();                    /* Wi-Fi status, to wait for the access point after sleep */
    ptmuInit();                  /* lid state: the player pauses while it is closed */
    aptSetSleepAllowed(true);    /* closing the lid sleeps; playback continues when it opens */
    u64 t0 = osGetTime();
    if (net_init("romfs:/ca-bundle")) printf("\x1b[31mnetwork init failed\x1b[0m\n");
    printf("ready (%.1fs)\n", (osGetTime() - t0) / 1000.0);
    int checked = tls_check_run();

    while (!checked && !aptShouldClose()) {   /* the graphical or the classic interface, switchable in either */
        int sw;
        if (g_ui_text) { consoles_init(); sw = home(); }
        else sw = gui_run();
        if (!sw) break;
    }
    app_log("exit: interface left");
    int busy_threads = gui_stop();
    positions_shutdown();
    if (busy_threads) {
        /* A timed-out UI/image worker may still be using curl, SOC or the
         * logging file. Never tear those services down beneath it. */
        svcExitProcess();
        for (;;) svcSleepThread(1000000000LL);
    }

    subs_free(&g_subs);
    free(g_res); free(g_eps); ani_sources_free(g_src, g_nsrc > 0 ? g_nsrc : 0);
    app_log("exit: net");
    net_exit();
    app_log("exit: ac");
    acExit();
    ptmuExit();
    sslcExit();
    aptUnhook(&cpu_cookie);
    if (backlight_thread) {
        __atomic_store_n(&backlight_on, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&backlight_stop, 1, __ATOMIC_RELEASE);
        LightEvent_Signal(&backlight_request);
        if (threadJoin(backlight_thread, 2000000000ULL) != 0) {
            svcExitProcess();
            for (;;) svcSleepThread(1000000000LL);
        }
        threadFree(backlight_thread);
    } else if (g_bot_off) bottom_light(1);
    app_log("exit: soc, gfx");
    socExit();
    free(socbuf);
    romfsExit();
    gfxExit();
    app_log("exit: graphics released");
    app_set_logging(0);
    return 0;
}
