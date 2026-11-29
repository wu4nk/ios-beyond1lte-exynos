/*
 * The Galaxy S10's panel brightness (beyond1lte, Exynos 9820): a Samsung S6E3HA9 AMOLED in MIPI command mode on the DSIM
 * at 0x19080000, sent its brightness through the DSIM's command FIFO while the DECON shows what we draw. As exynos-woa's
 * Windows display driver does it on this phone (drivers/MaliG76Wddm/panel.c, 1.0.72.2, "brightness slider works",
 * 2026-11-12), and the phone's UEFI before it at every boot: the AOR alone, between the level-2 key --
 *   F0 5A 5A        the level-2 key on
 *   B1 hi lo        the AOR: the part of each frame the pixels are dark
 *   F7 03           take it
 *   F0 A5 A5        the key off
 * -- from the AOR S-Boot left (its 100 %, never brighter; 0x0440 when it cannot be read) to 0x0B80 (AOR_DIM: darker than
 * exynos-woa's 0x08D4, Samsung's 2-nit AOR, which is dark only with Samsung's 2-nit gamma). Gamma (CA), ELVSS and the rest stay as S-Boot
 * set them. The UEFI already switched the DECON to command mode, without which no packet goes out.
 *
 * A packet: its payload four bytes a word into PAYLOAD (0x5C), then its header into PKTHDR (0x58): data type 0x39 (DCS
 * long write) and the length; it has gone when FIFOCTRL (0x68) bit 10 (header FIFO empty) is set, within a frame (50 ms
 * at most, Samsung's MIPI_WR_TIMEOUT). A read: "set maximum return packet size" (0x37), then the DCS read (0x06) with
 * PKTHDR bit 24 (the bus turned round); the answer in RXFIFO (0x60) once INTSRC (0x50) bit 18 is set, a short one of
 * type 0x22 with its two bytes in bits 15-8 and 23-16. A time-out or an odd answer: no more packets for the run (the
 * picture goes on; only the brightness stays).
 *
 * What iOS sets reaches it as the S9's does: SpringBoard's brightness bridge (userland/src/inject_sb.c, on by itself
 * on this phone) writes kern.hakios.brightness, 0-255 (8 + 247 b^2 of the slider's b), which is taken as the fraction
 * of the light between the two AORs; hakios.backlight.cpp's display-service key too (hakios_panel_register).
 *
 * On by itself on beyond1lte; boot-arg s10_panel=0 leaves the panel alone.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void delay(int usec);
extern void loader_log_line(const char *line);
extern int hakios_panel_register(const char *name, int (*set)(int level));     /* hakios.backlight.cpp */
extern int hakios_panel_register_power(int (*power)(int on));                   /* hakios.backlight.cpp */
void hakios_s6e3ha9_init(void);

#define DSIM_PA                 0x19080000ul
#define DSIM_INTSRC             0x50u
#define   INTSRC_RX_DATA_DONE   (1u << 18)
#define DSIM_PKTHDR             0x58u
#define   PKTHDR_BTA            (1u << 24)
#define DSIM_PAYLOAD            0x5Cu
#define DSIM_RXFIFO             0x60u
#define DSIM_FIFOCTRL           0x68u
#define   FIFOCTRL_EMPTY_PH     (1u << 10)
#define   FIFOCTRL_EMPTY_RX     (1u << 12)
#define DT_DCS_SHORT_WRITE      0x05u
#define DT_DCS_READ             0x06u
#define DT_MAX_RETURN           0x37u
#define DT_DCS_LONG_WRITE       0x39u
#define DT_RESP_SHORT2          0x22u

#define AOR_DIM                 0x0B80u         /* the dimmest (b1v082 had Samsung's 2-nit 0x08D4, which with S-Boot's gamma still
                                                   left 40 % of the light: "not dark enough"; b1v083 0x0B00: "0-20 % barely
                                                   changes, not dark enough"; the UEFI itself leaves the panel at 0x093C) */
#define LEVEL_FLOOR             8               /* the least SpringBoard's bridge sends (inject_sb.c: 8 + 247 b^2 of the slider) */
#define AOR_SBOOT               0x0440u         /* S-Boot's, as the UEFI logs it, when the panel cannot be read */
#define AOR_BRIGHTEST           0x0014u         /* never brighter than the top row of Samsung's tables */

static vm_offset_t dsim;
static lck_mtx_t *panel_lock;
static bool panel_ok;
static uint16_t aor_top = AOR_SBOOT, aor_now;
static int panel_level = -1;
static uint64_t said_at, unsaid;

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	printf("%s", line);
	return length;
}

static inline uint32_t
rd(uint32_t off)
{
	return *(volatile uint32_t *)(dsim + off);
}

static inline void
wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(dsim + off) = v;
}

static bool
wait_sent(void)
{
	for (int ms = 0; ms < 50; ms++) {
		if (rd(DSIM_FIFOCTRL) & FIFOCTRL_EMPTY_PH) {
			return true;
		}
		delay(1000);
	}
	return false;
}

static void
queue_long(const uint8_t *bytes, uint32_t count)
{
	for (uint32_t i = 0; i < count; i += 4) {
		uint32_t w = 0;

		for (uint32_t k = 0; k < 4 && i + k < count; k++) {
			w |= (uint32_t)bytes[i + k] << (8 * k);
		}
		wr(DSIM_PAYLOAD, w);
	}
	wr(DSIM_PKTHDR, DT_DCS_LONG_WRITE | count << 8);
}

static bool
long_write(const uint8_t *bytes, uint32_t count)
{
	queue_long(bytes, count);
	return wait_sent();
}

static bool
read2(uint8_t reg, uint8_t out[2])
{
	bool ok = false;
	int ms;

	for (int i = 0; i < 16 && !(rd(DSIM_FIFOCTRL) & FIFOCTRL_EMPTY_RX); i++) {
		(void)rd(DSIM_RXFIFO);
	}
	wr(DSIM_INTSRC, INTSRC_RX_DATA_DONE);
	wr(DSIM_PKTHDR, DT_MAX_RETURN | 2u << 8);
	wr(DSIM_PKTHDR, DT_DCS_READ | (uint32_t)reg << 8 | PKTHDR_BTA);
	for (ms = 0; ms < 100 && !(rd(DSIM_INTSRC) & INTSRC_RX_DATA_DONE); ms++) {
		delay(1000);
	}
	if (ms < 100 && !(rd(DSIM_FIFOCTRL) & FIFOCTRL_EMPTY_RX)) {
		uint32_t w = rd(DSIM_RXFIFO);

		if ((w & 0xFF) == DT_RESP_SHORT2) {
			out[0] = (uint8_t)(w >> 8);
			out[1] = (uint8_t)(w >> 16);
			ok = true;
		} else {
			say("s6e3ha9: B1 read answered %#x, not a 2-byte answer\n", w);
		}
	}
	for (int i = 0; i < 16 && !(rd(DSIM_FIFOCTRL) & FIFOCTRL_EMPTY_RX); i++) {
		(void)rd(DSIM_RXFIFO);
	}
	return ok;
}

static const uint8_t key_on[3] = { 0xF0, 0x5A, 0x5A }, key_off[3] = { 0xF0, 0xA5, 0xA5 }, take[2] = { 0xF7, 0x03 };

static uint32_t
isqrt32(uint32_t v)
{
	uint32_t r = 0;

	for (uint32_t bit = 1u << 30; bit != 0; bit >>= 2) {
		if (v >= r + bit) {
			v -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
	}
	return r;
}

/*
 * level 8-255 (the bridge's 8 + 247 b^2 of the slider's b): the AOR in a straight line with b itself, from the dimmest
 * at the slider's bottom to S-Boot's at its top. (With the AOR in a straight line with the level, as b1v083 had it, the
 * slider's first 20 % moved the AOR by 4 % of its range: "0-20 % barely changes".)
 */
static uint16_t
aor_of(int level)
{
	uint32_t above = level > LEVEL_FLOOR ? (uint32_t)(level - LEVEL_FLOOR) : 0;
	uint32_t b1000 = isqrt32(above * 1000000u / (255u - LEVEL_FLOOR));      /* the slider's b, x1000 */

	b1000 = b1000 > 1000 ? 1000 : b1000;
	return (uint16_t)(AOR_DIM - (AOR_DIM - aor_top) * b1000 / 1000u);
}

static int
panel_set(int level)
{
	uint8_t b1[3];
	uint16_t aor;
	bool ok;
	uint64_t now = mach_absolute_time(), ns;

	if (level < 0 || level > 255) {
		return EINVAL;
	}
	if (!panel_ok) {
		return ENODEV;
	}
	aor = aor_of(level);
	lck_mtx_lock(panel_lock);
	b1[0] = 0xB1;
	b1[1] = (uint8_t)(aor >> 8);
	b1[2] = (uint8_t)aor;
	ok = long_write(key_on, 3);
	if (ok) {
		queue_long(b1, 3);
		queue_long(take, 2);
		ok = wait_sent();
	}
	ok = long_write(key_off, 3) && ok;
	if (ok) {
		aor_now = aor;
		panel_level = level;
	} else {
		panel_ok = false;
	}
	lck_mtx_unlock(panel_lock);
	absolutetime_to_nanoseconds(now - said_at, &ns);
	if (!ok) {
		say("s6e3ha9: brightness %d NOT sent (FIFOCTRL %#x, INTSRC %#x): no more for the run\n", level, rd(DSIM_FIFOCTRL),
		    rd(DSIM_INTSRC));
	} else if (said_at == 0 || ns >= NSEC_PER_SEC) {
		say("s6e3ha9: brightness %d sent (AOR 0x%04x; %llu more since the last line)\n", level, aor, unsaid);
		said_at = now;
		unsaid = 0;
	} else {
		unsaid++;
	}
	return ok ? 0 : EIO;
}

/*
 * The display on and off (b1v188): what backboardd asks the framebuffer when the screen sleeps and wakes
 * (IOMobileFramebufferRequestPowerChange, selector 12: 1 at boot, 0 when it goes dark). Until now it was answered and
 * nothing done, so a locked phone's screen only went as dark as the AOR's dimmest and stayed lit ("the screen does not
 * go fully off"). DCS DISPLAY_OFF (0x28) blanks the AMOLED's pixels, DISPLAY_ON (0x29) shows the frame memory again; the
 * panel stays out of sleep (no 0x10/0x11: after a sleep-in Samsung's driver sends its whole init again), so it comes
 * back at once.
 */
static int panel_power_now = 1;
static uint32_t panel_power_changes;

static int
panel_power(int on)
{
	bool ok;

	on = on != 0;
	if (!panel_ok) {
		return ENODEV;
	}
	if (on == panel_power_now) {
		return 0;
	}
	lck_mtx_lock(panel_lock);
	wr(DSIM_PKTHDR, DT_DCS_SHORT_WRITE | (on ? 0x29u : 0x28u) << 8);
	ok = wait_sent();
	if (ok) {
		panel_power_now = on;
	}
	lck_mtx_unlock(panel_lock);
	if (panel_power_changes++ < 40) {
		say("s6e3ha9: display %s%s\n", on ? "on (0x29)" : "off (0x28)", ok ? "" : ": NOT sent");
	}
	return ok ? 0 : EIO;
}

SYSCTL_DECL(_kern_hakios);

static int
panel_sysctl_brightness(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = panel_level, error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	return panel_set(value);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY | CTLFLAG_KERN,
    NULL, 0, panel_sysctl_brightness, "I", "the panel's brightness, 0-255 (-1: never set); writing sets it (Galaxy S10)");

void
hakios_s6e3ha9_init(void)
{
	char platform[32] = "";
	uint32_t on = 1;
	uint8_t b1[2];
	bool read;

	if (!PE_parse_boot_argn("loader_platform", platform, sizeof(platform)) || strcmp(platform, "beyond1lte") != 0) {
		return;
	}
	if (PE_parse_boot_argn("s10_panel", &on, sizeof(on)) && on == 0) {
		return;
	}
	panel_lock = lck_mtx_alloc_init(lck_grp_alloc_init("s6e3ha9", LCK_GRP_ATTR_NULL), LCK_ATTR_NULL);
	dsim = ml_io_map(DSIM_PA, 0x1000);
	if (dsim == 0) {
		say("s6e3ha9: cannot map the DSIM\n");
		return;
	}
	lck_mtx_lock(panel_lock);
	read = long_write(key_on, 3) && read2(0xB1, b1);
	panel_ok = long_write(key_off, 3);
	lck_mtx_unlock(panel_lock);
	if (read) {
		uint16_t now = (uint16_t)(b1[0] << 8 | b1[1]);

		aor_now = now;
		/* the brighter of S-Boot's and what is there now (the UEFI may have dimmed it), within the table */
		aor_top = now < AOR_SBOOT ? now : AOR_SBOOT;
		aor_top = aor_top < AOR_BRIGHTEST ? AOR_BRIGHTEST : aor_top;
	}
	if (!panel_ok) {
		say("s6e3ha9: the DSIM took no packet (FIFOCTRL %#x, INTSRC %#x): the brightness is left as it is\n",
		    rd(DSIM_FIFOCTRL), rd(DSIM_INTSRC));
		return;
	}
	say("s6e3ha9: the panel's AOR %s 0x%04x: brightness from 0x%04x (100 %%) to 0x%04x; kern.hakios.brightness sets it\n",
	    read ? "reads" : "could not be read, taken as", read ? aor_now : AOR_SBOOT, aor_top, AOR_DIM);
	(void)hakios_panel_register("s6e3ha9", panel_set);
	(void)hakios_panel_register_power(panel_power);
}
