#include "quad.h"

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



#ifndef RK_QUAD_FUSION_ONLY   /* the hook: the ring probe; the CP image leaves it out */
/* compact = bytes per sample instant of the compact record (16 IQ16 quad, 8 IQ8X4) */
static unsigned stride_from(uint64_t actual, uint64_t compact_per_unit, unsigned compact_words)
{
    uint64_t dup = compact_per_unit * 2u;
    if (actual >= (compact_per_unit * 3u) / 4u && actual <= (compact_per_unit * 5u) / 4u)
        return compact_words;
    if (actual >= (dup * 3u) / 4u && actual <= (dup * 5u) / 4u)
        return compact_words * 2u;
    return 0;
}

/* The ring's stride from its measured byte rate over 1..3 ms: one 8-byte IQ8X4 record per
 * output sample at bw=4 (stride 2 words), two 30.72 MS/s records at bw=5 (stride 4; the combine
 * takes their byte-wise mean, as upstream hook.c pk_span8x4_4, SPDX MIT, LAP87 and
 * contributors). 0 when the rate is neither. */
unsigned quad8_stride_from_rate(uint32_t bytes, unsigned ms)
{
    if (ms < 1 || ms > 3)
        return 0;
    return stride_from(bytes, (uint64_t)15360u * QUAD8_RECORD_BYTES * ms, QUAD8_RECORD_BYTES / 4u);
}

unsigned quad8_stride_from_cycles(uint32_t bytes, uint32_t cycles, uint32_t cpt)
{
    if (!cpt || !cycles)
        return 0;
    return stride_from((uint64_t)bytes * cpt, (uint64_t)15360u * QUAD8_RECORD_BYTES * cycles,
                       QUAD8_RECORD_BYTES / 4u);
}

/* An IQ8X4 record has the same size as a compact dual IQ16 record (two I/Q words), so the
 * rate cannot tell them apart. The bytes can: in IQ16 the odd bytes are the high halves of
 * the samples and stay small at any gain short of clipping, while the low bytes look uniform;
 * in IQ8X4 every byte is a sample. Also reject repeated compact records, a lane that never
 * changes and two chains that are always identical. A 16-byte record (stride 4) is bw=5's
 * 30.72 Msps: two consecutive samples (upstream averages them; the kernel here
 * takes the first), or a duplicate; both pass. rk_analogd streams at bw=4 (stride 2). */
/* Why the last call refused (0: it accepted), for the hook's refusal status: 1 stride, 2 repeated
 * records, 3 + b lane b constant, 11 no signal, 12 + a antenna a's I/Q apart, 16 + p two chains
 * identical; quad8_layout_high = the strongest lane's sum of |byte| over the records. */
unsigned quad8_layout_why, quad8_layout_high;

int quad8_layout_matches(const uint32_t *words, unsigned stride)
{
    quad8_layout_why = 1u;
    quad8_layout_high = 0u;
    if (stride != 2 && stride != 4)
        return 0;
    unsigned repeated = 0;
    unsigned changes[8] = {0};
    unsigned identical[6] = {0};
    uint32_t magnitude[8] = {0};
    const uint8_t *first = (const uint8_t *)words;
    for (unsigned k = 0; k < QUAD_LAYOUT_RECORDS; ++k) {
        const uint32_t *rec = words + k * stride;
        const uint32_t *next = rec + 2;
        repeated += rec[0] == next[0] && rec[1] == next[1];
        const uint8_t *bytes = (const uint8_t *)rec;
        for (unsigned b = 0; b < 8; ++b) {
            int32_t v = (int8_t)bytes[b];
            magnitude[b] += (uint32_t)(v < 0 ? -v : v);
            changes[b] += bytes[b] != first[b];
        }
        unsigned pair = 0;
        for (unsigned a = 0; a < 4; ++a)
            for (unsigned c = a + 1; c < 4; ++c)
                identical[pair++] += bytes[2 * a] == bytes[2 * c] && bytes[2 * a + 1] == bytes[2 * c + 1];
    }
    quad8_layout_why = 2u;
    if (stride == 2 && repeated > 4)
        return 0;
    /* Judged per antenna (bytes 2a, 2a + 1 = its I and Q). The antennas need not be equally
     * strong: on our unit (fw 1600, 2026-12-11, aligned probe) antenna 3 read ~15.5 mean |byte|,
     * antennas 0/1 ~3.2 and antenna 2 ~0.5, which the old rule (every lane >= 1 and >= 1/8 of
     * the strongest) refused, so Quadversity never started. The combiner weights a weak
     * antenna low anyway. What still tells IQ16 apart: an IQ16 sample's low byte is uniform
     * (mean |byte| ~64) and its high byte small, so within one "antenna" the two lanes differ
     * by far more than 8x; IQ8X4's I and Q of one antenna have the same size. That rule is
     * applied where a pair carries signal (mean |byte| >= 4); a weak pair is too noisy for it.
     * Every lane must still change (a constant lane is a dead chain or a stale window), and the
     * strongest lane must carry signal (mean |byte| >= 1). */
    uint32_t high = 0;
    for (unsigned b = 0; b < 8; ++b)
        if (magnitude[b] > high) high = magnitude[b];
    quad8_layout_high = high;
    for (unsigned b = 0; b < 8; ++b) {
        quad8_layout_why = 3u + b;
        if (changes[b] < 8)
            return 0;
    }
    quad8_layout_why = 11u;
    if (high < QUAD_LAYOUT_RECORDS)
        return 0;
    for (unsigned a = 0; a < 4; ++a) {
        uint32_t i_mag = magnitude[2 * a], q_mag = magnitude[2 * a + 1];
        uint32_t lo = i_mag < q_mag ? i_mag : q_mag, hi = i_mag < q_mag ? q_mag : i_mag;
        quad8_layout_why = 12u + a;
        if (hi >= 4u * QUAD_LAYOUT_RECORDS && lo * 8u < hi)
            return 0;
    }
    for (unsigned pair = 0; pair < 6; ++pair) {
        quad8_layout_why = 16u + pair;
        if (identical[pair] >= 60)
            return 0;
    }
    quad8_layout_why = 0u;
    return 1;
}

#endif

