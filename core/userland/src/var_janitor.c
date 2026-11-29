/*
 * /private/var kept from filling up. On the Galaxy S10 it is a 640 MiB volume of its own (install-twrp.sh data; the
 * system image takes the rest of the 3 GiB partition), where an iPhone has gigabytes: after a few boots it was full
 * (run 2026-11-27zd: 639 of 640 MB, "CoreData: error: (13) database or disk is full", and SpringBoard ended with exit(1),
 * a respring in the middle of use). Most of it is what iOS keeps for itself and deletes when it needs the room: the
 * unified log's .tracev3 files (logd removes the oldest past its quota), the caches.
 *
 * Every SECONDS (60 by default) the free space is looked at; under LOW_MB (150) the following are removed, the oldest
 * first, until there is HIGH_MB (250) free or nothing more of them is left:
 *   0. the unified log's copies of the shared cache's strings, /private/var/db/uuidtext/dsc, all but the newest two: one
 *      of 1.3 MB for every shared cache a boot ran, never removed by logd here -- run 2026-11-27 (b1v086): 141 MB of
 *      them, 108 files, the volume 637 of 640 MB full and SpringBoard ending with exit(1) six times in a few minutes
 *      (a respring at every one) while nothing of steps 1-3 was left to remove ("STILL LOW"). Only `log show` reads
 *      them, to put names to old lines;
 *   1. the unified log's files in /private/var/db/diagnostics/{Persist,Special,Signpost,HighVolume}, all but the newest
 *      two of each directory (logd writes into the newest);
 *   2. the contents of /private/var/mobile/Library/Caches/GeoServices (Maps' downloaded resources: fetched again);
 *   3. crash and diagnostic reports, /private/var/mobile/Library/Logs/CrashReporter;
 *   4. the rest of /private/var/mobile/Library/Caches (what an iPhone's CacheDelete purges when space runs low);
 *   5. the applications' own caches: tmp/ and Library/Caches/ of every /private/var/mobile/Containers/Data/Application/*
 *      (run 2026-11-27, b1v088: Safari's tmp/WebKit/MediaCache 36 MB and Library/Caches/WebKit 26 MB);
 *   6. powerlogd's quarantined databases, containers/Shared/SystemGroup/<powerlog's>/Library/BatteryLife/Quarantine
 *      (run user187, 2026-11-29: 69 MB of MonotonicTimePowerlog_*.PLSQL, 2-4 MB each, one or two a boot; Battery's
 *      history in Settings reads CurrentPowerlog, which stays).
 * Nothing else is touched (photos, app data and settings never).
 *
 * And at the start, once: the shared-cache strings are not let back. Run b1v087 had logd write one file of 101 MB there
 * at boot (E5420DB3..., the whole shared cache's), a sixth of the volume; so the directory is emptied and given to root
 * (mode 0755): logd, user 272, can no longer write into it (it says so in its own log and goes on; nothing here reads
 * those files). Looked at again at every look, should something have made it over. b1v188: and made immutable
 * (UF_IMMUTABLE, root's): in run user187 logd took the root-owned directory away and made a new one of its own at every
 * boot (its parent uuidtext is logd's), wrote 96 MB into it within a minute, and the volume, 105 MB free after the
 * janitor's first look, was full when SpringBoard started: exit(1) three times ("database or disk is full"), three
 * resprings at power-on. An immutable directory can be neither removed nor renamed nor written into. What was removed, and the free space before and after, goes to the log.
 *
 * And who holds the space no file has: a file removed while it is open (or mapped) keeps its blocks until it is closed
 * (HFS Plus moves it to its private directory as "tempNNN"; the next mount removes what a reset left there). In run
 * 2026-11-27ze 167 MB of the volume were such files, of user mobile, 8 to 16 MB each, made 20 s into the boot. So every
 * HOLDERS_EVERY looks, and whenever room is made, each process's descriptors (PROC_PIDLISTFDS) and file mappings
 * (PROC_PIDREGIONPATHINFO2) are gone through for vnodes of /private/var with no link left, and the processes holding
 * the most are named: by a descriptor, or by a mapping only (the file closed but still mapped).
 *
 *   usage: var_janitor [SECONDS]
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

/* libproc's and bsd/sys/proc_info.h's, which the iPhoneOS SDK does not declare */
#define PROC_ALL_PIDS                   1
#define PROC_PIDLISTFDS                 1
#define PROC_PIDREGIONPATHINFO2         22
#define PROC_PIDFDVNODEPATHINFO         2
#define PROX_FDTYPE_VNODE               1
int proc_listpids(uint32_t type, uint32_t typeinfo, void *buffer, int buffersize);
int proc_name(int pid, void *buffer, uint32_t buffersize);
int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);
int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int buffersize);
struct proc_fdinfo { int32_t proc_fd; uint32_t proc_fdtype; };
struct vinfo_stat {
	uint32_t vst_dev; uint16_t vst_mode, vst_nlink; uint64_t vst_ino; uid_t vst_uid; gid_t vst_gid;
	int64_t vst_atime, vst_atimensec, vst_mtime, vst_mtimensec, vst_ctime, vst_ctimensec, vst_birthtime,
	    vst_birthtimensec;
	off_t vst_size; int64_t vst_blocks; int32_t vst_blksize; uint32_t vst_flags, vst_gen, vst_rdev;
	int64_t vst_qspare[2];
};
struct vnode_info_path {
	struct vinfo_stat vi_stat; int vi_type, vi_pad; int32_t vi_fsid[2];
	char vip_path[1024];
};
struct proc_fileinfo { uint32_t fi_openflags, fi_status; off_t fi_offset; int32_t fi_type; uint32_t fi_guardflags; };
struct vnode_fdinfowithpath { struct proc_fileinfo pfi; struct vnode_info_path pvip; };
struct proc_regioninfo {
	uint32_t pri_protection, pri_max_protection, pri_inheritance, pri_flags; uint64_t pri_offset;
	uint32_t pri_behavior, pri_user_wired_count, pri_user_tag, pri_pages_resident, pri_pages_shared_now_private,
	    pri_pages_swapped_out, pri_pages_dirtied, pri_ref_count, pri_shadow_depth, pri_share_mode,
	    pri_private_pages_resident, pri_shared_pages_resident, pri_obj_id, pri_depth;
	uint64_t pri_address, pri_size;
};
struct proc_regionwithpathinfo { struct proc_regioninfo prp_prinfo; struct vnode_info_path prp_vip; };

#define HOLDERS_EVERY   5               /* looks between two reports of who holds removed files */
#define MAX_PROCS       2048
#define MAX_HELD        64              /* removed files counted per process */

#define VAR             "/private/var"
#define LOW_MB          150
#define HIGH_MB         250
#define MAX_FILES       4096

struct victim {
	char path[512];
	time_t when;
	off_t size;
};

static struct victim files[MAX_FILES];
static unsigned nfiles;

static unsigned long long
free_mb(void)
{
	struct statfs s;

	if (statfs(VAR, &s) != 0) {
		return ~0ull;
	}
	return (unsigned long long)s.f_bavail * s.f_bsize >> 20;
}

/* every regular file under `dir`, down to `depth` levels, into files[] */
static void
collect(const char *dir, int depth)
{
	DIR *d = opendir(dir);
	struct dirent *e;

	if (d == NULL) {
		return;
	}
	while ((e = readdir(d)) != NULL && nfiles < MAX_FILES) {
		char path[512];
		struct stat st;

		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
			continue;
		}
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		if (lstat(path, &st) != 0) {
			continue;
		}
		if (S_ISDIR(st.st_mode) && depth > 0) {
			collect(path, depth - 1);
		} else if (S_ISREG(st.st_mode)) {
			strlcpy(files[nfiles].path, path, sizeof(files[nfiles].path));
			files[nfiles].when = st.st_mtime;
			files[nfiles].size = st.st_size;
			nfiles++;
		}
	}
	closedir(d);
}

static int
oldest_first(const void *a, const void *b)
{
	const struct victim *x = a, *y = b;

	return x->when < y->when ? -1 : x->when > y->when;
}

/* the files collected removed, the oldest first, all but `keep` newest, until HIGH_MB are free; how many MB went */
static unsigned long long
remove_oldest(const char *what, unsigned keep)
{
	unsigned long long gone = 0;
	unsigned count = 0;

	qsort(files, nfiles, sizeof(files[0]), oldest_first);
	for (unsigned i = 0; i + keep < nfiles && free_mb() < HIGH_MB; i++) {
		if (unlink(files[i].path) == 0) {
			gone += (unsigned long long)files[i].size;
			count++;
		}
	}
	if (count != 0) {
		printf("var_janitor: %s: %u files, %llu MB removed\n", what, count, gone >> 20);
	}
	nfiles = 0;
	return gone >> 20;
}

static uint32_t var_dev;

struct held { uint64_t ino; int64_t bytes; int by_fd; };

/* one removed file of /private/var into a process's list (once per inode) */
static void
note(struct held *list, unsigned *n, const struct vinfo_stat *st, int by_fd)
{
	if (st->vst_dev != var_dev || st->vst_nlink != 0 || (st->vst_mode & S_IFMT) != S_IFREG) {
		return;
	}
	for (unsigned i = 0; i < *n; i++) {
		if (list[i].ino == st->vst_ino) {
			list[i].by_fd |= by_fd;
			return;
		}
	}
	if (*n < MAX_HELD) {
		list[*n].ino = st->vst_ino;
		list[*n].bytes = st->vst_blocks * 512 > st->vst_size ? st->vst_blocks * 512 : st->vst_size;
		list[*n].by_fd = by_fd;
		(*n)++;
	}
}

/* the processes holding removed files of /private/var, the most first */
static void
holders(const char *why)
{
	static int pids[MAX_PROCS];
	static struct proc_fdinfo fds[4096];
	static struct { int pid; unsigned files, mapped_only; int64_t bytes; } who[MAX_PROCS];
	static struct held list[MAX_HELD];
	unsigned nwho = 0, total_files = 0;
	int64_t total = 0;
	int bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, sizeof(pids));

	for (int i = 0; i < bytes / (int)sizeof(int); i++) {
		unsigned n = 0, mapped_only = 0;
		int64_t sum = 0;
		int got;
		uint64_t at = 0;
		struct proc_regionwithpathinfo r;

		if (pids[i] <= 0) {
			continue;
		}
		got = proc_pidinfo(pids[i], PROC_PIDLISTFDS, 0, fds, sizeof(fds));
		for (int f = 0; f < got / (int)sizeof(fds[0]); f++) {
			struct vnode_fdinfowithpath v;

			if (fds[f].proc_fdtype == PROX_FDTYPE_VNODE &&
			    proc_pidfdinfo(pids[i], fds[f].proc_fd, PROC_PIDFDVNODEPATHINFO, &v, sizeof(v)) == sizeof(v)) {
				note(list, &n, &v.pvip.vi_stat, 1);
			}
		}
		/* the file mappings, one region after the other (this flavor gives only those with a vnode) */
		for (int k = 0; k < 100000 && proc_pidinfo(pids[i], PROC_PIDREGIONPATHINFO2, at, &r, sizeof(r)) == sizeof(r); k++) {
			note(list, &n, &r.prp_vip.vi_stat, 0);
			if (r.prp_prinfo.pri_address + r.prp_prinfo.pri_size <= at) {
				break;
			}
			at = r.prp_prinfo.pri_address + r.prp_prinfo.pri_size;
		}
		for (unsigned k = 0; k < n; k++) {
			sum += list[k].bytes;
			mapped_only += !list[k].by_fd;
		}
		if (n != 0 && nwho < MAX_PROCS) {
			who[nwho].pid = pids[i];
			who[nwho].files = n;
			who[nwho].mapped_only = mapped_only;
			who[nwho].bytes = sum;
			nwho++;
			total += sum;
			total_files += n;
		}
	}
	printf("var_janitor: %s: %u removed files of %s still held open or mapped, %lld MB, by %u processes%s\n", why,
	    total_files, VAR, (long long)(total >> 20), nwho, nwho ? ":" : "");
	for (unsigned shown = 0; shown < 8 && shown < nwho; shown++) {
		unsigned best = shown;
		char name[64] = "?";

		for (unsigned k = shown + 1; k < nwho; k++) {
			if (who[k].bytes > who[best].bytes) {
				best = k;
			}
		}
		if (best != shown) {
			typeof(who[0]) t = who[shown];
			who[shown] = who[best];
			who[best] = t;
		}
		proc_name(who[shown].pid, name, sizeof(name));
		printf("var_janitor:   %s[%d] %u files, %lld KB (%u of them mapped, not open)\n", name, who[shown].pid,
		    who[shown].files, (long long)(who[shown].bytes >> 10), who[shown].mapped_only);
	}
}

/* the shared-cache strings' directory emptied and made root's, so that logd (user 272) cannot fill it again */
static void
lock_dsc(void)
{
	struct stat st;

	if (stat(VAR "/db/uuidtext/dsc", &st) != 0) {
		/* (taken away and not made again yet: made now, root's, so logd cannot) */
		if (mkdir(VAR "/db/uuidtext/dsc", 0755) != 0 || stat(VAR "/db/uuidtext/dsc", &st) != 0) {
			return;
		}
	}
	if (st.st_uid == 0 && (st.st_mode & 0777) == 0755 && (st.st_flags & UF_IMMUTABLE)) {
		return;
	}
	collect(VAR "/db/uuidtext/dsc", 0);
	/* (all of them, whatever the free space: remove_oldest() stops at HIGH_MB) */
	{
		unsigned long long gone = 0;
		unsigned count = 0;

		for (unsigned i = 0; i < nfiles; i++) {
			if (unlink(files[i].path) == 0) {
				gone += (unsigned long long)files[i].size;
				count++;
			}
		}
		nfiles = 0;
		printf("var_janitor: the log's shared-cache strings (db/uuidtext/dsc): %u files, %llu MB removed; the directory "
		    "%s root's now (logd may not write there)\n", count, gone >> 20,
		    chown(VAR "/db/uuidtext/dsc", 0, 0) == 0 && chmod(VAR "/db/uuidtext/dsc", 0755) == 0 &&
		    chflags(VAR "/db/uuidtext/dsc", UF_IMMUTABLE) == 0 ? "is (and immutable)" : "could NOT be made");
	}
}

static void
clean(void)
{
	static const char *const logs[] = { "Persist", "Special", "Signpost", "HighVolume" };
	unsigned long long before = free_mb();

	if (before >= LOW_MB) {
		return;
	}
	printf("var_janitor: %s has %llu MB free (under %u): making room\n", VAR, before, LOW_MB);
	holders("before making room");
	collect(VAR "/db/uuidtext/dsc", 0);
	remove_oldest("the log's shared-cache strings (db/uuidtext/dsc)", 2);
	for (unsigned i = 0; i < sizeof(logs) / sizeof(logs[0]) && free_mb() < HIGH_MB; i++) {
		char dir[128];

		snprintf(dir, sizeof(dir), VAR "/db/diagnostics/%s", logs[i]);
		collect(dir, 0);
		remove_oldest(dir, 2);
	}
	if (free_mb() < HIGH_MB) {
		collect(VAR "/mobile/Library/Caches/GeoServices", 4);
		remove_oldest("Maps' caches", 0);
	}
	if (free_mb() < HIGH_MB) {
		collect(VAR "/mobile/Library/Logs/CrashReporter", 3);
		remove_oldest("crash reports", 0);
	}
	if (free_mb() < HIGH_MB) {
		collect(VAR "/mobile/Library/Caches", 6);
		remove_oldest("caches (mobile/Library/Caches)", 0);
	}
	if (free_mb() < HIGH_MB) {
		DIR *apps = opendir(VAR "/mobile/Containers/Data/Application");
		struct dirent *e;

		while (apps != NULL && (e = readdir(apps)) != NULL) {
			char dir[256];

			if (e->d_name[0] == '.') {
				continue;
			}
			snprintf(dir, sizeof(dir), VAR "/mobile/Containers/Data/Application/%s/tmp", e->d_name);
			collect(dir, 6);
			snprintf(dir, sizeof(dir), VAR "/mobile/Containers/Data/Application/%s/Library/Caches", e->d_name);
			collect(dir, 6);
		}
		if (apps != NULL) {
			closedir(apps);
		}
		remove_oldest("the applications' caches (Containers/Data/Application/*/tmp, Library/Caches)", 0);
	}
	if (free_mb() < HIGH_MB) {
		DIR *groups = opendir(VAR "/containers/Shared/SystemGroup");
		struct dirent *e;

		while (groups != NULL && (e = readdir(groups)) != NULL) {
			char dir[256];

			if (e->d_name[0] == '.') {
				continue;
			}
			snprintf(dir, sizeof(dir), VAR "/containers/Shared/SystemGroup/%s/Library/BatteryLife/Quarantine", e->d_name);
			collect(dir, 2);
		}
		if (groups != NULL) {
			closedir(groups);
		}
		remove_oldest("powerlog's quarantined databases (BatteryLife/Quarantine)", 0);
	}
	printf("var_janitor: %llu MB free now (was %llu)%s\n", free_mb(), before,
	    free_mb() < LOW_MB ? ": STILL LOW, nothing more of what may go is left" : "");
}
/*
 * Settings that make SpringBoard crash at every start, put back at boot (b1v137). Bold Text (Accessibility,
 * EnhancedTextLegibilityEnabled) has CoreUI draw its assets through CoreImage, which finds no Metal and makes a GL
 * context of none: glDisable(GL_DEPTH_TEST) through an empty dispatch table, pc 0, SpringBoard's SIGSEGV every 5 s,
 * the Apple logo for good (runs b1v135-b1v137, 2026-11-28). Through cfprefsd, as Settings would write it.
 */
static void
unsupported_settings(void)
{
	CFStringRef app = CFSTR("com.apple.Accessibility"), key = CFSTR("EnhancedTextLegibilityEnabled");
	CFStringRef user = CFSTR("mobile");
	CFPropertyListRef v = CFPreferencesCopyValue(key, app, user, kCFPreferencesAnyHost);

	if (v == NULL) {
		return;
	}
	bool on = CFGetTypeID(v) == CFBooleanGetTypeID() ? CFBooleanGetValue((CFBooleanRef)v) :
	    CFGetTypeID(v) == CFNumberGetTypeID() ? ({ int n = 0; CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &n); n != 0; }) : false;
	CFRelease(v);
	if (!on) {
		return;
	}
	CFPreferencesSetValue(key, NULL, app, user, kCFPreferencesAnyHost);
	bool done = CFPreferencesSynchronize(app, user, kCFPreferencesAnyHost);
	printf("var_janitor: Bold Text was on (SpringBoard cannot draw with it yet: no CoreImage renderer): turned off%s\n",
	    done ? "" : " (cfprefsd did not take it)");
}


int
main(int argc, char **argv)
{
	unsigned seconds = argc > 1 ? (unsigned)atoi(argv[1]) : 60;

	if (seconds == 0) {
		seconds = 60;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	unsupported_settings();
	printf("var_janitor: %s has %llu MB free; looked at every %u s (room made under %u MB)\n", VAR, free_mb(), seconds,
	    LOW_MB);
	{
		struct stat st;

		var_dev = stat(VAR, &st) == 0 ? (uint32_t)st.st_dev : 0;
	}
	for (unsigned look = 1;; look++) {
		lock_dsc();
		clean();
		if (look % HOLDERS_EVERY == 1) {
			holders("now");
			printf("var_janitor: %llu MB free\n", free_mb());
		}
		sleep(seconds);
	}
}
