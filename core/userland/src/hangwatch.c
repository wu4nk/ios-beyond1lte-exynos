/*
 * hangwatch: where SpringBoard's and backboardd's main threads are when the screen stops answering.
 *
 * The Galaxy S10, b1v126: the screen froze when Control Center's connectivity module was opened out, and the phone
 * was reset by its keys. Neither the kernel's log nor iOS's own (persisted 15 to 40 s late, so the last seconds before
 * a reset never reach the flash) said where SpringBoard was. This samples the main thread of each, every SECONDS
 * (default 2): its registers and its frames (the frame-pointer chain, read from the task), and when a main thread has
 * been on the same stack for HOLD seconds (default 4) the stack is written to /private/var/log/hakios-hang.log --
 * each distinct stack once per process, so an idle run loop costs one line -- and fsync'd at once, so the reset that
 * follows a hang cannot take it. With each process's first line, the shared cache's slide: the addresses are then
 * named offline against the dyld shared cache (dsc/img.py and the cache's symbols).
 *
 *   usage: hangwatch [PERIOD_MS [HOLD_MS]]     (500 and 2000 by default)
 *
 * Needs read ports of platform tasks: root, the entitlements in hangwatch.entitlements, and kern.hakios.relax_task_ports
 * (set here at start; b1v128-b1v129 got none and wrote nothing). When a main thread is held, every thread of that
 * process is written once (the main thread may wait on another's lock).
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
/* (libproc.h is not in the iOS SDK) */
#include <mach/mach.h>
#include <mach-o/dyld_images.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

int proc_listallpids(void *buffer, int buffersize);
int proc_name(int pid, void *buffer, uint32_t buffersize);

#define LOG_PATH        "/private/var/log/hakios-hang.log"
#define LOG_MOST        (512u << 10)
#define FRAMES          24
#define SEEN_MOST       512
#define THREADS_MOST    16

kern_return_t task_read_for_pid(mach_port_name_t target_tport, int pid, mach_port_name_t *t);

static const char *const watched[] = { "SpringBoard", "backboardd", "misd" };
#define WATCHED (sizeof(watched) / sizeof(watched[0]))

struct watch {
	pid_t pid;
	mach_port_t task;
	uint64_t last_sig;
	unsigned same;          /* samples in a row with the same stack */
	unsigned seen_count;
	uint64_t seen[SEEN_MOST];
	int slide_said, threads_said;
	unsigned samples, misses, thread_fails, state_fails;
	kern_return_t last_kr;
};

static struct watch w[WATCHED];
static int logfd = -1;

static double
uptime(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_UPTIME_RAW, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
put(const char *line)
{
	struct stat st;

	if (logfd < 0) {
		logfd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
		if (logfd < 0) {
			return;
		}
	}
	if (fstat(logfd, &st) == 0 && st.st_size > LOG_MOST) {
		close(logfd);
		logfd = open(LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (logfd < 0) {
			return;
		}
	}
	(void)write(logfd, line, strlen(line));
	(void)fsync(logfd);
	fputs(line, stdout);
	fflush(stdout);
}

static pid_t
find(const char *name)
{
	int n = proc_listallpids(NULL, 0);
	pid_t *pids;
	pid_t found = 0;

	if (n <= 0) {
		return 0;
	}
	pids = calloc((size_t)n + 32, sizeof(pid_t));
	if (pids == NULL) {
		return 0;
	}
	n = proc_listallpids(pids, (int)((n + 32) * sizeof(pid_t)));
	for (int i = 0; i < n; i++) {
		char got[64];

		if (pids[i] > 0 && proc_name(pids[i], got, sizeof(got)) > 0 && strcmp(got, name) == 0) {
			found = pids[i];
			break;
		}
	}
	free(pids);
	return found;
}

static int
read_task(mach_port_t task, uint64_t at, void *out, size_t n)
{
	vm_size_t got = 0;

	return vm_read_overwrite(task, (vm_address_t)at, n, (vm_address_t)(uintptr_t)out, &got) == KERN_SUCCESS && got == n ? 0 : -1;
}

static uint64_t
cache_slide(mach_port_t task)
{
	struct task_dyld_info info;
	mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
	struct dyld_all_image_infos all;

	if (task_info(task, TASK_DYLD_INFO, (task_info_t)&info, &count) != KERN_SUCCESS || info.all_image_info_addr == 0) {
		return 0;
	}
	memset(&all, 0, sizeof(all));
	if (read_task(task, info.all_image_info_addr, &all, sizeof(all)) != 0) {
		return 0;
	}
	return (uint64_t)all.sharedCacheSlide;
}


/*
 * A main thread asleep in its own run loop -- mach_msg2_trap at the top and CFRunLoopRunSpecific once below it -- is
 * idle, not hung. A run loop run inside a handler (a sync wait run as a nested loop) has it twice and is still said.
 * The shared cache is at one slide in every process, so the two addresses here are the target's too.
 */
static int
idle_stack(struct watch *x, const uint64_t *frames, unsigned n)
{
	static uint64_t trap, rls;
	static int looked;
	unsigned in_rls = 0;

	(void)x;
	if (!looked) {
		void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);

		looked = 1;
		trap = (uint64_t)(uintptr_t)dlsym(RTLD_DEFAULT, "mach_msg2_trap");
		rls = cf != NULL ? (uint64_t)(uintptr_t)dlsym(cf, "CFRunLoopRunSpecific") : 0;
	}
	if (trap == 0 || rls == 0 || n < 2 || frames[0] < trap || frames[0] > trap + 16) {
		return 0;
	}
	for (unsigned i = 1; i < n; i++) {
		in_rls += frames[i] > rls && frames[i] < rls + 0x600;
	}
	return in_rls == 1;
}

static void
sample(struct watch *x, const char *name, unsigned period, unsigned hold)
{
	thread_act_array_t threads = NULL;
	mach_msg_type_number_t count = 0;
	arm_thread_state64_t st;
	mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
	uint64_t frames[FRAMES], sig = 1469598103934665603ull, fp;
	unsigned n = 0;
	char line[1024];
	int len;

	if (x->pid == 0 || x->task == MACH_PORT_NULL) {
		x->pid = find(name);
		if (x->pid == 0) {
			x->misses++;
			return;
		}
		kern_return_t kr = task_read_for_pid(mach_task_self(), x->pid, &x->task);

		if (kr != KERN_SUCCESS) {
			kr = task_for_pid(mach_task_self(), x->pid, &x->task);
		}
		if (kr != KERN_SUCCESS) {
			static int said;

			if (said++ < 4) {
				snprintf(line, sizeof(line), "hangwatch: %.1f: no task port for %s[%d] (kr %d)\n", uptime(), name, x->pid, kr);
				put(line);
			}
			x->pid = 0;
			x->task = MACH_PORT_NULL;
			return;
		}
		x->same = 0;
		x->seen_count = 0;
		x->slide_said = 0;
		x->threads_said = 0;
		snprintf(line, sizeof(line), "hangwatch: %.1f: watching %s[%d]\n", uptime(), name, x->pid);
		put(line);
	}
	x->samples++;
	if ((x->last_kr = task_threads(x->task, &threads, &count)) != KERN_SUCCESS || count == 0) {
		x->thread_fails++;
		/* gone (a respring): found again next time */
		mach_port_deallocate(mach_task_self(), x->task);
		x->task = MACH_PORT_NULL;
		x->pid = 0;
		return;
	}
	if ((x->last_kr = thread_get_state(threads[0], ARM_THREAD_STATE64, (thread_state_t)&st, &sc)) != KERN_SUCCESS) {
		x->state_fails++;
	} else {
		frames[n++] = arm_thread_state64_get_pc(st);
		frames[n++] = arm_thread_state64_get_lr(st);
		fp = arm_thread_state64_get_fp(st);
		while (n < FRAMES && fp != 0 && (fp & 7) == 0) {
			uint64_t pair[2];

			if (read_task(x->task, fp, pair, sizeof(pair)) != 0 || pair[1] == 0) {
				break;
			}
			frames[n++] = pair[1];
			if (pair[0] <= fp) {
				break;
			}
			fp = pair[0];
		}
	}
	if (n == 0) {
		goto out;
	}
	if (idle_stack(x, frames, n)) {
		x->same = 0;            /* waiting in its run loop for work: not held (b1v132-b1v133 said these every 30 s) */
		x->last_sig = 0;
		goto out;
	}
	for (unsigned i = 0; i < n; i++) {
		sig = (sig ^ frames[i]) * 1099511628211ull;
	}
	x->same = sig == x->last_sig ? x->same + 1 : 0;
	x->last_sig = sig;
	if (x->same * period < hold) {
		goto out;
	}
	for (unsigned i = 0; i < x->seen_count; i++) {
		if (x->seen[i] == sig) {
			/* said already; a hang that goes on is said again every 30 s */
			if ((x->same * period) % 30000 != 0) {
				goto out;
			}
		}
	}
	int known = 0;

	for (unsigned i = 0; i < x->seen_count; i++) {
		known |= x->seen[i] == sig;
	}
	if (!known && x->seen_count < SEEN_MOST) {
		x->seen[x->seen_count++] = sig;
	}
	if (!x->slide_said) {
		x->slide_said = 1;
		snprintf(line, sizeof(line), "hangwatch: %.1f: %s[%d]: shared cache slide 0x%llx\n", uptime(), name, x->pid,
		    (unsigned long long)cache_slide(x->task));
		put(line);
	}
	len = snprintf(line, sizeof(line), "hangwatch: %.1f: %s[%d] main thread on one stack for %u ms:", uptime(), name, x->pid,
	    x->same * period);
	for (unsigned i = 0; i < n && len < (int)sizeof(line) - 24; i++) {
		len += snprintf(line + len, sizeof(line) - len, " %llx", (unsigned long long)frames[i]);
	}
	snprintf(line + len, sizeof(line) - len, "\n");
	put(line);
	/* with each new held stack (12 at most): every other thread (b1v131: SpringBoard waited on Netrb's queue, held by another) */
	if (!known && x->threads_said < 12) {
		x->threads_said++;
		for (mach_msg_type_number_t t = 1; t < count && t < THREADS_MOST; t++) {
			uint64_t f[FRAMES];
			unsigned m = 0;

			sc = ARM_THREAD_STATE64_COUNT;
			if (thread_get_state(threads[t], ARM_THREAD_STATE64, (thread_state_t)&st, &sc) != KERN_SUCCESS) {
				continue;
			}
			f[m++] = arm_thread_state64_get_pc(st);
			f[m++] = arm_thread_state64_get_lr(st);
			fp = arm_thread_state64_get_fp(st);
			while (m < FRAMES && fp != 0 && (fp & 7) == 0) {
				uint64_t pair[2];

				if (read_task(x->task, fp, pair, sizeof(pair)) != 0 || pair[1] == 0) {
					break;
				}
				f[m++] = pair[1];
				if (pair[0] <= fp) {
					break;
				}
				fp = pair[0];
			}
			len = snprintf(line, sizeof(line), "hangwatch: %.1f: %s[%d] thread %u:", uptime(), name, x->pid, t);
			for (unsigned i = 0; i < m && len < (int)sizeof(line) - 24; i++) {
				len += snprintf(line + len, sizeof(line) - len, " %llx", (unsigned long long)f[i]);
			}
			snprintf(line + len, sizeof(line) - len, "\n");
			put(line);
		}
	}
out:
	for (mach_msg_type_number_t i = 0; i < count; i++) {
		mach_port_deallocate(mach_task_self(), threads[i]);
	}
	vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(thread_act_t));
}

int
main(int argc, char **argv)
{
	unsigned period = argc > 1 ? (unsigned)atoi(argv[1]) : 500, hold = argc > 2 ? (unsigned)atoi(argv[2]) : 2000;
	char line[400];
	int one = 1;

	if (period < 100) {
		period = 500;
	}
	if (sysctlbyname("kern.hakios.relax_task_ports", NULL, NULL, &one, sizeof(one)) != 0) {
		snprintf(line, sizeof(line), "hangwatch: %.1f: kern.hakios.relax_task_ports not set (errno %d)\n", uptime(), errno);
		put(line);
	}
	snprintf(line, sizeof(line), "hangwatch: %.1f: started, every %u ms, a stack held %u ms is written\n", uptime(), period,
	    hold);
	put(line);
	for (unsigned round = 1;; round++) {
		unsigned at = round * period;

		for (unsigned i = 0; i < WATCHED; i++) {
			sample(&w[i], watched[i], period, hold);
		}
		if (at / 1000 == 10 && (at - period) / 1000 == 9 || at / 60000 != (at - period) / 60000) {
			/* that it runs, and what failed: at 10 s, then every minute */
			for (unsigned i = 0; i < WATCHED; i++) {
				snprintf(line, sizeof(line), "hangwatch: %.1f: %s[%d]: %u samples, %u not found, %u task_threads and "
				    "%u thread_get_state failed (last kr %d), same stack %u\n", uptime(), watched[i], w[i].pid, w[i].samples,
				    w[i].misses, w[i].thread_fails, w[i].state_fails, w[i].last_kr, w[i].same);
				put(line);
			}
		}
		usleep(period * 1000);
	}
}
