#ifndef THREAD_CFG_H
#define THREAD_CFG_H
/* Deterministic thread core affinity and priority policy for Old 3DS vs New 3DS.
 *
 * On 3DS Horizon OS, lower priority values mean higher scheduling priority
 * (userland range 0x18..0x3f; main thread normally runs at 0x30).
 *
 * On Old 3DS, APT_SetAppCpuTimeLimit(30) grants 30% of Core 1. Offloading
 * network I/O, HLS demuxing, and menu image/scrape workers to Core 1 frees
 * Core 0 for software H.264 decoding and 60fps UI/display rendering, while
 * keeping audio highest-priority on Core 1 so sound never glitches.
 * Every Core 1 / Core 2 assignment provides Core -2 as a fallback. */

#include <stdint.h>

#define ANI_THREAD_PRIO_MIN 0x18
#define ANI_THREAD_PRIO_MAX 0x3f

typedef enum {
    ANI_THREAD_AUDIO = 0,
    ANI_THREAD_DECODER,
    ANI_THREAD_READER,
    ANI_THREAD_NET,
    ANI_THREAD_IMG,
    ANI_THREAD_JOB
} ani_thread_role;

typedef struct {
    int core;
    int fallback_core;
    int32_t prio;
    int32_t fallback_prio;
} ani_thread_cfg;

static inline int32_t ani_clamp_thread_prio(int32_t prio)
{
    if (prio < ANI_THREAD_PRIO_MIN) return ANI_THREAD_PRIO_MIN;
    if (prio > ANI_THREAD_PRIO_MAX) return ANI_THREAD_PRIO_MAX;
    return prio;
}

static inline ani_thread_cfg ani_thread_config(ani_thread_role role, int n3ds,
                                               int sw_dec, int32_t main_prio)
{
    ani_thread_cfg cfg;
    cfg.core = -2;
    cfg.fallback_core = -2;
    cfg.prio = ani_clamp_thread_prio(main_prio);
    cfg.fallback_prio = cfg.prio;

    switch (role) {
    case ANI_THREAD_AUDIO:
        cfg.core = n3ds ? 2 : 1;
        cfg.prio = ani_clamp_thread_prio(main_prio - (n3ds ? 2 : 1));
        cfg.fallback_prio = cfg.prio;
        break;
    case ANI_THREAD_DECODER:
        if (n3ds) {
            cfg.core = 2;
            cfg.prio = ani_clamp_thread_prio(main_prio - 1);
            cfg.fallback_prio = ani_clamp_thread_prio(sw_dec ? main_prio + 1 : main_prio - 1);
        } else {
            cfg.core = -2;
            cfg.prio = ani_clamp_thread_prio(main_prio + 1);
            cfg.fallback_prio = cfg.prio;
        }
        break;
    case ANI_THREAD_READER:
        cfg.core = n3ds ? -2 : 1;
        cfg.prio = ani_clamp_thread_prio(main_prio + 1);
        cfg.fallback_prio = cfg.prio;
        break;
    case ANI_THREAD_NET:
        cfg.core = n3ds ? -2 : 1;
        cfg.prio = ani_clamp_thread_prio(main_prio + (n3ds ? 1 : 2));
        cfg.fallback_prio = cfg.prio;
        break;
    case ANI_THREAD_IMG:
    case ANI_THREAD_JOB:
        cfg.core = n3ds ? 2 : 1;
        cfg.prio = ani_clamp_thread_prio(main_prio + (n3ds ? 1 : 2));
        cfg.fallback_prio = cfg.prio;
        break;
    }

    return cfg;
}
#endif
