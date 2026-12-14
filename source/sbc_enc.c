/*
 * SBC encoder, as the A2DP specification describes it (section 12.5: analysis
 * filter, scale factors, SNR bit allocation, quantization), with fixed-point
 * arithmetic. See sbc_enc.h for the format.
 */
#include <string.h>

#include "sbc_enc.h"

#define SUBBANDS 8
#define BLOCKS   16

/* 0x9C sync; 16 kHz, 16 blocks, joint stereo, SNR, 8 subbands; then the bitpool */
#define SBC_SYNCWORD 0x9C
#define SBC_CONFIG   0x3F
/* Scale factors and bits per channel and subband: [sb * 2 + ch] (the order
 * the allocation hands out what's left of the bitpool) */
#define NSF (2 * SUBBANDS)

/* The 8-subband prototype filter C[] of the specification, in Q17 */
static const s16 proto[80] = {
    0,     21,    45,    73,    108,   149,   194,   234,   264,   276,   261,   212,
    118,   -23,   -216,  -458,  742,   1052,  1371,  1671,  1921,  2085,  2126,  2008,
    1696,  1161,  383,   -644,  -1919, -3422, -5122, -6971, 8913,  10877, 12789, 14575,
    16157, 17467, 18449, 19057, 19262, 19057, 18449, 17467, 16157, 14575, 12789, 10877,
    -8913, -6971, -5122, -3422, -1919, -644,  383,   1161,  1696,  2008,  2126,  2085,
    1921,  1671,  1371,  1052,  -742,  -458,  -216,  -23,   118,   212,   261,   276,
    264,   234,   194,   149,   108,   73,    45,    21,
};

/* cos(n * pi / 16), in Q13 */
static const s16 cos16[32] = {
    8192,  8035,  7568,  6811,  5793,  4551,  3135,  1598,  0,     -1598, -3135,
    -4551, -5793, -6811, -7568, -8035, -8192, -8035, -7568, -6811, -5793, -4551,
    -3135, -1598, 0,     1598,  3135,  4551,  5793,  6811,  7568,  8035,
};

/* Subband samples of a frame, then their quantized values (in bss: one
 * encoder runs at a time) */
static s32 sb_samples[BLOCKS][SUBBANDS];

static void analyze_block(s16 *x, const s16 *in, s32 *out)
{
    s32 y[16];

    for (int i = 79; i >= 8; i--)
        x[i] = x[i - 8];
    for (int i = 0; i < 8; i++)
        x[7 - i] = in[i];

    for (int i = 0; i < 16; i++) {
        s32 acc = 0;
        for (int j = i; j < 80; j += 16)
            acc += proto[j] * x[j];
        y[i] = acc >> 16; /* twice the PCM scale */
    }
    /* M[i][k] = cos((i + 0.5) * (k - 4) * pi / 8). Unsigned: the partial sums
     * may wrap, the total doesn't. */
    for (int i = 0; i < SUBBANDS; i++) {
        u32 acc = 0;
        for (int k = 0; k < 16; k++)
            acc += (u32)(cos16[((2 * i + 1) * (k - 4)) & 31] * y[k]);
        out[i] = (s32)acc >> 14;
    }
}

/* Bit allocation, SNR method, both channels sharing the bitpool */
static int allocate_bits(const u8 *scf, u8 *bits, int bitpool)
{
    int max_bitneed = 0, bitcount = 0, slicecount = 0, bitslice, sb;

    for (sb = 0; sb < NSF; sb++)
        if (scf[sb] > max_bitneed)
            max_bitneed = scf[sb];

    bitslice = max_bitneed + 1;
    do {
        bitslice--;
        bitcount += slicecount;
        slicecount = 0;
        for (sb = 0; sb < NSF; sb++) {
            if (scf[sb] > bitslice + 1 && scf[sb] < bitslice + 16)
                slicecount++;
            else if (scf[sb] == bitslice + 1)
                slicecount += 2;
        }
    } while (bitcount + slicecount < bitpool);

    if (bitcount + slicecount == bitpool) {
        bitcount += slicecount;
        bitslice--;
    }

    for (sb = 0; sb < NSF; sb++) {
        int b = scf[sb] < bitslice + 2 ? 0 : scf[sb] - bitslice;
        bits[sb] = b > 16 ? 16 : b;
    }

    for (sb = 0; bitcount < bitpool && sb < NSF; sb++) {
        if (bits[sb] >= 2 && bits[sb] < 16) {
            bits[sb]++;
            bitcount++;
        } else if (scf[sb] == bitslice + 1 && bitpool > bitcount + 1) {
            bits[sb] = 2;
            bitcount += 2;
        }
    }
    for (sb = 0; bitcount < bitpool && sb < NSF; sb++) {
        if (bits[sb] < 16) {
            bits[sb]++;
            bitcount++;
        }
    }
    return bitcount;
}

static u8 crc8(u8 crc, const u8 *p, int n)
{
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++)
            crc = (crc & 0x80) ? (crc << 1) ^ 0x1D : crc << 1;
    }
    return crc;
}

void sbc_enc_frame(sbc_enc_t *enc, const s16 *pcm, u8 *out, u8 bitpool)
{
    u8 scf[NSF], bits[NSF];
    u8 *p;
    u32 acc = 0;
    int nbits = 0;

    for (int blk = 0; blk < BLOCKS; blk++)
        analyze_block(enc->x, pcm + blk * SUBBANDS, sb_samples[blk]);

    /* Scale factor: the smallest s with every |sample| <= 2^(s + 1) */
    for (int sb = 0; sb < SUBBANDS; sb++) {
        s32 max = 0;
        for (int blk = 0; blk < BLOCKS; blk++) {
            s32 v = sb_samples[blk][sb];
            if (v < 0)
                v = -v;
            if (v > max)
                max = v;
        }
        u8 s = 0;
        while (s < 15 && (2 << s) < max)
            s++;
        /* Joined (all but the last subband): mid, the sound, and side, 0 */
        scf[sb * 2] = s;
        scf[sb * 2 + 1] = sb == SUBBANDS - 1 ? s : 0;
    }
    allocate_bits(scf, bits, bitpool);

    memset(out, 0, SBC_FRAME_LEN(bitpool));
    out[0] = SBC_SYNCWORD;
    out[1] = SBC_CONFIG;
    out[2] = bitpool;
    out[4] = 0xFE; /* join: subbands 0 to 6 */
    for (int i = 0; i < NSF / 2; i++) {
        int ch = i / (SUBBANDS / 2), sb = 2 * (i % (SUBBANDS / 2));
        out[5 + i] = (scf[sb * 2 + ch] << 4) | scf[sb * 2 + 2 + ch];
    }
    out[3] = crc8(crc8(0x0F, out + 1, 2), out + 4, 9);

    /* Quantized: ((sample / 2^(s + 1) + 1) * levels) / 2 */
    p = out + 13;
    for (int blk = 0; blk < BLOCKS; blk++) {
        for (int ch = 0; ch < 2; ch++) {
            for (int sb = 0; sb < SUBBANDS; sb++) {
                int k = sb * 2 + ch;
                if (!bits[k])
                    continue;
                s32 range = 2 << scf[k];
                s32 v = ch && sb < SUBBANDS - 1 ? 0 : sb_samples[blk][sb];
                if (v > range)
                    v = range;
                else if (v < -range)
                    v = -range;
                v = ((u64)(v + range) * ((1u << bits[k]) - 1)) >> (scf[k] + 2);
                acc = (acc << bits[k]) | v;
                nbits += bits[k];
                while (nbits >= 8) {
                    nbits -= 8;
                    *p++ = acc >> nbits;
                }
            }
        }
    }
    if (nbits)
        *p = acc << (8 - nbits);
}
