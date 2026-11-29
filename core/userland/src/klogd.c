/*
 * The kernel's log kept on the flash while the run goes on, so that a run ended by the keys (a cold reset: RAM and the
 * pstore are gone, and with ufs=3 the loader writes no log to the ESP while the kernel's own UFS driver has the storage)
 * still leaves it behind. As exynos-woa's S10eAgent does under Windows: what is wanted is collected from inside the
 * running system, through the storage driver that is working, not from RAM after a reset.
 *
 * Every SECONDS (10 by default), and every second once a shutdown has begun (launchd's SIGTERM, or the kernel's "hakios: shutdown:" line), the kernel's message buffer
 * (proc_kmsgbuf; made 1 MB first: kern.msgbuf) goes into one slot of /private/var/log/hakios-klog.ring: 16 slots of
 * 256 KB, written in turn, each "HKLOGSLOT seq=N up=S len=L\n" then the text, written in place (the file is made once,
 * all its blocks allocated) and F_FULLFSYNC'd. From TWRP, which cannot mount HFS Plus: install-twrp.sh klog reads the
 * data volume's blocks, finds the slot with the highest seq and prints it.
 *
 *   usage: klogd [SECONDS]
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

int proc_kmsgbuf(void *buffer, uint32_t buffersize);

#define RING_PATH   "/private/var/log/hakios-klog.ring"
#define SLOT_SIZE   (256u << 10)
#define SLOTS       16u
#define HEAD_ROOM   128u

static volatile sig_atomic_t stop;
static char *slot;
static char *kbuf;
static int fd = -1;
static unsigned seq;

static void
on_term(int sig)
{
	(void)sig;
	stop = 1;
}

/* the highest seq already in the ring (the next boot goes on after it) */
static unsigned
ring_last_seq(void)
{
	unsigned best = 0;
	char head[64];

	for (unsigned i = 0; i < SLOTS; i++) {
		unsigned s;

		memset(head, 0, sizeof(head));
		if (pread(fd, head, sizeof(head) - 1, (off_t)i * SLOT_SIZE) > 0 && sscanf(head, "HKLOGSLOT seq=%u", &s) == 1 &&
		    s > best) {
			best = s;
		}
	}
	return best;
}

static int
ring_open(void)
{
	struct stat st;

	mkdir("/private/var/log", 0755);
	fd = open(RING_PATH, O_RDWR | O_CREAT, 0644);
	if (fd < 0) {
		printf("klogd: %s: %s\n", RING_PATH, strerror(errno));
		return -1;
	}
	if (fstat(fd, &st) == 0 && st.st_size != (off_t)SLOT_SIZE * SLOTS) {
		/* made once, every block written: the slots are then overwritten where they are */
		memset(slot, 0, SLOT_SIZE);
		for (unsigned i = 0; i < SLOTS; i++) {
			if (pwrite(fd, slot, SLOT_SIZE, (off_t)i * SLOT_SIZE) != (ssize_t)SLOT_SIZE) {
				printf("klogd: %s: could not be made (%s)\n", RING_PATH, strerror(errno));
				return -1;
			}
		}
		fcntl(fd, F_FULLFSYNC);
		printf("klogd: %s made (%u slots of %u KB)\n", RING_PATH, SLOTS, SLOT_SIZE >> 10);
	}
	fcntl(fd, F_NOCACHE, 1);
	seq = ring_last_seq();
	return 0;
}

static void
ring_write(const char *why)
{
	struct timespec up;
	int n = proc_kmsgbuf(kbuf, 1u << 20), head;
	uint32_t keep;

	clock_gettime(CLOCK_UPTIME_RAW, &up);
	if (n < 0) {
		n = 0;
	}
	keep = (uint32_t)n;
	while (keep > 0 && kbuf[keep - 1] == 0) {
		keep--;
	}
	seq++;
	head = snprintf(slot, HEAD_ROOM, "HKLOGSLOT seq=%u up=%ld len=%u why=%s\n", seq, (long)up.tv_sec,
	    keep > SLOT_SIZE - HEAD_ROOM ? SLOT_SIZE - HEAD_ROOM : keep, why);
	memset(slot + head, ' ', HEAD_ROOM - head);
	slot[HEAD_ROOM - 1] = '\n';
	if (keep > SLOT_SIZE - HEAD_ROOM) {
		/* the newest part, where the message buffer is longer than a slot */
		memcpy(slot + HEAD_ROOM, kbuf + keep - (SLOT_SIZE - HEAD_ROOM), SLOT_SIZE - HEAD_ROOM);
	} else {
		memcpy(slot + HEAD_ROOM, kbuf, keep);
		memset(slot + HEAD_ROOM + keep, 0, SLOT_SIZE - HEAD_ROOM - keep);
	}
	if (pwrite(fd, slot, SLOT_SIZE, (off_t)((seq - 1) % SLOTS) * SLOT_SIZE) != (ssize_t)SLOT_SIZE) {
		printf("klogd: slot %u not written: %s\n", (seq - 1) % SLOTS, strerror(errno));
		return;
	}
	fcntl(fd, F_FULLFSYNC);
}

int
main(int argc, char **argv)
{
	unsigned seconds = argc > 1 ? (unsigned)atoi(argv[1]) : 10;
	int size = 1 << 20;

	if (seconds == 0) {
		seconds = 10;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	slot = malloc(SLOT_SIZE);
	kbuf = malloc(1u << 20);
	if (slot == NULL || kbuf == NULL) {
		return 1;
	}
	/* (a bigger message buffer keeps the boot's first lines, the UFS driver's start among them) */
	if (sysctlbyname("kern.msgbuf", NULL, NULL, &size, sizeof(size)) != 0) {
		printf("klogd: kern.msgbuf not made 1 MB: %s\n", strerror(errno));
	}
	if (ring_open() != 0) {
		return 1;
	}
	signal(SIGTERM, on_term);
	/* (out of the job's process group: launchd ending the job at a shutdown does not take this with it) */
	setsid();
	printf("klogd: the kernel's log into %s every %u s (from seq %u)\n", RING_PATH, seconds, seq + 1);
	ring_write("start");
	while (!stop) {
		for (unsigned i = 0; i < seconds && !stop; i++) {
			int n;

			sleep(1);
			/* the kernel saying its shutdown has begun (bsd/dev/hakios.platform.c): from now on every second */
			n = proc_kmsgbuf(kbuf, 1u << 20);
			if (n > 0 && memmem(kbuf, (size_t)n, "hakios: shutdown:", 17) != NULL) {
				stop = 2;
			}
		}
		ring_write(stop == 1 ? "SIGTERM" : stop == 2 ? "kernel shutdown" : "every");
	}
	/*
	 * A shutdown (launchd's SIGTERM): on every second until launchd's SIGKILL or the end, so that a shutdown that never ends
	 * (the S10: Settings > Shut Down did not) says how far it got
	 */
	for (;;) {
		sleep(1);
		ring_write("shutting down");
	}
}
