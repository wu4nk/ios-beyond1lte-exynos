/*
 * A VoLTE call's voice in the audio plug-in (b1v181): see voice_call.h.
 */
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "voice_amr.h"
#include "voice_call.h"

#define RATE            48000
#define TAPS            16              /* the resampling filter's taps per phase */
#define MAX_M           6               /* 48 kHz / 8 kHz */
#define DL_RING         16384           /* the far end's voice at 48 kHz: 341 ms; a power of two */
#define DL_PRIME        3840            /* 80 ms gathered before it plays (and after it ran dry) */
#define DL_MOST         11520           /* 240 ms: more than this waiting, and the oldest is skipped */
#define SEEN_MS         100             /* an end asked within this is the one in use */

static void (*say)(const char *format, ...);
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
static bool dl_primed, have_seq;
static uint16_t last_seq;
/* ours: made 8 or 16 kHz, a frame gathered, then encoded */
static float dn_buf[2 * MAX_M * TAPS];
static unsigned dn_pos, dn_phase, ul_n;
static int16_t ul[320];

/* which ends are in use, and the routed checks */
static uint64_t down_seen[4], up_seen[4];
static bool direct_down, direct_up;
static uint64_t win_ms;
static int win_far, win_played, win_mic, win_bb_up;
static int said_route_down, said_route_up;
/* counts for this call */
static uint64_t n_payloads, n_frames, n_concealed, n_late, n_dry, n_skipped, n_sent, n_bad;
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

void
voice_init(void (*logger)(const char *format, ...))
{
	say = logger;
}

/* a low-pass for 48 kHz <-> 48/m kHz: a windowed sinc, its cut at 0.45 of the low rate */
static void
design(unsigned factor)
{
	unsigned n = factor * TAPS;
	double fc = 0.45 / factor, sum = 0;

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
	if (dec != NULL && say != NULL) {
		say("hakios: voice: the call's voice ends: %llu payloads (%llu frames, %llu concealed, %llu late, %llu bad) from the "
		    "far end, peak %d; %llu sent; ran dry %llu times, %llu samples skipped; the far end's voice %s, ours %s\n",
		    n_payloads, n_frames, n_concealed, n_late, n_bad, far_peak, n_sent, n_dry, n_skipped,
		    direct_down ? "mixed here" : "routed", direct_up ? "the microphone's" : "routed");
	}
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
	dn_pos = dn_phase = ul_n = 0;
	dl_w = dl_r = 0;
	dl_primed = have_seq = false;
	direct_down = direct_up = false;
	said_route_down = said_route_up = 0;
	win_ms = now_ms();
	win_far = win_played = win_mic = win_bb_up = 0;
	n_payloads = n_frames = n_concealed = n_late = n_dry = n_skipped = n_sent = n_bad = 0;
	far_peak = 0;
	if (say != NULL) {
		say("hakios: voice: a call's voice: %s, %s, mode %u, payload type %u%s\n", call.wide ? "AMR-WB" : "AMR",
		    call.octet ? "octet-aligned" : "bandwidth-efficient", call.mode, call.pt,
		    dec && enc ? "" : " (the codec cannot be opened: no voice)");
	}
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
	if (dl_w - dl_r > DL_MOST) {
		n_skipped += dl_w - dl_r - DL_PRIME;
		dl_r = dl_w - DL_PRIME;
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
			int16_t pcm[320 * 4];

			if (at + 4 + (ssize_t)len > got) {
				break;
			}
			uint16_t gap = (uint16_t)(seq - last_seq);

			if (have_seq && (gap == 0 || gap > 0x8000)) {
				n_late++;
			} else {
				if (have_seq && gap >= 2 && gap < 10) {
					for (unsigned i = 1; i < gap; i++) {
						vamr_conceal(dec, pcm);
						push_frame(pcm);
						n_concealed++;
					}
				}
				have_seq = true;
				last_seq = seq;
				int frames = vamr_decode(dec, buf + at + 4, len, pcm, 4);

				n_payloads++;
				if (frames < 0) {
					n_bad++;
				}
				for (int i = 0; i < frames; i++) {
					push_frame(pcm + i * (int)samples);
					n_frames++;
				}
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
	uint32_t avail = dl_w - dl_r;

	if (!dl_primed) {
		if (avail < DL_PRIME) {
			goto done;
		}
		dl_primed = true;
	}
	uint32_t n = avail < frames ? avail : frames;

	if (n < frames) {
		n_dry++;
		dl_primed = false;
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
		dn_pos = (dn_pos + n - 1) % n;
		dn_buf[dn_pos] = dn_buf[dn_pos + n] = in[i * channels];
		if (++dn_phase < m) {
			continue;
		}
		dn_phase = 0;
		float y = 0;

		for (unsigned j = 0; j < n; j++) {
			y += fir[j] * dn_buf[dn_pos + j];
		}
		ul[ul_n++] = (int16_t)(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
		if (ul_n == samples) {
			uint8_t payload[64];
			int len = vamr_encode(enc, ul, payload);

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
