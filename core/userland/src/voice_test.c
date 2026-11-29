/*
 * voice_test SECONDS (b1v181): a test of a VoLTE call's voice path without the audio server, for the kernel's self-test
 * calls (boot-arg s10_vt: otherwise it does nothing at once). It waits up to SECONDS for a call on
 * /dev/hakios-voice, then for 25 s takes the far end's payloads and decodes them as the audio plug-in does
 * (voice_amr.cpp, on the phone's own CPU), and sends a 440 Hz tone of ours encoded in its place. It says what came: the
 * frames, how loud, and a hash of the first 300 frames' samples, to be compared with the host's decoding of the same
 * payloads (the kernel's "voice dump" lines).
 */
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "voice_amr.h"
#include "voice_call.h"

static void
say_stdout(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vprintf(format, ap);
	va_end(ap);
}

/*
 * b1v185: the microphone's samples as the kernel gives them, on /private/var for the host to look at. TWRP cannot mount
 * HFS Plus and a new file's catalog may not reach the flash before the run's reset (b1v184's never did), so as klogd's
 * slots: 4096-byte blocks, each {"HKMICBLK", boot time, capture, block, samples, 0...} (32 bytes) then 2032 samples,
 * F_FULLFSYNC'd; the host finds them in the raw partition (tmp/micblk.py).
 */
static void
save(const char *path, const int16_t *pcm, size_t frames)
{
	static const size_t per = (4096 - 32) / 2;
	struct timeval boot = { 0 };
	size_t blen = sizeof(boot);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	uint32_t id = path[strlen(path) - 5];   /* (1, 2, l: the name's last letter) */
	size_t blocks = 0;

	sysctlbyname("kern.boottime", &boot, &blen, NULL, 0);
	for (size_t at = 0; fd >= 0 && at < frames; at += per, blocks++) {
		uint8_t blk[4096];
		uint32_t n = (uint32_t)(frames - at < per ? frames - at : per), h[6] = { (uint32_t)boot.tv_sec, id,
		    (uint32_t)blocks, n, 0, 0 };

		memset(blk, 0, sizeof(blk));
		memcpy(blk, "HKMICBLK", 8);
		memcpy(blk + 8, h, sizeof(h));
		memcpy(blk + 32, pcm + at, n * 2);
		if (write(fd, blk, sizeof(blk)) != (ssize_t)sizeof(blk)) {
			break;
		}
	}
	if (fd >= 0) {
		fcntl(fd, F_FULLFSYNC);
		close(fd);
	}
	printf("voice_test: %zu frames of the microphone to %s in %zu blocks%s\n", frames, path, blocks,
	    fd >= 0 ? "" : " (CANNOT BE WRITTEN)");
}

#define MIC_KEEP        (48000 * 25)
static int16_t mic_kept[MIC_KEEP];

static double
now_s(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int
main(int argc, char **argv)
{
	char args[1024] = "";
	size_t len = sizeof(args) - 1;
	int wait = argc > 1 ? atoi(argv[1]) : 120, fd = -1;
	struct hakios_voice_call c = { 0 };

	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0 || strstr(args, "s10_vt=") == NULL) {
		return 0;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	/*
	 * b1v183: the microphone, read as the audio server reads it (896 frames every 18.7 ms), twice for 8 s with 5 s
	 * between (the kernel stops the capture 3 s after a close): with s10_ab=1 the first capture is the old way, the
	 * second whole periods, and the kernel's "s10 mic:" lines count the frames read before WDMA1 wrote them
	 */
	{       /* (b1v185: every self test; s10_ab=1 also makes the kernel alternate how it reads, a capture each) */
		for (int round = 0; round < 2; round++) {
			int mic = open("/dev/hakios-mic", O_RDONLY | O_NONBLOCK);
			/*
			 * b1v186: a 997 Hz tone on the speaker meanwhile: on a clean sine every sample the link reads wrong stands
			 * out (the kernel alternates the bit clock's polarity a capture each with s10_ab=1)
			 */
			int spk = open("/dev/hakios-audio", O_WRONLY | O_NONBLOCK);
			long tph = 0;
			unsigned long long got = 0, reads = 0;
			int16_t buf[896];
			double m0 = now_s(), mnext = m0;

			if (mic < 0) {
				printf("voice_test: no /dev/hakios-mic\n");
				break;
			}
			while (now_s() - m0 < 8) {
				if (now_s() < mnext) {
					usleep(1000);
					continue;
				}
				mnext += 896.0 / 48000;
				for (int rep = 0; spk >= 0 && rep < (tph == 0 ? 3 : 1); rep++) {
					int16_t tone[896 * 2];

					for (int i = 0; i < 896; i++, tph++) {
						tone[2 * i] = tone[2 * i + 1] = (int16_t)(6000 * sin(2 * M_PI * 997 * tph / 48000.0));
					}
					(void)write(spk, tone, sizeof(tone));
				}
				ssize_t n = read(mic, buf, sizeof(buf));

				reads++;
				if (n > 0 && got + (unsigned long long)n / 2 <= MIC_KEEP) {
					memcpy(mic_kept + got, buf, (size_t)n);
				}
				got += n > 0 ? (unsigned long long)n / 2 : 0;
			}
			close(mic);
			if (spk >= 0) {
				close(spk);
			}
			save(round == 0 ? "/private/var/log/hakios-mic-1.raw" : "/private/var/log/hakios-mic-2.raw", mic_kept, got < MIC_KEEP ? got : MIC_KEEP);
			printf("voice_test: the microphone, capture %d: %llu reads, %llu frames\n", round + 1, reads, got);
			sleep(5);
		}
	}
	for (double end = now_s() + wait; now_s() < end; usleep(10000)) {
		if (fd < 0) {
			fd = open(HAKIOS_VOICE_DEVICE, O_RDWR | O_NONBLOCK);
		}
		if (fd >= 0 && ioctl(fd, HAKIOS_VOICE_GET_CALL, &c) == 0 && c.active) {
			break;
		}
	}
	if (!c.active) {
		printf("voice_test: no call in %d s\n", wait);
		return 1;
	}
	struct vamr *dec = vamr_open((int)c.wide, (int)c.octet, (int)c.mode), *enc = vamr_open((int)c.wide, (int)c.octet, (int)c.mode);

	if (dec == NULL || enc == NULL) {
		printf("voice_test: the codec cannot be opened\n");
		return 1;
	}
	int S = vamr_samples(dec), rate = vamr_rate(dec);
	unsigned long long payloads = 0, frames = 0, bad = 0, sent = 0, refused = 0, loud = 0, zc = 0, zn = 0;
	unsigned hash = 2166136261u;
	int peak = 0;
	double t0 = now_s(), next = t0, enc_time = 0, dec_time = 0;
	long phase = 0;

	/* (b1v184: and the microphone during the call: the radio sends every 20 ms -- does it get into it?) */
	int mic = open("/dev/hakios-mic", O_RDONLY | O_NONBLOCK);
	size_t mic_got = 0;

	printf("voice_test: a call: %s %s mode %u payload type %u\n", c.wide ? "AMR-WB" : "AMR", c.octet ? "octet-aligned" :
	    "bandwidth-efficient", c.mode, c.pt);
	while (now_s() - t0 < 25) {
		uint8_t buf[2048];
		ssize_t got;
		struct hakios_voice_call now;

		if (ioctl(fd, HAKIOS_VOICE_GET_CALL, &now) == 0 && (!now.active || now.generation != c.generation)) {
			printf("voice_test: the call's voice ended or changed after %.1f s\n", now_s() - t0);
			break;
		}
		while ((got = read(fd, buf, sizeof(buf))) > 0) {
			for (ssize_t at = 0; at + 4 <= got; ) {
				unsigned l = buf[at] | buf[at + 1] << 8;
				int16_t pcm[320 * 4];

				if (at + 4 + (ssize_t)l > got) {
					break;
				}
				double d0 = now_s();
				int n = vamr_decode(dec, buf + at + 4, l, pcm, 4);

				dec_time += now_s() - d0;
				payloads++;
				bad += n < 0;
				for (int f = 0; f < n; f++, frames++) {
					double e = 0;

					for (int i = 0; i < S; i++) {
						int16_t v = pcm[f * S + i];

						if (frames < 300) {
							hash = (hash ^ (uint16_t)v) * 16777619u;
						}
						peak = abs(v) > peak ? abs(v) : peak;
						e += (double)v * v;
					}
					if (sqrt(e / S) > 1000) {
						loud++;
						for (int i = 1; i < S; i++) {
							zc += (pcm[f * S + i] < 0) != (pcm[f * S + i - 1] < 0);
						}
						zn += (unsigned long long)S - 1;
					}
				}
				at += 4 + l;
			}
		}
		/* b1v185: a key 8 s in, as CallKit's keypad would give it (the kernel sends it as DTMF) */
		static int keyed;

		if (!keyed && now_s() - t0 >= 8) {
			keyed = 1;
			printf("voice_test: the key \"1\" pressed: %s\n", sysctlbyname("kern.hakios.cellular_dtmf", NULL, NULL, "1", 2) == 0 ?
			    "taken" : "REFUSED");
		}
		/* ours: 20 ms of the tone, every 20 ms */
		if (now_s() >= next) {
			int16_t tone[320];
			uint8_t pl[64];

			next += 0.02;
			for (int i = 0; i < S; i++, phase++) {
				tone[i] = (int16_t)(8000 * sin(2 * M_PI * 440 * phase / rate));
			}
			double e0 = now_s();
			int n = vamr_encode(enc, tone, pl);

			enc_time += now_s() - e0;
			if (n > 0 && write(fd, pl, (size_t)n) == n) {
				sent++;
			} else {
				refused++;
			}
		}
		if (mic >= 0 && mic_got < MIC_KEEP) {
			ssize_t m = read(mic, mic_kept + mic_got, (MIC_KEEP - mic_got) * 2);

			mic_got += m > 0 ? (size_t)m / 2 : 0;
		}
		usleep(5000);
	}
	printf("voice_test: %llu payloads, %llu frames (%llu bad payloads), peak %d, %llu loud frames, zero-crossing rate %.3f; "
	    "hash of the first 300 frames %08x; %llu of ours sent, %llu refused; decoding %.2f ms, encoding %.2f ms a frame\n",
	    payloads, frames, bad, peak, loud, zn ? (double)zc / zn : 0, hash, sent, refused,
	    frames ? dec_time * 1000 / frames : 0, sent ? enc_time * 1000 / sent : 0);
	vamr_close(dec);
	vamr_close(enc);
	close(fd);
	if (mic >= 0) {
		close(mic);
		save("/private/var/log/hakios-mic-call.raw", mic_kept, mic_got);
	}
	/*
	 * b1v183: then the plug-in's own path (voice_call.c) as the audio server would drive it with the speaker on: 512
	 * frames a cycle, the far end mixed into the speaker's output, the microphone its echo (90 ms late, half as loud)
	 * -- the echo canceller's work on this CPU, timed
	 */
	voice_init(say_stdout);
	static int16_t played[48000 * 2];
	unsigned pw = 0;
	double worst = 0, total = 0, t1 = now_s(), due = t1;
	int cycles = 0;

	while (now_s() - t1 < 15) {
		int16_t sp[512 * 2], mic[512];

		if (now_s() < due) {
			usleep(1000);
			continue;
		}
		due += 512.0 / 48000;
		memset(sp, 0, sizeof(sp));
		double c0 = now_s();

		voice_played(VOICE_SPEAKER, sp, 512, 2);
		voice_downlink(VOICE_SPEAKER, sp, 512, 2, 3, true);
		for (int i = 0; i < 512; i++, pw++) {
			played[pw % 96000] = sp[2 * i];
			mic[i] = pw >= 4320 ? (int16_t)(played[(pw - 4320) % 96000] / 2) : 0;
		}
		voice_uplink(VOICE_CODEC, mic, 512, 1);
		double dt = now_s() - c0;

		total += dt;
		worst = dt > worst ? dt : worst;
		cycles++;
	}
	printf("voice_test: the plug-in's path: %d cycles of 512 frames (10.7 ms), %.3f ms each on average, %.3f ms at most\n",
	    cycles, cycles ? total * 1000 / cycles : 0, worst * 1000);
	return 0;
}
