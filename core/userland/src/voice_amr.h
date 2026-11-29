/*
 * A VoLTE call's voice codec (b1v181): AMR (8 kHz) and AMR-WB (16 kHz), Android's own decoders and encoders
 * (third_party/amr, Apache 2.0), and their RTP payloads (RFC 4867), one frame of 20 ms each way.
 */
#ifndef VOICE_AMR_H
#define VOICE_AMR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct vamr;

/* wide: AMR-WB; octet: the payload's octet-aligned form (else bandwidth-efficient); mode: the encoder's (NB 0-7, WB 0-8) */
struct vamr *vamr_open(int wide, int octet, int mode);
void vamr_close(struct vamr *v);
int vamr_rate(const struct vamr *v);        /* 8000 or 16000 */
int vamr_samples(const struct vamr *v);     /* a frame's: 160 or 320 */

/*
 * One RTP payload to PCM: its frames (usually one) into pcm, which has room for max_frames frames. Returns how many
 * frames came out (a lost or empty frame comes out as the decoder's concealment, or silence), -1 if the payload is bad.
 */
int vamr_decode(struct vamr *v, const uint8_t *payload, size_t len, int16_t *pcm, int max_frames);
/* A frame lost on the way (a gap in the RTP sequence): its concealment into pcm (one frame). */
void vamr_conceal(struct vamr *v, int16_t *pcm);
/* One frame of PCM to one RTP payload (room for 64 bytes). Returns its length. */
int vamr_encode(struct vamr *v, const int16_t *pcm, uint8_t *payload);

#ifdef __cplusplus
}
#endif
#endif
