#include "ps1_mmce_fs_sound.h"

#include <stdbool.h>
#include <string.h>

#define TAPS       PS1_MMCE_FS_SOUND_TAPS
#define SAMPLES_IN 588U
#define BLOCK      28U  /* samples of a channel that share a filter and a range */
#define BLOCKS     18U  /* of one sector and channel */

/* Low pass at 18.6 kHz (Kaiser, beta 2.9) for each of the six places an output sample can have
   between two input samples; 32768 is 1. Flat to 17 kHz, -23 dB at 20 kHz. */
static const int16_t taps[6][TAPS] = {
    {-221, 399, -533, 527, -288, -245, 1072, -2113, 3221, -4209, 4892, 27691, 4892, -4209, 3221, -2113, 1072, -245, -288, 527, -533, 399, -221, 73},
    {-263, 375, -394, 243, 133, -728, 1463, -2175, 2616, -2397, 442, 26848, 10040, -5499, 3257, -1621, 428, 332, -692, 735, -578, 344, -129, -12},
    {-250, 284, -196, -63, 494, -1035, 1549, -1830, 1601, -428, -2960, 24288, 15371, -5884, 2619, -737, -371, 900, -994, 812, -509, 212, 2, -107},
    {-193, 150, 20, -329, 732, -1123, 1339, -1179, 404, 1337, -5083, 20310, 20308, -5083, 1337, 404, -1179, 1339, -1123, 732, -329, 20, 150, -193},
    {-107, 2, 212, -509, 812, -994, 900, -371, -737, 2619, -5884, 15371, 24288, -2960, -428, 1601, -1830, 1549, -1035, 494, -63, -196, 284, -250},
    {-12, -129, 344, -578, 735, -692, 332, 428, -1621, 3257, -5499, 10040, 26848, 442, -2397, 2616, -2175, 1463, -728, 133, 243, -394, 375, -263},
};

static inline int32_t clamp16(int32_t value) {
    return value > 32767 ? 32767 : value < -32768 ? -32768 : value;
}

/* from: the oldest of the TAPS samples, left and right in turn. */
static inline int32_t filtered(const int16_t* from, const int16_t* tap) {
    int32_t sum = 1 << 14;
    for (unsigned i = 0U; i < TAPS; i += 4U, from += 8, tap += 4) {
        sum += from[0] * tap[0] + from[2] * tap[1] + from[4] * tap[2] + from[6] * tap[3];
    }
    return clamp16(sum >> 15);
}

/* One block. x: every second value; past: the decoder's last two values; data: every fourth byte, its low or high
   half. Returns the parameter byte. */
static uint8_t encode_block(const int16_t* x, int16_t past[2], bool known, uint8_t* data, unsigned half) {
    static const int8_t first[4] = {0, 60, 115, 98}, second[4] = {0, 0, -52, -55};
    uint32_t least = UINT32_MAX;
    unsigned filter = 0U;
    for (unsigned f = 0U; f < (known ? 4U : 1U); ++f) {
        const int32_t k0 = first[f], k1 = second[f];
        int32_t a = past[0], b = past[1];
        uint32_t most = 0U;
        for (unsigned i = 0U; i < BLOCK; ++i) {
            const int32_t now = x[2U * i], rest = now - ((a * k0 + b * k1 + 32) >> 6);
            const uint32_t size = (uint32_t)(rest < 0 ? ~rest : rest);
            b = a;
            a = now;
            if (size > most) {
                most = size;
            }
        }
        if (most < least) {
            least = most;
            filter = f;
        }
    }
    unsigned range = 0U;
    while (range < 12U && (least >> range) > 7U) {
        ++range;
    }
    const int32_t k0 = first[filter], k1 = second[filter], round = (1 << range) >> 1;
    int32_t a = past[0], b = past[1];
    for (unsigned i = 0U; i < BLOCK; ++i) {
        const int32_t expected = (a * k0 + b * k1 + 32) >> 6;
        int32_t step = (x[2U * i] - expected + round) >> range;
        step = step > 7 ? 7 : step < -8 ? -8 : step;
        b = a;
        a = clamp16(expected + step * (1 << range));
        data[4U * i] |= (uint8_t)((step & 15) << half);
    }
    past[0] = (int16_t)a;
    past[1] = (int16_t)b;
    return (uint8_t)(filter << 4 | (12U - range));
}

void ps1_mmce_fs_sound_encode(ps1_mmce_fs_sound_t* state, const int16_t* sector, unsigned quarter, uint8_t* groups) {
    int16_t seam[2U * 2U * (TAPS - 1U)];   /* the samples that need some of the sector before */
    memcpy(seam, state->input, sizeof(state->input));
    memcpy(seam + 2U * (TAPS - 1U), sector, sizeof(state->input));
    memcpy(state->input, sector + 2U * (SAMPLES_IN - (TAPS - 1U)), sizeof(state->input));
    unsigned at = 0U, phase = 0U;   /* 7/6 of an input sample per output sample */
    for (unsigned n = 0U; n < BLOCKS; ++n) {
        int16_t block[2U * BLOCK];
        for (unsigned i = 0U; i < BLOCK; ++i) {
            const int16_t* from = at < TAPS - 1U ? seam + 2U * at : sector + 2U * (at - (TAPS - 1U));
            block[2U * i] = (int16_t)filtered(from, taps[phase]);
            block[2U * i + 1U] = (int16_t)filtered(from + 1, taps[phase]);
            ++at;
            if (++phase == 6U) {
                phase = 0U;
                ++at;
            }
        }
        const unsigned pair = quarter * BLOCKS + n, unit = pair % 4U;   /* four pairs of blocks in a sound group */
        uint8_t* group = groups + pair / 4U * 128U;
        if (unit == 0U) {
            memset(group, 0, 128U);
        }
        for (unsigned channel = 0U; channel < 2U; ++channel) {
            const uint8_t parameter = encode_block(block + channel, state->output[channel], state->running != 0U,
                                                   group + 16U + unit, 4U * channel);
            const unsigned place = 2U * unit + channel;   /* of 0-3 at 0 and 4, of 4-7 at 8 and 12 */
            group[place + (place & 4U)] = group[place + (place & 4U) + 4U] = parameter;
        }
        state->running = 1U;
    }
}
