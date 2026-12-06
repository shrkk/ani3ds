#ifndef HEAP_CONFIG_H
#define HEAP_CONFIG_H
/* Heap split rules for 3DS application memory:
 * On Old 3DS (SystemMode 64MB, maxCommit <= 80 MiB), libctru's default split caps
 * the app heap at 24 MiB and gives 32 MiB to the linear heap, starving FFmpeg's
 * software H.264 decoder, curl/mbedTLS, and read-ahead queues. Cap linear memory
 * to 14 MiB (or 1/3 of remaining RAM) on Old 3DS so ~40+ MiB goes to app heap. */
#include <stdint.h>

#define HEAP_OLD3DS_MAX_COMMIT  (80u << 20)
#define HEAP_OLD3DS_LINEAR_CAP  (14u << 20)
#define HEAP_NEW3DS_APP_CAP     (24u << 20)
#define HEAP_NEW3DS_LINEAR_CAP  (32u << 20)
#define HEAP_AREA_LIMIT         (96u << 20)

static inline void compute_3ds_heaps(uint32_t max_commit, uint32_t remaining,
                                     uint32_t *app_heap, uint32_t *linear_heap)
{
    uint32_t rem = remaining & ~0xFFFu;
    uint32_t app = 0, lin = 0;

    if (max_commit <= HEAP_OLD3DS_MAX_COMMIT) {
        lin = rem / 3u;
        if (lin > HEAP_OLD3DS_LINEAR_CAP) lin = HEAP_OLD3DS_LINEAR_CAP;
        lin &= ~0xFFFu;
        app = rem - lin;
    } else {
        lin = (rem / 2u) & ~0xFFFu;
        app = rem - lin;
        if (app > HEAP_NEW3DS_APP_CAP) {
            app = HEAP_NEW3DS_APP_CAP;
            lin = rem - app;
            if (lin > HEAP_NEW3DS_LINEAR_CAP) {
                lin = HEAP_NEW3DS_LINEAR_CAP;
                app = rem - lin;
            }
        }
    }

    if (app > HEAP_AREA_LIMIT) {
        lin += app - HEAP_AREA_LIMIT;
        app = HEAP_AREA_LIMIT;
    }

    *app_heap = app;
    *linear_heap = lin;
}
#endif
