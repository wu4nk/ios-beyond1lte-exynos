/*
 * libhakios.location.dylib: code of ours inside locationd (see inject.c for how it gets there): the compass.
 *
 * locationd makes its compass object once (the function at 0x1006e4338 of iOS 16.5's locationd, 20F66):
 *
 *     if (motionCaps() has bit 5 or bit 4)    the AOP's compass   ("Compass for AOP started": the motion coprocessor's
 *                                                                   SPU, which this phone does not have: no samples)
 *     else if (supportsCompass())             CLCompass6          (the IOHID compass, 0xFF00/0x0A)
 *
 * motionCaps() (0x1003b5734, CLPlatformInfo::queryMotionCaps) is not asked of the hardware: it is a table by model,
 * and for the iPhone10,3 that Darwin takes this phone for it says "the AOP's". supportsCompass() is an IOService named
 * "compass" (the kernel's, xnu patch 1520). The samples are the 0xFF00/0x0A HID service backboardd makes from the
 * sensor hub's magnetometer (inject.c, /dev/hakios-sensors).
 *
 * So here: dispatch_once is interposed (__DATA,__interpose: every image's calls to it come here first), and when the
 * call is motionCaps()'s own (its predicate at 0x101cdf358) the two bits are taken out of the answer it keeps
 * (0x101cdf360) as soon as the real dispatch_once has put it there -- before motionCaps() reads it back, so no caller
 * ever sees them. motionCaps() is not called from the constructor: its once block asks for the model first, which
 * needs locationd's own initializers, and those run after ours (b1v090 did call it there: SIGSEGV at every start).
 * Only where the kernel's sensor hub runs (/dev/hakios-sensors), and only if the code at those addresses is what it
 * was read to be (another build of locationd: nothing is done).
 */
#include <dispatch/dispatch.h>
#undef dispatch_once                   /* the libSystem function itself, not the header's inline fast path */
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define IMAGE_BASE              0x100000000UL
#define MOTION_CAPS             0x1003b5734UL   /* CLPlatformInfo::motionCaps(): dispatch_once, then the kept answer */
#define MOTION_CAPS_PRED        0x101cdf358UL   /*   its dispatch_once predicate */
#define MOTION_CAPS_KEPT        0x101cdf360UL   /*   the kept answer */
#define COMPASS_FACTORY         0x1006e4338UL   /* the compass object's maker, for the check below */
#define CAPS_AOP_COMPASS        ((1ull << 4) | (1ull << 5))

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

/* the first instructions of both functions, as read from the binary (llvm-objdump) */
/*
 * locationd's own slide: the image whose path is /usr/libexec/locationd (image 0 is not always the executable when
 * libraries are inserted), from where its Mach-O header is against IMAGE_BASE. 0 with *found clear: not seen.
 */
static uintptr_t
locationd_slide(int *found)
{
	uint32_t i, n = _dyld_image_count();

	*found = 0;
	for (i = 0; i < n; i++) {
		const char *path = _dyld_get_image_name(i);
		const struct mach_header *h = _dyld_get_image_header(i);

		if (path != NULL && h != NULL && h->filetype == MH_EXECUTE && strstr(path, "/locationd") != NULL) {
			*found = 1;
			return (uintptr_t)h - IMAGE_BASE;
		}
	}
	return 0;
}

static int
code_is_known(uintptr_t slide)
{
	static const uint32_t caps[] = { 0xa9bf7bfd, 0x910003fd };                     /* stp x29, x30, [sp, #-0x10]!; mov x29, sp */
	static const uint32_t factory[] = { 0xa9be4ff4, 0xa9017bfd, 0x910043fd };      /* stp x20, x19, [sp, #-0x20]!; stp x29, x30, [sp, #0x10]; add x29, sp, #0x10 */
	const uint32_t *a = (const uint32_t *)(MOTION_CAPS + slide), *b = (const uint32_t *)(COMPASS_FACTORY + slide);

	return memcmp(a, caps, sizeof(caps)) == 0 && memcmp(b, factory, sizeof(factory)) == 0;
}

static dispatch_once_t *volatile watch_pred;   /* motionCaps()'s predicate, once the code is known */
static volatile uint64_t *watch_kept;
static volatile int told;

static void
take_bits(const char *when)
{
	uint64_t caps = *watch_kept;

	if ((caps & CAPS_AOP_COMPASS) != 0) {
		*watch_kept = caps & ~CAPS_AOP_COMPASS;
	}
	if (!told) {
		told = 1;
		say("hakios: locationd: motionCaps %llx -> %llx (%s): the compass is CLCompass6, the IOHID one (the sensor "
		    "hub's), not the AOP's\n", (unsigned long long)caps, (unsigned long long)*watch_kept, when);
	}
}

static void
hakios_dispatch_once(dispatch_once_t *predicate, dispatch_block_t block)
{
	dispatch_once(predicate, block);        /* (not interposed here: dyld leaves the interposing image's own calls) */
	if (predicate == watch_pred && watch_pred != NULL) {
		take_bits("its once block done");
	}
}

__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *replacement, *replacee; } interposers[] = {
	{ (const void *)(uintptr_t)hakios_dispatch_once, (const void *)(uintptr_t)dispatch_once },
};

__attribute__((constructor))
static void
hakios_location_init(void)
{
	const char *name = getprogname();
	uintptr_t slide;
	int found;

	if (name == NULL || strcmp(name, "locationd") != 0) {
		return;
	}
	if (access("/dev/hakios-sensors", F_OK) != 0) {
		say("hakios: locationd: no sensor hub (/dev/hakios-sensors): the compass left as it is\n");
		return;
	}
	slide = locationd_slide(&found);
	if (!found) {
		say("hakios: locationd: its image not among dyld's %u: the compass left as it is\n", _dyld_image_count());
		return;
	}
	if (!code_is_known(slide)) {
		const uint32_t *a = (const uint32_t *)(MOTION_CAPS + slide), *b = (const uint32_t *)(COMPASS_FACTORY + slide);

		say("hakios: locationd: slide %lx: code %08x %08x / %08x %08x %08x is not the locationd of 16.5 (20F66) this "
		    "was read from: the compass left as it is\n", (unsigned long)slide, a[0], a[1], b[0], b[1], b[2]);
		return;
	}
	watch_kept = (volatile uint64_t *)(MOTION_CAPS_KEPT + slide);
	watch_pred = (dispatch_once_t *)(MOTION_CAPS_PRED + slide);
	if (*watch_pred == ~0l) {
		take_bits("already asked");     /* (not expected: nothing of locationd's has run yet) */
	} else {
		say("hakios: locationd: slide %lx: watching motionCaps()'s dispatch_once\n", (unsigned long)slide);
	}
}
