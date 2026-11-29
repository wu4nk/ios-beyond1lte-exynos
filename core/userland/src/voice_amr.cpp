/*
 * A VoLTE call's voice codec (b1v181): see voice_amr.h. The frames inside an RTP payload are AMR's storage-format
 * frames (RFC 4867 section 5.3: the speech bits in the codec's own order, then padding to a byte), the payload itself
 * a CMR, a table of contents and those bits, either each on whole octets or all packed without gaps.
 */
#include <stdlib.h>
#include <string.h>

#include "voice_amr.h"

#include "gsmamr_dec.h"
#include "gsmamr_enc.h"
#include "pvamrwbdecoder.h"
#include "voAMRWB.h"
#include "cmnMemory.h"

/* speech bits per frame type; 0 = no speech bits (types not used, SPEECH_LOST, NO_DATA) */
static const int nb_bits[16] = { 95, 103, 118, 134, 148, 159, 204, 244, 39 };
static const int wb_bits[16] = { 132, 177, 253, 285, 317, 365, 397, 461, 477, 40 };

struct vamr {
	int wide, octet, mode;
	/* AMR */
	void *nb_dec, *nb_enc, *nb_sid;
	/* AMR-WB */
	void *wb_mem, *wb_dec;
	int16_t *wb_scratch;
	RX_State_wb wb_rx;
	int16_t wb_prms[477];
	VO_AUDIO_CODECAPI wb_api;
	VO_MEM_OPERATOR wb_memop;
	VO_HANDLE wb_enc;
	int wb_last_mode;
};

extern "C" struct vamr *
vamr_open(int wide, int octet, int mode)
{
	struct vamr *v = (struct vamr *)calloc(1, sizeof(*v));

	if (v == NULL) {
		return NULL;
	}
	v->wide = wide != 0;
	v->octet = octet != 0;
	v->mode = mode;
	if (!v->wide) {
		if (GSMInitDecode(&v->nb_dec, (int8_t *)"AMRNBDecoder") != 0 || AMREncodeInit(&v->nb_enc, &v->nb_sid, 0) != 0) {
			vamr_close(v);
			return NULL;
		}
		if (v->mode < 0 || v->mode > 7) {
			v->mode = 7;
		}
		return v;
	}
	v->wb_mem = malloc((size_t)pvDecoder_AmrWbMemRequirements());
	if (v->wb_mem == NULL) {
		vamr_close(v);
		return NULL;
	}
	pvDecoder_AmrWb_Init(&v->wb_dec, v->wb_mem, &v->wb_scratch);
	if (v->mode < 0 || v->mode > 8) {
		v->mode = 2;
	}
	VO_CODEC_INIT_USERDATA user;
	VOAMRWBFRAMETYPE type = VOAMRWB_RFC3267;
	VOAMRWBMODE m = (VOAMRWBMODE)v->mode;

	v->wb_memop.Alloc = cmnMemAlloc;
	v->wb_memop.Copy = cmnMemCopy;
	v->wb_memop.Free = cmnMemFree;
	v->wb_memop.Set = cmnMemSet;
	v->wb_memop.Check = cmnMemCheck;
	memset(&user, 0, sizeof(user));
	user.memflag = VO_IMF_USERMEMOPERATOR;
	user.memData = (VO_PTR)&v->wb_memop;
	if (voGetAMRWBEncAPI(&v->wb_api) != VO_ERR_NONE || v->wb_api.Init(&v->wb_enc, VO_AUDIO_CodingAMRWB, &user) != VO_ERR_NONE) {
		v->wb_enc = NULL;
		vamr_close(v);
		return NULL;
	}
	v->wb_api.SetParam(v->wb_enc, VO_PID_AMRWB_FRAMETYPE, &type);
	v->wb_api.SetParam(v->wb_enc, VO_PID_AMRWB_MODE, &m);
	return v;
}

extern "C" void
vamr_close(struct vamr *v)
{
	if (v == NULL) {
		return;
	}
	if (v->nb_dec) {
		GSMDecodeFrameExit(&v->nb_dec);
	}
	if (v->nb_enc) {
		AMREncodeExit(&v->nb_enc, &v->nb_sid);
	}
	if (v->wb_enc) {
		v->wb_api.Uninit(v->wb_enc);
	}
	free(v->wb_mem);
	free(v);
}

extern "C" int
vamr_rate(const struct vamr *v)
{
	return v->wide ? 16000 : 8000;
}

extern "C" int
vamr_samples(const struct vamr *v)
{
	return v->wide ? 320 : 160;
}

/* bit readers/writers, most significant first */
static unsigned
get_bits(const uint8_t *p, size_t *pos, int n)
{
	unsigned x = 0;

	for (int i = 0; i < n; i++, (*pos)++) {
		x = x << 1 | ((p[*pos >> 3] >> (7 - (*pos & 7))) & 1);
	}
	return x;
}

static void
put_bits(uint8_t *p, size_t *pos, unsigned x, int n)
{
	for (int i = n - 1; i >= 0; i--, (*pos)++) {
		if ((x >> i) & 1) {
			p[*pos >> 3] |= (uint8_t)(0x80 >> (*pos & 7));
		} else {
			p[*pos >> 3] &= (uint8_t)~(0x80 >> (*pos & 7));
		}
	}
}

/* one storage-format frame (ft, q, its speech bytes) to PCM */
static void
decode_frame(struct vamr *v, int ft, int q, uint8_t *speech, int16_t *pcm)
{
	if (!v->wide) {
		/* (bad speech goes in as a type between SID and NO_DATA: RX_SPEECH_BAD) */
		int t = ft <= 8 ? (q || ft == 8 ? ft : 14) : 15;

		if (AMRDecode(v->nb_dec, (enum Frame_Type_3GPP)t, speech, pcm, MIME_IETF) < 0) {
			memset(pcm, 0, 160 * sizeof(*pcm));
		}
		return;
	}
	int16 mode = (int16)(ft <= 9 || ft == 14 ? ft : 15), type = 0, n = 0;

	mime_unsorting(speech, v->wb_prms, &type, &mode, (uint8)(q != 0), &v->wb_rx);
	if (pvDecoder_AmrWb(mode, v->wb_prms, pcm, &n, v->wb_dec, type, v->wb_scratch) != 0 || n != 320) {
		memset(pcm, 0, 320 * sizeof(*pcm));
	}
	/* 14 bits come out (as Android's decoder component has them) */
	for (int i = 0; i < 320; i++) {
		pcm[i] = (int16_t)(pcm[i] & 0xfffc);
	}
}

extern "C" int
vamr_decode(struct vamr *v, const uint8_t *payload, size_t len, int16_t *pcm, int max_frames)
{
	const int *bits = v->wide ? wb_bits : nb_bits;
	int ft[16], q[16], frames = 0, more = 1;
	size_t pos = 0, limit = len * 8;
	uint8_t speech[64];

	if (len < 1) {
		return -1;
	}
	/* the CMR, then the table of contents */
	pos = v->octet ? 8 : 4;
	while (more && frames < 16) {
		if (pos + 6 > limit) {
			return -1;
		}
		if (v->octet) {
			unsigned b = get_bits(payload, &pos, 8);

			more = b >> 7;
			ft[frames] = (b >> 3) & 15;
			q[frames] = (b >> 2) & 1;
		} else {
			more = (int)get_bits(payload, &pos, 1);
			ft[frames] = (int)get_bits(payload, &pos, 4);
			q[frames] = (int)get_bits(payload, &pos, 1);
		}
		frames++;
	}
	int out = 0;

	for (int i = 0; i < frames; i++) {
		int nb = bits[ft[i]];

		if (pos + (size_t)nb > limit) {
			return out > 0 ? out : -1;
		}
		memset(speech, 0, sizeof(speech));
		size_t w = 0;

		for (int k = 0; k < nb; k++) {
			put_bits(speech, &w, get_bits(payload, &pos, 1), 1);
		}
		if (v->octet) {
			pos = (pos + 7) & ~(size_t)7;
		}
		if (out < max_frames) {
			decode_frame(v, ft[i], q[i], speech, pcm + out * vamr_samples(v));
			out++;
		}
	}
	return out;
}

extern "C" void
vamr_conceal(struct vamr *v, int16_t *pcm)
{
	uint8_t speech[64];

	memset(speech, 0, sizeof(speech));
	decode_frame(v, v->wide ? 14 : 15, 0, speech, pcm);
}

extern "C" int
vamr_encode(struct vamr *v, const int16_t *pcm, uint8_t *payload)
{
	uint8_t frame[80];
	int n, ft;

	memset(frame, 0, sizeof(frame));
	if (!v->wide) {
		enum Frame_Type_3GPP t;
		int16_t in[160];

		memcpy(in, pcm, sizeof(in));
		n = AMREncode(v->nb_enc, v->nb_sid, (enum Mode)v->mode, in, frame, &t, AMR_TX_WMF);
		if (n <= 0) {
			return 0;
		}
		ft = frame[0] & 15;     /* (WMF's header: the frame type alone) */
	} else {
		VO_CODECBUFFER in, outb;
		VO_AUDIO_OUTPUTINFO info;
		int16_t buf[320];

		memcpy(buf, pcm, sizeof(buf));
		memset(&in, 0, sizeof(in));
		memset(&outb, 0, sizeof(outb));
		memset(&info, 0, sizeof(info));
		in.Buffer = (unsigned char *)buf;
		in.Length = sizeof(buf);
		outb.Buffer = frame;
		outb.Length = sizeof(frame);
		if (v->wb_api.SetInputData(v->wb_enc, &in) != VO_ERR_NONE) {
			return 0;
		}
		VO_U32 r = v->wb_api.GetOutputData(v->wb_enc, &outb, &info);

		if ((r != VO_ERR_NONE && r != VO_ERR_INPUT_BUFFER_SMALL) || outb.Length < 1) {
			return 0;
		}
		ft = (frame[0] >> 3) & 15;      /* (RFC 3267's header: F FT Q) */
	}
	const int nb = (v->wide ? wb_bits : nb_bits)[ft];
	size_t r = 8, w = 0;

	memset(payload, 0, 64);
	if (v->octet) {
		payload[0] = 0xf0;                              /* CMR 15: no request */
		payload[1] = (uint8_t)(ft << 3 | 4);            /* F 0, FT, Q 1 */
		w = 16;
	} else {
		put_bits(payload, &w, 15, 4);
		put_bits(payload, &w, 0, 1);
		put_bits(payload, &w, (unsigned)ft, 4);
		put_bits(payload, &w, 1, 1);
	}
	for (int k = 0; k < nb; k++) {
		put_bits(payload, &w, get_bits(frame, &r, 1), 1);
	}
	return (int)((w + 7) / 8);
}
