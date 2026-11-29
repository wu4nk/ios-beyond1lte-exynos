/*
 * A VoLTE call's voice in the audio plug-in (b1v181): see voice_call.h.
 */
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <stdint.h>

#include "speex/speex_echo.h"
#include "speex/speex_preprocess.h"
#include "voice_amr.h"
#include "voice_call.h"

#define RATE            48000
/*
 * the resampling filter's taps per phase. b1v185: 32 (was 16: a Blackman of 96 taps at 48 kHz has a 2.7 kHz transition,
 * so AMR's 8 kHz lost everything over ~2.2 kHz and got 4-5 kHz folded back -- muffled and harsh; AMR-WB's 48 taps were
 * worse, 5.5 kHz wide)
 */
#define TAPS            32
#define MAX_M           6               /* 48 kHz / 8 kHz */
#define DL_RING         16384           /* the far end's voice at 48 kHz: 341 ms; a power of two */
/*
 * b1v184: the far end's payloads wait in a jitter buffer by their frame index (the RTP timestamp, from the kernel) and
 * are decoded when their turn comes, the turn moving on with what is played. The user's calls were choppy ("tậm tịt"):
 * 4.4% of the frames lost on a -95..-105 dBm cell, and bunched, and the old buffer (decoded on arrival, silence when
 * empty, by the RTP sequence, so the far end's silence -- a SID every 160 ms -- looked like loss) ran dry 11 times in 16 s
 * and skipped 180 ms at once. Now a frame missing at its turn is the decoder's own (concealment after speech, comfort
 * noise after a SID), one that comes after its turn is dropped, and the delay follows the network: every 2 s the frames'
 * least lead over their turn is looked at -- under one frame, one more frame of delay (a concealed frame put in, up to
 * JB_MOST); over JB_SLACK frames, one less (a frame dropped where nothing came, else the oldest).
 */
#define JB_SLOTS        64
#define JB_START        3               /* frames of delay at first (60 ms) */
#define JB_MOST         12              /* 240 ms */
#define JB_SLACK        3
#define JB_WINDOW_MS    2000
#define SEEN_MS         100             /* an end asked within this is the one in use */

static void (*say_out)(const char *format, ...);
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int fd = -1;
static uint64_t fd_retry_ms, poll_ms;
static struct hakios_voice_call call;
static struct vamr *dec, *enc;
static unsigned m = MAX_M, samples = 160;
static float fir[MAX_M * TAPS];

/* the far end's voice: decoded, made 48 kHz, waiting to be played */
static float up_hist[TAPS];
static int16_t dl[DL_RING];
static uint32_t dl_w, dl_r;
static struct {
	bool have;
	uint16_t seq, len;
	uint8_t data[64];
} jb[JB_SLOTS];
static bool jb_started, last_quiet;
static uint16_t play_seq;
static int jb_delay, min_lead, jb_add, jb_drop;
static uint64_t jb_window_ms, n_added, n_dropped;
/* ours: made 8 or 16 kHz, a frame gathered, then encoded */
static float dn_buf[2 * MAX_M * TAPS];
static unsigned dn_pos, dn_phase, ul_n;
static int16_t ul[320];
/*
 * b1v183: the echo canceller (speexdsp). The far end's voice as it is mixed here (direct) goes into ref at 48 kHz, one
 * sample for every frame played (silence too: the two stay in step); the microphone's path takes one for each of its
 * samples, both made 8 or 16 kHz by the same filter, and the canceller has the pair a frame at a time. The speaker on, a
 * call without it echoed: the far end heard itself (the user, b1v182). Then the preprocessor: noise and what echo is left.
 */
#define REF_RING        16384
#define REF_MOST        14400           /* 300 ms ahead of the microphone at most */
static int16_t ref[REF_RING];
static uint32_t ref_w, ref_r;
static float dr_buf[2 * MAX_M * TAPS];
static int16_t ul_ref[320];
static SpeexEchoState *aec;
static SpeexPreprocessState *pre;
static uint64_t n_aec_frames, n_ref_skipped;

/* which ends are in use, and the routed checks */
static uint64_t down_seen[4], up_seen[4];
static bool direct_down, direct_up;
static uint64_t win_ms;
static int win_far, win_played, win_mic, win_bb_up;
static int said_route_down, said_route_up;
/* counts for this call */
static uint64_t n_payloads, n_frames, n_concealed, n_late, n_lost, n_sent, n_bad;
static int far_peak;

static uint64_t
now_ms(void)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return mach_absolute_time() * tb.numer / tb.denom / 1000000;
}

static const char *
end_name(int end)
{
	return end == VOICE_BASEBAND ? "the Baseband Voice device" : end == VOICE_CODEC ? "the codec (receiver / microphone)" :
	       "the speaker";
}

/* b1v183: a line to the plug-in's log and the kernel's (the plug-in's own is lost with a reset) */
static void
say(const char *format, ...)
{
	struct hakios_voice_log l;
	va_list ap;

	va_start(ap, format);
	vsnprintf(l.text, sizeof(l.text), format, ap);
	va_end(ap);
	if (say_out != NULL) {
		say_out("%s", l.text);
	}
	if (fd >= 0) {
		size_t n = strlen(l.text);

		if (n > 0 && l.text[n - 1] == '\n') {
			l.text[n - 1] = 0;
		}
		(void)ioctl(fd, HAKIOS_VOICE_LOG, &l);
	}
}

void
voice_init(void (*logger)(const char *format, ...))
{
	say_out = logger;
}

/* a low-pass for 48 kHz <-> 48/m kHz: a windowed sinc, its cut at 0.46 of the low rate */
static void
design(unsigned factor)
{
	unsigned n = factor * TAPS;
	double fc = 0.46 / factor, sum = 0;

	for (unsigned i = 0; i < n; i++) {
		double t = i - (n - 1) / 2.0, x = 2 * fc * t;
		double s = t == 0 ? 2 * fc : sin(M_PI * x) / (M_PI * t);
		double w = 0.42 - 0.5 * cos(2 * M_PI * i / (n - 1)) + 0.08 * cos(4 * M_PI * i / (n - 1));

		fir[i] = (float)(s * w);
		sum += fir[i];
	}
	for (unsigned i = 0; i < n; i++) {
		fir[i] = (float)(fir[i] / sum);
	}
}

static void
call_ended(void)
{
	if (dec != NULL) {
		say("hakios: voice: the call ends: far end %llu payloads, %llu frames, %llu LOST, %llu late, %llu bad, peak %d; "
		    "%llu sent\n", n_payloads, n_frames, n_lost, n_late, n_bad, far_peak, n_sent);
		say("hakios: voice: jitter: %llu turns concealed (lost or silence), delay %d frames at the end, %llu put in, "
		    "%llu taken out; far end %s, ours %s\n", n_concealed, jb_delay, n_added, n_dropped,
		    direct_down ? "mixed here" : "routed", direct_up ? "the microphone's" : "routed");
		say("hakios: voice: echo canceller: %llu frames, %llu reference samples skipped\n", n_aec_frames, n_ref_skipped);
	}
	if (aec != NULL) {
		speex_echo_state_destroy(aec);
	}
	if (pre != NULL) {
		speex_preprocess_state_destroy(pre);
	}
	aec = NULL;
	pre = NULL;
	vamr_close(dec);
	vamr_close(enc);
	dec = enc = NULL;
}

static void
call_begins(void)
{
	call_ended();
	dec = vamr_open((int)call.wide, (int)call.octet, (int)call.mode);
	enc = vamr_open((int)call.wide, (int)call.octet, (int)call.mode);
	m = call.wide ? 3 : 6;
	samples = call.wide ? 320 : 160;
	design(m);
	memset(up_hist, 0, sizeof(up_hist));
	memset(dn_buf, 0, sizeof(dn_buf));
	memset(dr_buf, 0, sizeof(dr_buf));
	dn_pos = dn_phase = ul_n = 0;
	ref_w = ref_r = 0;
	n_aec_frames = n_ref_skipped = 0;
	{
		/* a 250 ms tail: our own way to the speaker and back from the microphone is about 90 ms of it */
		int rate = call.wide ? 16000 : 8000, on = 1, noise = -20, echo = -40, echo_active = -15;

		aec = speex_echo_state_init((int)samples, rate / 4);
		pre = speex_preprocess_state_init((int)samples, rate);
		if (aec != NULL && pre != NULL) {
			speex_echo_ctl(aec, SPEEX_ECHO_SET_SAMPLING_RATE, &rate);
			speex_preprocess_ctl(pre, SPEEX_PREPROCESS_SET_ECHO_STATE, aec);
			speex_preprocess_ctl(pre, SPEEX_PREPROCESS_SET_DENOISE, &on);
			speex_preprocess_ctl(pre, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &noise);
			speex_preprocess_ctl(pre, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS, &echo);
			speex_preprocess_ctl(pre, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS_ACTIVE, &echo_active);
		}
	}
	dl_w = dl_r = 0;
	memset(jb, 0, sizeof(jb));
	jb_started = false;
	jb_delay = JB_START;
	min_lead = 1000;
	jb_add = jb_drop = 0;
	jb_window_ms = now_ms();
	n_added = n_dropped = 0;
	direct_down = direct_up = false;
	said_route_down = said_route_up = 0;
	win_ms = now_ms();
	win_far = win_played = win_mic = win_bb_up = 0;
	n_payloads = n_frames = n_concealed = n_late = n_lost = n_sent = n_bad = 0;
	last_quiet = true;
	far_peak = 0;
	say("hakios: voice: a call's voice: %s, %s, mode %u, payload type %u%s%s\n", call.wide ? "AMR-WB" : "AMR",
	    call.octet ? "octet-aligned" : "bandwidth-efficient", call.mode, call.pt,
	    dec && enc ? "" : " (the codec cannot be opened: no voice)", aec && pre ? "" : " (no echo canceller)");
}

/* a payload whose (last) frame is no speech: SID or NO_DATA (RFC 4867's table of contents) */
static bool
quiet_payload(const uint8_t *p, unsigned len)
{
	unsigned ft;

	if (call.octet) {
		unsigned i = 1;

		while (i < len && (p[i] & 0x80)) {
			i++;
		}
		ft = i < len ? (p[i] >> 3) & 15 : 15;
	} else {
		unsigned pos = 4;

		for (;;) {
			unsigned b = 0;

			if ((pos + 6 + 7) / 8 > len) {
				return true;
			}
			for (unsigned j = 0; j < 6; j++, pos++) {
				b = b << 1 | ((p[pos >> 3] >> (7 - (pos & 7))) & 1);
			}
			ft = (b >> 1) & 15;
			if (!(b & 0x20)) {
				break;
			}
		}
	}
	return ft == 15 || ft == (call.wide ? 9u : 8u);
}

/* one decoded frame (8 or 16 kHz) to the 48 kHz ring */
static void
push_frame(const int16_t *pcm)
{
	for (unsigned i = 0; i < samples; i++) {
		int v = pcm[i] < 0 ? -pcm[i] : pcm[i];

		far_peak = v > far_peak ? v : far_peak;
		win_far = v > win_far ? v : win_far;
		memmove(up_hist + 1, up_hist, (TAPS - 1) * sizeof(float));
		up_hist[0] = pcm[i];
		for (unsigned p = 0; p < m; p++) {
			float y = 0;

			for (unsigned k = 0; k < TAPS; k++) {
				y += fir[p + k * m] * up_hist[k];
			}
			y *= (float)m;
			dl[dl_w++ % DL_RING] = (int16_t)(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
		}
	}
}

/* the device: the call it carries, and what has come from the far end */
static void
pump(uint64_t now)
{
	if (fd < 0) {
		if (now < fd_retry_ms) {
			return;
		}
		fd = open(HAKIOS_VOICE_DEVICE, O_RDWR | O_NONBLOCK);
		if (fd < 0) {
			fd_retry_ms = now + 5000;
			return;
		}
	}
	if (now - poll_ms >= 10) {
		struct hakios_voice_call c;

		poll_ms = now;
		if (ioctl(fd, HAKIOS_VOICE_GET_CALL, &c) == 0 && c.generation != call.generation) {
			call = c;
			if (c.active) {
				call_begins();
			} else {
				call_ended();
			}
		}
	}
	if (!call.active || dec == NULL) {
		return;
	}
	uint8_t buf[2048];
	ssize_t got;

	while ((got = read(fd, buf, sizeof(buf))) > 0) {
		for (ssize_t at = 0; at + 4 <= got; ) {
			unsigned len = buf[at] | buf[at + 1] << 8;
			uint16_t seq = (uint16_t)(buf[at + 2] | buf[at + 3] << 8);

			if (at + 4 + (ssize_t)len > got) {
				break;
			}
			n_payloads++;
			if (!jb_started) {
				/* the first: its turn JB_START frames from now */
				play_seq = (uint16_t)(seq - jb_delay);
				jb_started = true;
			}
			int lead = (int16_t)(uint16_t)(seq - play_seq);

			min_lead = lead < min_lead ? lead : min_lead;
			if (lead < 0) {
				n_late++;               /* its turn has gone */
			} else if (len <= sizeof(jb[0].data) && lead < JB_SLOTS) {
				unsigned k = seq % JB_SLOTS;

				jb[k].have = true;
				jb[k].seq = seq;
				jb[k].len = (uint16_t)len;
				memcpy(jb[k].data, buf + at + 4, len);
			}
			at += 4 + len;
		}
		if (got < (ssize_t)sizeof(buf) - 256) {
			break;
		}
	}
}

/* every second of a routed call: is what the audio server does with it heard? */
static void
check(uint64_t now)
{
	if (now - win_ms < 1000) {
		return;
	}
	if (!direct_down && now - down_seen[VOICE_BASEBAND] < SEEN_MS && win_far > 1500 && win_played < win_far / 50) {
		direct_down = true;
		/* (what the canceller learnt of a reference that never played is wrong now) */
		if (aec != NULL) {
			speex_echo_state_reset(aec);
		}
		ref_r = ref_w;
		say("hakios: voice: the audio server plays nothing of the far end (peak %d of its %d): mixed here instead\n",
		    win_played, win_far);
	}
	if (!direct_up && now - up_seen[VOICE_BASEBAND] < SEEN_MS && win_mic > 1500 && win_bb_up < 30) {
		direct_up = true;
		say("hakios: voice: the audio server's uplink is silence (peak %d, the microphone's %d): the microphone's instead\n",
		    win_bb_up, win_mic);
	}
	win_ms = now;
	win_far = win_played = win_mic = win_bb_up = 0;
}

/* the next turn's frame(s) into the 48 kHz ring */
static void
jb_next(uint64_t now)
{
	int16_t pcm[320 * 4];
	unsigned k = play_seq % JB_SLOTS;
	bool here = jb[k].have && jb[k].seq == play_seq;

	if (now - jb_window_ms >= JB_WINDOW_MS) {
		/* (no frame in the window at all: the far end silent without SIDs; nothing learnt) */
		if (min_lead < 1 && jb_delay < JB_MOST) {
			jb_add += 1 - min_lead < 3 ? 1 - min_lead : 3;
			jb_add = jb_delay + jb_add > JB_MOST ? JB_MOST - jb_delay : jb_add;
		} else if (min_lead != 1000 && min_lead > JB_SLACK && jb_delay > 1) {
			jb_drop = 1;
		}
		min_lead = 1000;
		jb_window_ms = now;
	}
	if (jb_add > 0) {
		/* one frame more of delay: the turn waits, a concealed frame plays */
		jb_add--;
		jb_delay++;
		n_added++;
		vamr_conceal(dec, pcm);
		push_frame(pcm);
		return;
	}
	if (jb_drop > 0 && !here) {
		/* one frame less: a turn with nothing skipped */
		jb_drop--;
		jb_delay--;
		n_dropped++;
		play_seq++;
		k = play_seq % JB_SLOTS;
		here = jb[k].have && jb[k].seq == play_seq;
	}
	if (here) {
		int frames = vamr_decode(dec, jb[k].data, jb[k].len, pcm, 4);

		jb[k].have = false;
		last_quiet = quiet_payload(jb[k].data, jb[k].len);
		if (frames <= 0) {
			n_bad += frames < 0;
			vamr_conceal(dec, pcm);
			frames = 1;
		}
		for (int i = 0; i < frames; i++) {
			push_frame(pcm + i * (int)samples);
			n_frames++;
		}
		play_seq = (uint16_t)(play_seq + frames);
		return;
	}
	/* nothing at its turn: lost, late, or the far end's silence (after a SID or NO_DATA) -- the decoder's own */
	vamr_conceal(dec, pcm);
	push_frame(pcm);
	n_concealed++;
	n_lost += !last_quiet;
	play_seq++;
}

bool
voice_downlink(enum voice_end end, int16_t *out, uint32_t frames, uint32_t channels, uint32_t mask, bool add)
{
	uint64_t now = now_ms();
	bool put = false;

	pthread_mutex_lock(&lock);
	pump(now);
	if (!call.active || dec == NULL) {
		goto done;
	}
	if (end != VOICE_CODEC || mask != 0) {
		down_seen[end] = now;
	}
	check(now);
	int owner = !direct_down && now - down_seen[VOICE_BASEBAND] < SEEN_MS ? VOICE_BASEBAND :
	    now - down_seen[VOICE_CODEC] < SEEN_MS ? VOICE_CODEC : VOICE_SPEAKER;

	if ((int)end != owner || (end == VOICE_CODEC && mask == 0)) {
		goto done;
	}
	if (said_route_down != owner) {
		said_route_down = owner;
		say("hakios: voice: the far end's voice goes to %s\n", end_name(owner));
	}
	/* frames decoded as they are wanted (once the first has come) */
	while (jb_started && dl_w - dl_r < frames) {
		jb_next(now);
	}
	uint32_t avail = dl_w - dl_r, n = avail < frames ? avail : frames;

	{
		/*
		 * the echo canceller's reference: what plays now, silence included -- given to the audio server too (routed,
		 * b1v183: the user's calls went that way, and the far end still heard itself: the server's own echo cancelling
		 * is not enough), its uplink then cancelled here as well
		 */
		for (uint32_t i = 0; i < frames; i++) {
			ref[ref_w++ % REF_RING] = i < n ? dl[(dl_r + i) % DL_RING] : 0;
		}
		if (ref_w - ref_r > REF_MOST) {
			n_ref_skipped += ref_w - ref_r - REF_MOST;
			ref_r = ref_w - REF_MOST;
		}
	}
	for (uint32_t i = 0; i < n; i++) {
		int v = dl[dl_r++ % DL_RING];

		for (uint32_t c = 0; c < channels; c++) {
			if (mask & (1u << c)) {
				int s = (add ? out[i * channels + c] : 0) + v;

				out[i * channels + c] = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
			}
		}
	}
	put = n > 0;
done:
	pthread_mutex_unlock(&lock);
	return put;
}

void
voice_played(enum voice_end end, const int16_t *buf, uint32_t frames, uint32_t channels)
{
	int peak = 0;

	if (!call.active || end == VOICE_BASEBAND) {
		return;
	}
	for (uint32_t i = 0; i < frames * channels; i++) {
		int v = buf[i] < 0 ? -buf[i] : buf[i];

		peak = v > peak ? v : peak;
	}
	pthread_mutex_lock(&lock);
	win_played = peak > win_played ? peak : win_played;
	pthread_mutex_unlock(&lock);
}

void
voice_uplink(enum voice_end end, const int16_t *in, uint32_t frames, uint32_t channels)
{
	uint64_t now = now_ms();
	int peak = 0;

	pthread_mutex_lock(&lock);
	pump(now);
	if (!call.active || enc == NULL || fd < 0) {
		goto done;
	}
	for (uint32_t i = 0; i < frames; i++) {
		int v = in[i * channels] < 0 ? -in[i * channels] : in[i * channels];

		peak = v > peak ? v : peak;
	}
	if (end == VOICE_BASEBAND) {
		win_bb_up = peak > win_bb_up ? peak : win_bb_up;
	} else {
		win_mic = peak > win_mic ? peak : win_mic;
	}
	up_seen[end] = now;
	check(now);
	int owner = !direct_up && now - up_seen[VOICE_BASEBAND] < SEEN_MS ? VOICE_BASEBAND : VOICE_CODEC;

	if ((int)end != owner) {
		goto done;
	}
	if (said_route_up != owner) {
		said_route_up = owner;
		say("hakios: voice: our voice comes from %s\n", end_name(owner));
	}
	unsigned n = m * TAPS;

	for (uint32_t i = 0; i < frames; i++) {
		int16_t rv = 0;

		if (ref_w != ref_r) {
			rv = ref[ref_r++ % REF_RING];
		}
		dn_pos = (dn_pos + n - 1) % n;
		dn_buf[dn_pos] = dn_buf[dn_pos + n] = in[i * channels];
		dr_buf[dn_pos] = dr_buf[dn_pos + n] = rv;
		if (++dn_phase < m) {
			continue;
		}
		dn_phase = 0;
		float y = 0, yr = 0;

		for (unsigned j = 0; j < n; j++) {
			y += fir[j] * dn_buf[dn_pos + j];
			yr += fir[j] * dr_buf[dn_pos + j];
		}
		ul_ref[ul_n] = (int16_t)(yr > 32767 ? 32767 : yr < -32768 ? -32768 : yr);
		ul[ul_n++] = (int16_t)(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
		if (ul_n == samples) {
			uint8_t payload[64];
			int len;

			if (aec != NULL && pre != NULL) {
				int16_t clean[320];

				speex_echo_cancellation(aec, ul, ul_ref, clean);
				speex_preprocess_run(pre, clean);
				memcpy(ul, clean, samples * sizeof(int16_t));
				n_aec_frames++;
			}
			len = vamr_encode(enc, ul, payload);

			ul_n = 0;
			if (len > 0 && write(fd, payload, (size_t)len) == len) {
				if (n_sent++ == 0) {
					say("hakios: voice: our first payload sent (%d bytes)\n", len);
				}
			}
		}
	}
done:
	pthread_mutex_unlock(&lock);
}
