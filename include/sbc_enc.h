#ifndef SBC_ENC_H
#define SBC_ENC_H

/*
 * A small SBC encoder, for the DS4's speaker (bt_ds4.c): 16 kHz, 16 blocks,
 * 8 subbands, joint stereo with both channels the same (the speaker is mono:
 * the side channel is silent, and its bits go to the sound), SNR allocation,
 * bitpool 25. Integer only.
 */

#include "types.h"

#define SBC_FRAME_SAMPLES 128 /* per channel */
#define SBC_FRAME_LEN     63 /* bytes */

typedef struct {
    s16 x[80]; /* analysis input history */
} sbc_enc_t;

/* Encode SBC_FRAME_SAMPLES mono samples into one frame of SBC_FRAME_LEN bytes */
void sbc_enc_frame(sbc_enc_t *enc, const s16 *pcm, u8 *out);

#endif
