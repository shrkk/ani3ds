#include <assert.h>
#include <stdio.h>
#include "../src/thread_cfg.h"

static void test_o3ds_layout(void)
{
    const int32_t main_prio = 0x30;
    ani_thread_cfg aud = ani_thread_config(ANI_THREAD_AUDIO, 0, 1, main_prio);
    ani_thread_cfg dec = ani_thread_config(ANI_THREAD_DECODER, 0, 1, main_prio);
    ani_thread_cfg rdr = ani_thread_config(ANI_THREAD_READER, 0, 1, main_prio);
    ani_thread_cfg net = ani_thread_config(ANI_THREAD_NET, 0, 1, main_prio);
    ani_thread_cfg img = ani_thread_config(ANI_THREAD_IMG, 0, 0, main_prio);
    ani_thread_cfg job = ani_thread_config(ANI_THREAD_JOB, 0, 0, main_prio);

    /* Core assignments: audio/reader/net/img/job on Core 1 with Core -2 fallback;
     * SW video decoder stays on Core 0 (-2). */
    assert(aud.core == 1 && aud.fallback_core == -2);
    assert(dec.core == -2 && dec.fallback_core == -2);
    assert(rdr.core == 1 && rdr.fallback_core == -2);
    assert(net.core == 1 && net.fallback_core == -2);
    assert(img.core == 1 && img.fallback_core == -2);
    assert(job.core == 1 && job.fallback_core == -2);

    /* Priority values and ordering: lower numeric value = higher priority. */
    assert(aud.prio == main_prio - 1 && aud.fallback_prio == aud.prio);
    assert(dec.prio == main_prio + 1);
    assert(rdr.prio == main_prio + 1 && rdr.fallback_prio == rdr.prio);
    assert(net.prio == main_prio + 2 && net.fallback_prio == net.prio);
    assert(img.prio == main_prio + 2 && img.fallback_prio == img.prio);
    assert(job.prio == main_prio + 2 && job.fallback_prio == job.prio);

    assert(aud.prio < main_prio && main_prio <= rdr.prio && rdr.prio < net.prio);
    assert(aud.prio < img.prio && aud.prio < job.prio);
    assert(main_prio < dec.prio);
}

static void test_n3ds_preserved(void)
{
    const int32_t main_prio = 0x30;
    ani_thread_cfg aud = ani_thread_config(ANI_THREAD_AUDIO, 1, 0, main_prio);
    ani_thread_cfg dec_hw = ani_thread_config(ANI_THREAD_DECODER, 1, 0, main_prio);
    ani_thread_cfg dec_sw = ani_thread_config(ANI_THREAD_DECODER, 1, 1, main_prio);
    ani_thread_cfg rdr = ani_thread_config(ANI_THREAD_READER, 1, 0, main_prio);
    ani_thread_cfg net = ani_thread_config(ANI_THREAD_NET, 1, 0, main_prio);
    ani_thread_cfg img = ani_thread_config(ANI_THREAD_IMG, 1, 0, main_prio);
    ani_thread_cfg job = ani_thread_config(ANI_THREAD_JOB, 1, 0, main_prio);

    /* New 3DS core affinity unchanged: Core 2 for aud/dec/img/job, -2 for reader/net. */
    assert(aud.core == 2 && aud.fallback_core == -2);
    assert(dec_hw.core == 2 && dec_hw.fallback_core == -2);
    assert(dec_sw.core == 2 && dec_sw.fallback_core == -2);
    assert(rdr.core == -2 && rdr.fallback_core == -2);
    assert(net.core == -2 && net.fallback_core == -2);
    assert(img.core == 2 && img.fallback_core == -2);
    assert(job.core == 2 && job.fallback_core == -2);

    /* New 3DS priorities unchanged, including SW fallback lowering decoder priority. */
    assert(aud.prio == main_prio - 2 && aud.fallback_prio == aud.prio);
    assert(dec_hw.prio == main_prio - 1 && dec_hw.fallback_prio == main_prio - 1);
    assert(dec_sw.prio == main_prio - 1 && dec_sw.fallback_prio == main_prio + 1);
    assert(rdr.prio == main_prio + 1);
    assert(net.prio == main_prio + 1);
    assert(img.prio == main_prio + 1);
    assert(job.prio == main_prio + 1);
    assert(aud.prio < dec_hw.prio && dec_hw.prio < main_prio);
    assert(main_prio < rdr.prio && rdr.prio == net.prio);
}

static void test_prio_bounds_and_fallbacks(void)
{
    const ani_thread_role roles[] = {
        ANI_THREAD_AUDIO, ANI_THREAD_DECODER, ANI_THREAD_READER,
        ANI_THREAD_NET, ANI_THREAD_IMG, ANI_THREAD_JOB
    };
    const int32_t test_prios[] = {
        0x00, ANI_THREAD_PRIO_MIN, 0x28, 0x30, 0x3d, 0x3e, ANI_THREAD_PRIO_MAX, 0x7f
    };

    for (size_t p = 0; p < sizeof(test_prios) / sizeof(test_prios[0]); p++) {
        int32_t mp = test_prios[p];
        for (int n3ds = 0; n3ds <= 1; n3ds++) {
            for (size_t r = 0; r < sizeof(roles) / sizeof(roles[0]); r++) {
                ani_thread_cfg c = ani_thread_config(roles[r], n3ds, 1, mp);
                assert(c.prio >= ANI_THREAD_PRIO_MIN && c.prio <= ANI_THREAD_PRIO_MAX);
                assert(c.fallback_prio >= ANI_THREAD_PRIO_MIN && c.fallback_prio <= ANI_THREAD_PRIO_MAX);
                if (c.core != -2) assert(c.fallback_core == -2);
            }
        }
        if (mp >= ANI_THREAD_PRIO_MIN + 1 && mp <= ANI_THREAD_PRIO_MAX - 2) {
            ani_thread_cfg aud = ani_thread_config(ANI_THREAD_AUDIO, 0, 1, mp);
            ani_thread_cfg rdr = ani_thread_config(ANI_THREAD_READER, 0, 1, mp);
            ani_thread_cfg net = ani_thread_config(ANI_THREAD_NET, 0, 1, mp);
            assert(aud.prio < mp && mp <= rdr.prio && rdr.prio < net.prio);
        }
    }
}

int main(void)
{
    test_o3ds_layout();
    test_n3ds_preserved();
    test_prio_bounds_and_fallbacks();
    printf("thread_cfg Old 3DS Core 1 & New 3DS affinity/priority: PASS\n");
    return 0;
}
