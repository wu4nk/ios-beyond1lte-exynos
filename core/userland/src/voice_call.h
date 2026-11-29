/*
 * A VoLTE call's voice in the audio plug-in (b1v181): the kernel's modem driver gives the far end's RTP payloads and takes
 * ours (/dev/hakios-voice); here they are decoded and encoded (voice_amr.cpp) and resampled to and from the plug-in's
 * 48 kHz.
 *
 * Where the PCM goes: the audio server may move a call's voice itself (the "Baseband Voice" device's downlink input to
 * the receiver or speaker, the microphone to its uplink output: "routed"), or not ("direct": the downlink mixed into the
 * codec's or the speaker's output here, the microphone's samples encoded as they are read). Routed is used while the
 * server does it audibly; if what it plays stays silent while the far end is heard, or its uplink is silence while the
 * microphone is not, the call goes direct.
 */
#ifndef VOICE_CALL_H
#define VOICE_CALL_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/ioccom.h>

#define HAKIOS_VOICE_DEVICE     "/dev/hakios-voice"

/*
 * ioctl(HAKIOS_VOICE_GET_CALL): the call whose voice the device carries now. `generation' changes with every call and
 * every change of its codec. read(): the far end's payloads, whole records {u16 length, u16 frame index, payload}
 * (little-endian; the index: the RTP timestamp over a frame's 160/320 samples, low 16 bits), as many as fit; never
 * waits. write(): one payload of ours (20 ms), at most 64 bytes.
 */
struct hakios_voice_call {
	uint32_t active;        /* a call with media is up */
	uint32_t wide;          /* AMR-WB (16 kHz), else AMR (8 kHz) */
	uint32_t octet;         /* octet-aligned payloads, else bandwidth-efficient */
	uint32_t mode;          /* the mode our encoder is to use (AMR 0-7, AMR-WB 0-8) */
	uint32_t generation;
	uint32_t pt;            /* the RTP payload type */
};
#define HAKIOS_VOICE_GET_CALL   _IOR('v', 1, struct hakios_voice_call)
/* ioctl(HAKIOS_VOICE_LOG): a line of the plug-in's into the kernel's log (which klogd keeps on the flash) */
struct hakios_voice_log {
	char text[160];
};
#define HAKIOS_VOICE_LOG        _IOW('v', 2, struct hakios_voice_log)

/* where samples come from or go to */
enum voice_end {
	VOICE_BASEBAND = 1,     /* the Baseband Voice device's streams (routed) */
	VOICE_CODEC,            /* the codec's output (receiver, headphones) / the microphone (direct) */
	VOICE_SPEAKER,          /* the speaker's output (direct) */
};

void voice_init(void (*say)(const char *format, ...));
/*
 * The far end's voice for `frames' frames of `channels' channels: added to `out' (or written, add false) on those channels
 * whose bit is set in `mask'. Returns true if anything was put.
 */
bool voice_downlink(enum voice_end end, int16_t *out, uint32_t frames, uint32_t channels, uint32_t mask, bool add);
/* Our voice: `frames' frames of `channels' channels, channel 0 taken. */
void voice_uplink(enum voice_end end, const int16_t *in, uint32_t frames, uint32_t channels);
/* What an output played, for the routed check: its peak over these frames (all channels). */
void voice_played(enum voice_end end, const int16_t *buf, uint32_t frames, uint32_t channels);

#endif
