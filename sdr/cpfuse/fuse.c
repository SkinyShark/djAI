/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "fuse.h"

static inline int32_t i_part(uint32_t word) { return (int16_t)word; }
static inline int32_t q_part(uint32_t word) { return (int16_t)(word >> 16); }

static inline uint32_t pack(int32_t i, int32_t q)
{
    return (uint32_t)(uint16_t)i | ((uint32_t)(uint16_t)q << 16);
}


static inline uint32_t abs32(int32_t x)
{
    return (uint32_t)(x < 0 ? -x : x);
}

static inline int32_t dot(uint32_t a, uint32_t b)
{
#if defined(__ARM_FEATURE_DSP)
    int32_t result;
    __asm__("smuad %0, %1, %2" : "=r"(result) : "r"(a), "r"(b));
    return result;
#else
    return i_part(a) * i_part(b) + q_part(a) * q_part(b);
#endif
}

static inline int32_t cross(uint32_t a, uint32_t b)
{
#if defined(__ARM_FEATURE_DSP)
    int32_t result;
    __asm__("smusdx %0, %1, %2" : "=r"(result) : "r"(a), "r"(b));
    return result;
#else
    return i_part(a) * q_part(b) - q_part(a) * i_part(b);
#endif
}


/* The input is below 2^25. Newton steps start from a power-of-two ceiling. */
static uint32_t root(uint32_t value)
{
    if (!value)
        return 0;
    uint32_t x = 1u << ((33u - (unsigned)__builtin_clz(value)) >> 1);
    for (;;) {
        uint32_t next = (x + value / x) >> 1;
        if (next >= x)
            return x;
        x = next;
    }
}

enum { QUAD_POINTS = 32 };

static uint32_t quad_weights_probes(struct quad_state *state, uint32_t probes[QUAD_POINTS][4],
                                    uint32_t peak_input);

static uint32_t quad_seed(struct quad_state *state)
{
    if (!(state->weights[0] | state->weights[1] | state->weights[2] | state->weights[3]))
        state->weights[0] = 8192;
    return 0;
}


/* IQ8X4 (Phase D): one 8-byte record per sample instant, chain a's I in byte 2a and its Q
 * in byte 2a + 1 (QUAD8_* in quad.h). The probes are widened to the IQ16 scale (value << 8),
 * so the estimator below, its fixed-point ranges and the reported level are shared unchanged. */
#ifdef QUAD8_BIAS_TUNABLE
int32_t quad8_bias_q8 = QUAD8_BIAS_Q8;
#endif

uint32_t quad8_weights(struct quad_state *state, const uint32_t *rec,
                       unsigned samples, unsigned stride_words)
{
    enum { POINTS = QUAD_POINTS };
    if (samples < POINTS)
        return quad_seed(state);

    uint32_t probes[POINTS][4];
    uint32_t peak_input = 0;
    unsigned interval = samples / POINTS;
    unsigned step = interval * stride_words;
    const uint32_t *sample = rec + (interval / 2) * stride_words;
    for (unsigned k = 0; k < POINTS; ++k) {
        for (unsigned a = 0; a < 4; ++a) {
            uint32_t word = sample[k * step + (a >> 1)] >> (16u * (a & 1u));
            int32_t i = (int32_t)(int8_t)word * 256 + quad8_bias_q8;
            int32_t q = (int32_t)(int8_t)(word >> 8) * 256 + quad8_bias_q8;
            probes[k][a] = pack(i, q);
            peak_input |= (uint32_t)((i ^ (i >> 31)) | (q ^ (q >> 31)));
        }
    }
    return quad_weights_probes(state, probes, peak_input);
}


static uint32_t quad_weights_probes(struct quad_state *state, uint32_t probes[QUAD_POINTS][4],
                                    uint32_t peak_input)
{
    enum { POINTS = QUAD_POINTS };
    // Normalize sparsely sampled input before estimating envelope statistics.
    // Large and small ADC readings use the same fixed-point precision.
    unsigned gain_shift = (unsigned)__builtin_clz(peak_input | 1u) - 1;
    uint32_t power[4] = {0};
    uint32_t fourth[4] = {0};
    for (unsigned k = 0; k < POINTS; ++k) {
        for (unsigned a = 0; a < 4; ++a) {
            uint32_t word = probes[k][a];
            int32_t i = (int32_t)((uint32_t)i_part(word) << gain_shift) >> 21;
            int32_t q = (int32_t)((uint32_t)q_part(word) << gain_shift) >> 21;
            uint32_t reduced = pack(i, q);
            probes[k][a] = reduced;
            uint32_t envelope = (uint32_t)dot(reduced, reduced) >> 9;
            power[a] += envelope;
            fourth[a] += envelope * envelope;
        }
    }

    unsigned ref = 0;
    uint32_t best = 0;
    uint32_t signal[4], reciprocal[4];
    for (unsigned a = 0; a < 4; ++a) {
        uint32_t m2 = power[a] / POINTS;
        uint32_t m4 = fourth[a] / POINTS;
        uint32_t discriminant = 2 * m2 * m2;
        signal[a] = discriminant > m4 ? root(discriminant - m4) : 0;
        if (signal[a] > m2)
            signal[a] = m2;
        // A 1/32 power floor bounds the effect of envelope-estimation noise.
        uint32_t noise = m2 - signal[a] + (m2 >> 5) + 1;
        reciprocal[a] = 32768 / noise;
        uint32_t quality = signal[a] * reciprocal[a];
        if (quality > best) {
            best = quality;
            ref = a;
        }
    }
    unsigned level_ref = best ? ref : 0;
    if (!best)
        for (unsigned a = 1; a < 4; ++a)
            if (power[a] > power[level_ref])
                level_ref = a;
    unsigned level_shift = 2 * (gain_shift - 16u);
    uint32_t level = ((power[level_ref] / POINTS) << 19) >> level_shift;

    if (!best) {
        quad_seed(state);
        return level;
    }

    int32_t re[4] = {0, 0, 0, 0};
    int32_t im[4] = {0, 0, 0, 0};
    for (unsigned k = 0; k < POINTS; ++k) {
        uint32_t anchor = probes[k][ref];
        for (unsigned a = 0; a < 4; ++a) {
            re[a] += dot(probes[k][a], anchor);
            im[a] += cross(probes[k][a], anchor);
        }
    }

    // Scale correlation by inverse noise and downweight near-zero envelope SNR.
    // Products stay signed-32: correlations are reduced to at most 16384 first.
    re[ref] = (int32_t)(signal[ref] << 14); /* POINTS(32) << 9 */
    im[ref] = 0;
    uint32_t magnitude = 0;
    for (unsigned a = 0; a < 4; ++a) {
        uint32_t reliability = signal[a] * reciprocal[a];
        uint32_t gain = reliability < 8192 ? (reciprocal[a] * reliability) >> 13 : reciprocal[a];
        re[a] = (re[a] >> 11) * (int32_t)gain;
        im[a] = (im[a] >> 11) * (int32_t)gain;
        magnitude |= abs32(re[a]) | abs32(im[a]);
    }
    unsigned shrink = 21u - (unsigned)__builtin_clz(magnitude | 2048u);
    int32_t align_i = 0;
    int32_t align_q = 0;
    for (unsigned a = 0; a < 4; ++a) {
        re[a] >>= shrink;
        im[a] >>= shrink;
        uint32_t candidate = pack(re[a], im[a]);
        align_i += dot(candidate, state->weights[a]);
        align_q += cross(candidate, state->weights[a]);
    }
    uint32_t peak = abs32(align_i) | abs32(align_q);
    if (peak) {
        unsigned shift = 21u - (unsigned)__builtin_clz(peak | 2048u);
        align_i >>= shift;
        align_q >>= shift;
    } else {
        align_i = 1024;
    }

    // Keep the output phase consistent as the strongest antenna changes.
    uint32_t norm = 0;
    for (unsigned a = 0; a < 4; ++a) {
        int32_t real = re[a];
        int32_t imag = im[a];
        re[a] = (real * align_i - imag * align_q) >> 11;
        im[a] = (real * align_q + imag * align_i) >> 11;
        norm += abs32(re[a]) + abs32(im[a]);
    }
    if (!norm)
        return level;

    // Truncate magnitudes before restoring sign so sum(abs(weights)) <= 8192.
    uint32_t scale = (8192u << 16) / norm;
    for (unsigned a = 0; a < 4; ++a) {
        int32_t real = (int32_t)((abs32(re[a]) * scale) >> 16);
        int32_t imag = (int32_t)((abs32(im[a]) * scale) >> 16);
        state->weights[a] = pack(re[a] < 0 ? -real : real, im[a] < 0 ? -imag : imag);
    }
    return level;
}



void quad8_lanes(const uint32_t weights[4], uint32_t lanes[5])
{
    int32_t si = 0, sq = 0;
    for (unsigned half = 0; half < 2; ++half) {
        uint32_t lo = weights[2 * half], hi = weights[2 * half + 1];
        lanes[2 * half] = (lo & 0xffffu) | (hi << 16);               /* wI(a), wI(a+1) */
        lanes[2 * half + 1] = (lo >> 16) | (hi & 0xffff0000u);       /* wQ(a), wQ(a+1) */
    }
    for (unsigned a = 0; a < 4; ++a) {
        si += (int16_t)weights[a];
        sq += (int16_t)(weights[a] >> 16);
    }
    /* (x + b(1 + j)) w = x w + b((wI - wQ) + j(wI + wQ)); the kernel's output is the sum >> 6,
     * b is in 1/256 LSB: >> 14 with rounding. */
    int32_t re = (quad8_bias_q8 * (si - sq) + 8192) >> 14;
    int32_t im = (quad8_bias_q8 * (si + sq) + 8192) >> 14;
    lanes[4] = (uint32_t)(uint16_t)re | ((uint32_t)(uint16_t)im << 16);
}

uint64_t quad8_iq_ring(struct quad_state *state, const uint32_t *ring, unsigned ring_n,
                       unsigned *position, uint32_t *out, unsigned samples, unsigned stride_words)
{
    unsigned pos = *position;
    uint64_t power = 0;
    uint32_t lanes[5];
    for (unsigned done = 0; done < samples;) {
        unsigned count = samples - done;
        if (count > QUAD_BLOCK)
            count = QUAD_BLOCK;
        if (count > ring_n - pos)
            count = ring_n - pos;
        const uint32_t *rec = ring + pos * stride_words;
        uint32_t level = quad8_weights(state, rec, count, stride_words);
        quad8_lanes(state->weights, lanes);
        if (stride_words == 4)
            quad8_iq_avg(rec, out + done, count, lanes, &state->previous);
        else
            quad8_iq(rec, out + done, count, lanes, &state->previous);
        power += (uint64_t)level * (count / 4u);
        done += count;
        pos += count;
        if (pos == ring_n)
            pos = 0;
    }
    *position = pos;
    return power;
}
