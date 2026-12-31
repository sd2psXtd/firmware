/* Host test of ps1_mmce_fs_sound.c: tones of a CD audio track go through the encoder and a
 * decoder written from the format's description, and come out at 37.8 kHz with the
 * same level and little else. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ps1/mmce/ps1_mmce_fs_sound.h"

enum { XA = 40, IN = XA * 4 * 588, OUT = XA * 2016 };
static int16_t in[IN * 2], out[OUT * 2];
static uint8_t groups[XA][PS1_MMCE_FS_SOUND_BYTES];

static void decode(int16_t past[2][2]) {
    static const int k0[4] = {0, 60, 115, 98}, k1[4] = {0, 0, -52, -55};
    int16_t *to = out;
    for (int s = 0; s < XA; ++s)
        for (int g = 0; g < 18; ++g) {
            const uint8_t *p = groups[s] + 128 * g;
            for (int i = 0; i < 4; ++i) assert(p[i] == p[4 + i] && p[8 + i] == p[12 + i]);
            for (int unit = 0; unit < 8; ++unit) {
                const int parameter = p[unit < 4 ? 4 + unit : 4 + unit], range = parameter & 15, f = parameter >> 4;
                assert(range <= 12 && f <= 3);
                int16_t *channel = past[unit & 1];
                for (int i = 0; i < 28; ++i) {
                    const int nibble = p[16 + 4 * i + unit / 2] >> (unit & 1 ? 4 : 0) & 15;
                    int v = (int16_t)(nibble << 12) >> range;
                    v += (channel[0] * k0[f] + channel[1] * k1[f] + 32) >> 6;
                    v = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
                    channel[1] = channel[0];
                    channel[0] = (int16_t)v;
                    to[2 * (unit / 2 * 28 + i) + (unit & 1)] = (int16_t)v;
                }
            }
            to += 2 * 112;
        }
}
static void encode(void) {
    ps1_mmce_fs_sound_t state = {0};
    memset(groups, 0xa5, sizeof groups);
    for (int s = 0; s < XA * 4; ++s) ps1_mmce_fs_sound_encode(&state, in + s * 588 * 2, (unsigned)s & 3u, groups[s / 4]);
}
/* Level of one tone and of all the rest, relative to full scale. */
static void measure(int channel, double f, double *tone, double *rest) {
    double re = 0, im = 0, all = 0;
    const int from = 2016, n = OUT - from;
    for (int i = 0; i < n; ++i) {
        const double w = 2 * M_PI * f * i / 37800.0, v = out[2 * (from + i) + channel] / 32768.0 * (1 - cos(2 * M_PI * (i + 0.5) / n));
        re += 2 * v * cos(w) / n; im += 2 * v * sin(w) / n;
    }
    for (int i = 0; i < n; ++i) {
        const double w = 2 * M_PI * f * i / 37800.0, v = out[2 * (from + i) + channel] / 32768.0 - re * cos(w) - im * sin(w);
        all += v * v;
    }
    *tone = sqrt(re * re + im * im);
    *rest = sqrt(all / n);
}
int main(void) {
    static const double tones[][2] = {{100, 0.9}, {440, 0.5}, {1000, 0.9}, {1000, 0.01}, {4000, 0.5}, {10000, 0.5}, {15000, 0.3}, {16500, 0.3}};
    for (unsigned t = 0; t < sizeof tones / sizeof *tones; ++t) {
        const double f = tones[t][0], a = tones[t][1];
        for (int i = 0; i < IN; ++i) {
            in[2 * i] = (int16_t)lrint(32767 * a * sin(2 * M_PI * f * i / 44100.0));
            in[2 * i + 1] = (int16_t)lrint(32767 * a / 2 * cos(2 * M_PI * 700.0 * i / 44100.0));
        }
        encode();
        /* The decoder starts in any state: the first block does not refer to it. */
        int16_t past[2][2] = {{12345, -23456}, {-32768, 32767}};
        decode(past);
        double tone, rest, tone2, rest2;
        measure(0, f, &tone, &rest); measure(1, 700, &tone2, &rest2);
        const double gain = 20 * log10(tone / a), ratio = 20 * log10(tone / sqrt(2) / rest), other = 20 * log10(tone2 * 2 / a);
        if (getenv("SHOW")) printf("%6.0f Hz %4.0f dB: level %+.2f dB, tone to rest %.1f dB; other channel %+.2f dB, %.1f dB\n",
                                   f, 20 * log10(a), gain, ratio, other, 20 * log10(tone2 / sqrt(2) / rest2));
        assert(fabs(gain) < (f > 16000 ? 0.7 : 0.2) && fabs(other) < 0.1 && ratio > (f > 9000 ? 19 : 28));
    }
    /* What the lower rate cannot hold must not come back at another pitch. */
    for (int i = 0; i < IN; ++i) in[2 * i] = in[2 * i + 1] = (int16_t)lrint(16000 * sin(2 * M_PI * 21000.0 * i / 44100.0));
    encode();
    int16_t past[2][2] = {{0}};
    decode(past);
    double tone, rest;
    measure(0, 37800 - 21000, &tone, &rest);
    if (getenv("SHOW")) printf("21000 Hz comes back at %.1f dB\n", 20 * log10(tone / (16000 / 32768.0)));
    assert(tone < 0.02);
    /* Full scale noise: the encoder does what the decoder does, also at the limits. Silence stays silent. */
    srand(1);
    for (int i = 0; i < IN * 2; ++i) in[i] = rand() & 1 ? 32767 : -32768;
    encode(); decode(past);
    memset(in, 0, sizeof in);
    encode(); decode(past);
    for (int i = 0; i < OUT * 2; ++i) assert(!out[i]);
    puts("sound tests passed");
    return 0;
}
