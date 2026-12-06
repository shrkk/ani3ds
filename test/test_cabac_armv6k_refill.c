#include <assert.h>
#include <stdint.h>
#include <string.h>

/* Verify the ARMv6K get_cabac_inline_arm refill/renorm arithmetic against
 * FFmpeg's C reference (libavcodec/cabac_functions.h) using 32-bit unsigned
 * modular register semantics matching ARM machine instructions. */

static uint8_t norm_shift[512];
static uint8_t lps_range[512];
static uint8_t mlps_state[256];

static void init_tables(void)
{
    for (int i = 0; i < 512; i++) {
        int v = i;
        int shift = 0;
        if (v == 0) {
            shift = 7;
        } else {
            while (v < 256) {
                v <<= 1;
                shift++;
            }
        }
        norm_shift[i] = (uint8_t)shift;
    }
    for (int q = 0; q < 4; q++) {
        for (int s = 0; s < 128; s++) {
            /* Deterministic synthetic LPS range in [2, 240] matching H.264 bounds. */
            int r = 2 + (((q * 37 + (s >> 1) * 3) % 120) << 1);
            lps_range[q * 128 + s] = (uint8_t)r;
        }
    }
    for (int i = 0; i < 256; i++) {
        mlps_state[i] = (uint8_t)((i * 7 + 13) & 127);
    }
}

static int ctz32(uint32_t x)
{
    int n = 0;
    assert(x != 0);
    while ((x & 1u) == 0u) {
        x >>= 1;
        n++;
    }
    return n;
}

typedef struct {
    uint32_t low;
    uint32_t range;
    const uint8_t *bytestream;
    const uint8_t *bytestream_end;
} CabacSim;

static void refill2_c(CabacSim *c)
{
    int i = ctz32(c->low) - 16;
    uint32_t x = (uint32_t)(-0xFFFF);
    x += ((uint32_t)c->bytestream[0] << 9) + ((uint32_t)c->bytestream[1] << 1);
    c->low += x << i;
    if (c->bytestream < c->bytestream_end)
        c->bytestream += 2;
}

static void refill2_armv6k(CabacSim *c)
{
    uint32_t low = c->low;
    const uint8_t *r_c = c->bytestream;
    const uint8_t *r_b = c->bytestream_end;
    /* ldrh tmp, [r_c] on little-endian ARM */
    uint32_t tmp = (uint32_t)r_c[0] | ((uint32_t)r_c[1] << 8);
    if (r_c < r_b)
        c->bytestream = r_c + 2;

    uint32_t rc_idx = (low ^ (low - 1u)) >> 15;
    /* rev tmp, tmp; lsr tmp, tmp, #15 */
    tmp = ((tmp & 0x00FFu) << 24) | ((tmp & 0xFF00u) << 8);
    tmp >>= 15;

    uint32_t shift_tab = norm_shift[rc_idx];
    /* ARMv6K replacement for movw r_b, #0xFFFF; sub tmp, tmp, r_b */
    tmp -= 0x10000u;
    tmp += 1u;

    uint32_t movw_tmp = (((uint32_t)r_c[0] << 9) | ((uint32_t)r_c[1] << 1)) - 0xFFFFu;
    assert(tmp == movw_tmp);

    uint32_t i = 7u - shift_tab;
    low += tmp << i;
    c->low = low;
}

static int get_cabac_c(CabacSim *c, uint8_t *state)
{
    uint32_t s = *state;
    uint32_t range_lps = lps_range[2u * (c->range & 0xC0u) + s];
    c->range -= range_lps;
    uint32_t lps_mask = (uint32_t)((int32_t)((c->range << 17) - c->low) >> 31);
    c->low -= (c->range << 17) & lps_mask;
    c->range += (range_lps - c->range) & lps_mask;

    s ^= lps_mask;
    *state = mlps_state[128 + (int32_t)s];
    int bit = (int)(s & 1u);

    uint32_t ns = norm_shift[c->range];
    c->range <<= ns;
    c->low <<= ns;
    if (!(c->low & 0xFFFFu))
        refill2_c(c);
    return bit;
}

static int get_cabac_armv6k(CabacSim *c, uint8_t *state)
{
    uint32_t bit = *state;
    uint32_t range = c->range;
    uint32_t low = c->low;
    uint32_t tmp = range;

    range = lps_range[((range & 0xC0u) << 1) + bit];
    uint32_t r_c = tmp - range;
    tmp = r_c << 17;
    /* cmp tmp, low: gt => tmp > low (in valid CABAC domain both < 2^31);
     * cc (unsigned <) => tmp < low */
    if ((int32_t)tmp > (int32_t)low)
        range = r_c;
    if (tmp < low) {
        bit = ~bit;
        low -= tmp;
    }
    tmp = norm_shift[range];
    /* Two's complement indexing into mlps_state + 128 */
    *state = mlps_state[(uint32_t)(128 + (int32_t)bit)];
    low <<= tmp;
    range <<= tmp;

    if ((low & 0xFFFFu) != 0u) {
        c->low = low;
        c->range = range;
        return (int)(bit & 1u);
    }

    c->low = low;
    c->range = range;
    refill2_armv6k(c);
    return (int)(bit & 1u);
}

int main(void)
{
    init_tables();

    const uint8_t pairs[][2] = {
        {0x00, 0x00}, {0xFF, 0xFF}, {0x12, 0x34}, {0x80, 0x01},
        {0x00, 0x01}, {0x7F, 0xFF}, {0xFF, 0x00}, {0x01, 0x80}
    };

    /* 1. Test refill2 across all valid CABAC low trailing-zero positions (16..23):
     * prior to renorm shift (ns <= 8), low & 0xFFFF != 0, so ctz(low) <= 23
     * and ((low ^ (low - 1)) >> 15) <= 511 (within ff_h264_norm_shift[512]). */
    for (int bit = 16; bit <= 23; bit++) {
        for (size_t p = 0; p < sizeof(pairs) / sizeof(pairs[0]); p++) {
            uint8_t buf[68] = {0};
            buf[0] = pairs[p][0];
            buf[1] = pairs[p][1];

            /* Safe bitstream check: bytestream < bytestream_end */
            CabacSim a = { .low = 1u << bit, .range = 0x100u, .bytestream = buf, .bytestream_end = buf + 2 };
            CabacSim b = a;
            refill2_c(&a);
            refill2_armv6k(&b);
            assert(a.low == b.low);
            assert(a.bytestream == buf + 2);
            assert(b.bytestream == buf + 2);

            /* Truncated packet boundary: bytestream == bytestream_end (must NOT advance) */
            CabacSim ta = { .low = 1u << bit, .range = 0x100u, .bytestream = buf, .bytestream_end = buf };
            CabacSim tb = ta;
            refill2_c(&ta);
            refill2_armv6k(&tb);
            assert(ta.low == tb.low);
            assert(ta.bytestream == buf);
            assert(tb.bytestream == buf);
        }
    }

    /* 2. Test full get_cabac_inline MPS/LPS/renorm/refill equivalence */
    uint8_t stream[68];
    for (size_t i = 0; i < sizeof(stream); i++)
        stream[i] = (uint8_t)(i * 37u + 11u);

    for (uint32_t range = 256; range <= 510; range += 31) {
        for (uint32_t s_init = 0; s_init < 128; s_init += 13) {
            /* Valid CABAC entry invariant: 0 < low < (range << 17) and (low & 0xFFFF) != 0 */
            uint32_t lows[] = {
                0x00000001u,
                0x00008000u,
                0x00010001u,
                0x00018000u,
                (range << 16) | 0x8000u,
                (range << 17) - 0x8000u,
                (range << 17) - 1u
            };
            for (size_t li = 0; li < sizeof(lows) / sizeof(lows[0]); li++) {
                if (lows[li] == 0u || lows[li] >= (range << 17))
                    continue;
                uint8_t s1 = (uint8_t)s_init;
                uint8_t s2 = (uint8_t)s_init;
                CabacSim c1 = { .low = lows[li], .range = range, .bytestream = stream, .bytestream_end = stream + 4 };
                CabacSim c2 = c1;

                int b1 = get_cabac_c(&c1, &s1);
                int b2 = get_cabac_armv6k(&c2, &s2);
                assert(b1 == b2);
                assert(s1 == s2);
                assert(c1.range == c2.range);
                assert(c1.low == c2.low);
                assert(c1.bytestream == c2.bytestream);
            }
        }
    }

    /* 3. Multi-bin sequential decode to verify refill chaining */
    {
        uint8_t st1[4] = {10, 45, 90, 125};
        uint8_t st2[4] = {10, 45, 90, 125};
        CabacSim c1 = { .low = 0x01238001u, .range = 0x1FEu, .bytestream = stream, .bytestream_end = stream + 16 };
        CabacSim c2 = c1;
        for (int step = 0; step < 32; step++) {
            int b1 = get_cabac_c(&c1, &st1[step & 3]);
            int b2 = get_cabac_armv6k(&c2, &st2[step & 3]);
            assert(b1 == b2);
            assert(c1.range == c2.range);
            assert(c1.low == c2.low);
            assert(c1.bytestream == c2.bytestream);
            assert(memcmp(st1, st2, sizeof(st1)) == 0);
        }
    }

    return 0;
}
