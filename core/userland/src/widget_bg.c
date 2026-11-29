/*
 * The home screen's widgets, put in the background: every process of a widget extension (its name ends in "Widget",
 * "Widgets", "WidgetExtension", "WidgetExt" or is one of a few others named below) is made a Darwin background process
 * (setpriority PRIO_DARWIN_PROCESS, PRIO_DARWIN_BG: the lowest CPU priority, throttled I/O), once, when it is first
 * seen. On the Galaxy S10 they kept two to three of its five cores busy for minutes at every boot (cputop: WeatherWidget
 * 70%, CalendarWidgetExtension 70%, NewsToday2 70%, ...) while an application was being opened; in the background
 * they still run, but only on what is left.
 *
 *   usage: widget_bg [SECONDS]      look every SECONDS (default 2), until the run ends
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

/* libproc's (XNU's bsd/sys/proc_info.h, libsyscall/wrappers/libproc), which the iPhoneOS SDK does not declare */
#define PROC_ALL_PIDS           1
int proc_listpids(uint32_t type, uint32_t typeinfo, void *buffer, int buffersize);
int proc_name(int pid, void *buffer, uint32_t buffersize);

#ifndef PRIO_DARWIN_PROCESS
#define PRIO_DARWIN_PROCESS     4
#endif
#ifndef PRIO_DARWIN_BG
#define PRIO_DARWIN_BG          0x1000
#endif

#define MAX_PROCS       2048

static const char *const endings[] = { "Widget", "Widgets", "WidgetExtension", "WidgetExt", "WidgetsExtension",
	"WidgetExtensio", "WidgetsExtensio" };       /* (proc_name gives 32 characters at most: the cut ones too) */
static const char *const names[] = { "NewsToday2", "NewsTag", "GCWidgets", "PassbookWidgetsExtension-iPhone",
	"HealthMedicationsWidgetExtensio" };

static int
is_widget(const char *name)
{
	size_t n = strlen(name);

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (strcmp(name, names[i]) == 0) {
			return 1;
		}
	}
	for (size_t i = 0; i < sizeof(endings) / sizeof(endings[0]); i++) {
		size_t e = strlen(endings[i]);

		if (n > e && strcmp(name + n - e, endings[i]) == 0) {
			return 1;
		}
	}
	return 0;
}

int
main(int argc, char **argv)
{
	unsigned seconds = argc > 1 ? (unsigned)atoi(argv[1]) : 2, done_count = 0, total = 0;
	static int pids[MAX_PROCS], done[MAX_PROCS];

	if (seconds == 0) {
		seconds = 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (;;) {
		int bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, sizeof(pids));

		for (int i = 0; i < bytes / (int)sizeof(int); i++) {
			char name[64] = "";
			int seen = 0;

			if (pids[i] <= 0) {
				continue;
			}
			for (unsigned d = 0; d < done_count && !seen; d++) {
				seen = done[d] == pids[i];
			}
			if (seen || proc_name(pids[i], name, sizeof(name)) <= 0 || !is_widget(name)) {
				continue;
			}
			if (setpriority(PRIO_DARWIN_PROCESS, pids[i], PRIO_DARWIN_BG) != 0) {
				printf("widget_bg: %s[%d]: not put in the background: %s\n", name, pids[i], strerror(errno));
			} else if (total++ < 64) {
				printf("widget_bg: %s[%d] in the background\n", name, pids[i]);
			}
			if (done_count < MAX_PROCS) {
				done[done_count++] = pids[i];
			} else {
				done_count = 0;         /* (forgotten: at worst one is put in the background again) */
			}
		}
		sleep(seconds);
	}
}
