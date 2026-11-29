/*
 * The touch screen of the Galaxy S9 (starlte, Exynos 9810): a Samsung S6SY761 at 0x48 on the I2C bus of USI03
 * (HSI2C at 0x104B0000), as a source of touch records for /dev/hakios-touch (sys/hakios.input.h). Only with boot-arg
 * s6sy761=1: every address below belongs to this phone.
 *
 * Nothing here powers the chip. Its two supplies (LDO35 1.8 V, LDO43 3.0 V of the S2MPS18) are "boot-on" in Samsung's
 * device tree, the boot loader leaves them on, and the WoA port's touch driver for the S9+ (same bus, address and
 * supplies) works without touching them. The PMIC is reached through the always-on processor (ACPM, over SPEEDY): not
 * from here. If the chip does not answer, that is the first thing to suspect (step 4 says so).
 *
 * The bus is an Exynos HSI2C in its "auto" mode, polled (drivers/core/hakios.exynos_hsi2c.c). What the bring-up does
 * before the first transfer (the clock gates of USI03, the USI block set to I2C, the two pins to their I2C function)
 * is what Linux's drivers and the WoA port do; the UEFI does none of it (Silicium has no I2C for this SoC).
 *   HSI2C (USI03)      0x104B0000
 *   SYSREG_PERIC0      0x1041101C   USI03's mode: 4 = I2C
 *   CMU_PERIC0         0x10400000   gates +0x2018, +0x206C, +0x20DC, +0x20E0 (bit 20 manual, bit 21 on), Q-channel
 *                                   +0x3038 (bits 0-1); the IP clock's divider +0x1810 [3:0] (of 400 MHz) and mux +0x120
 *   PERIC0 GPIO        0x10430020   gpp1: pins 4 (SCL) and 5 (SDA), function 2
 *   the touch's IRQ    0x14050044   gpa1 pin 0 of the ALIVE block, low while the chip has events
 * The chip's protocol: write a command byte (and its data), or write it and read the answer. 0x55 boot status (0x20:
 * its application runs), 0x52 its id, 0x23 the panel (X and Y resolution, big-endian), 0x21 its firmware's check,
 * 0x10 sense on, 0x62 empty the event queue, 0x60 one event (8 bytes), 0x61 the rest. An event's byte 0: [1:0] kind
 * (0 coordinate, 1 status), [5:2] the finger (from 1), [7:6] 1 down, 2 moved, 3 up; X = b1 << 4 | b3 >> 4,
 * Y = b2 << 4 | b3 & 15; b7 [5:0] how many more are waiting.
 * Sources: the phone's device tree (hsi2c@104B0000, touchscreen@48, gpa1, the PERIC0 system register), Linux's
 * i2c-exynos5.c, usi_v2.c, the Exynos 9810 CMU tables and sec_ts (read for these facts, not copied), mainline Linux's
 * s6sy761.c, and the WoA port's HSI2C and touch drivers (github.com/ntdevlabs/exynos9810-woa), which run on the S9+.
 *
 * The bring-up is made in steps, each said in the log before it is made. Boot-arg s6sy761_steps=N stops after the
 * first N:
 *   1  map the blocks and read what they are set to          (nothing written)
 *   2  the bus's clocks on, USI03 to I2C, the pins to I2C    (the first writes: clock gates and the mode)
 *   3  the bus reset and set to 400 kHz
 *   4  ask the chip: boot status, id, panel, firmware check  (the first transfers)
 *   5  sense on, the event queue emptied
 *   6  watch it (the default)
 *
 * Boot-arg s6sy761_ipclk=MHz: the HSI2C's input clock, if step 1 says it is not the 200 MHz both other drivers assume.
 *
 * When the chip does not answer at step 4, its two supplies are switched off and on again (power_cycle()), and it is
 * asked again: the mainline Linux port to the S9+ (github.com/SheroAbi/galaxy-s9plus-mainline-linux, s9p-acpm.c; GPL,
 * read for these facts) finds the controller dead after the hand-over from the previous boot stage until it sees a
 * power-on reset. The supplies are the S2MPS18's LDO35 (tsp_io, 1.8 V) and LDO43 (tsp_avdd, 3.0 V) on the S9 as on
 * the S9+ (the phone's device tree); their control registers 0x6C and 0x74, whose bits 7:6 are the on mode (0xC0).
 * Only those bits of only those two registers are written, through the always-on processor (drivers/core/
 * hakios.exynos_acpm.c), each read back, in Android's order (sec_ts.c sec_ts_power(): LDO43 off, 4 ms, LDO35 off;
 * LDO35 on, 1 ms, LDO43 on): off for 2 s, on, then the chip is asked every 500 ms for 12 s; three cycles at most.
 * Boot-arg s6sy761_ldo=0: never.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.exynos_hsi2c.h>
#include <sys/hakios.input.h>
#include <sys/hakios.viewport.h>
#include <sys/systm.h>

extern uint64_t loader_touch_last;      /* osfmk/arm64/loader_return.c */

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void delay(int usec);

/* (every line to the loader's log as well, as the other drivers do: see hakios.buttons.c) */
extern void loader_log_line(const char *line);

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	return printf("%s", line);
}

/* ---- where things are ---- */
/*
 * s6sy761=1 is the Galaxy S9 (Exynos 9810, the values below), s6sy761=2 the Galaxy S10 (beyond1lte, Exynos 9820): the
 * same HSI2C (USI03 at 0x104B0000), chip address and pins, but its USI system register, its clock gates and the IRQ
 * pin's ALIVE block moved, and the chip is Samsung's "y771" (sec_ts/y771 in Samsung's 9820 kernel): the waiting-event
 * count is 5 bits (bit 5 is max_energy_flag: masked as 6 bits it reads 32 stale events: ghost touches), and only some
 * touch types are fingers. Its values are the ones the exynos-woa Windows driver runs this touch screen with
 * (github.com/wu4nk/exynos-woa drivers/S10Touch/DirectI2c.c and S10Touch.h, device-validated 2026-11-03), and the
 * exynos-woa UEFI (v0.1.8 and later) leaves the chip powered, sensing, and USI03's clock at 400 / 2 MHz: nothing of
 * the PMIC is touched on the S10 (its supplies are the S2MPS19's, not the S9's LDO35/43).
 */
static uint64_t ALIVE_PA = 0x14050000UL;
static uint32_t GPA1 = 0x040;
#define IRQ_PIN                 0
#define CHIP                    0x48
static bool y771;               /* the S10's chip */

static struct hakios_hsi2c bus = {
	.name = "s6sy761",
	.regs_pa = 0x104B0000,                  /* hsi2c@104B0000: USI03 of PERIC0 */
	.usi_mode_pa = 0x1041101C,              /* SYSREG_PERIC0: USI03's mode */
	.cmu_pa = 0x10400000, .cmu_size = 0x4000,       /* CMU_PERIC0 */
	.gates = { 0x2018, 0x206C, 0x20DC, 0x20E0 }, .ngates = 4,
	.qch = 0x3038, .div = 0x1810, .mux = 0x0120,
	.pins_pa = 0x10430020,                  /* PERIC0 GPIO, bank gpp1: SCL pin 4, SDA pin 5 */
	.pins_mask = 0xffu << 16, .pins_want = 0x22u << 16,
	.ipclk_mhz = 400, .bus_hz = 400000,       /* seen on the phone, 1 November: CMU divider 0 on the 400 MHz branch */
};

/* ---- the chip ---- */
#define CMD_SENSE_ON            0x10
#define CMD_FW_CHECK            0x21
#define CMD_PANEL_INFO          0x23
#define CMD_READ_ID             0x52
#define CMD_BOOT_STATUS         0x55
#define CMD_ONE_EVENT           0x60
#define CMD_ALL_EVENTS          0x61
#define CMD_CLEAR_EVENTS        0x62
#define BOOT_APPLICATION        0x20
#define EVENT_SIZE              8
#define EVENTS_MOST             31
#define FINGERS                 10

#define POLL_MS                 4
/*
 * While a finger is on the screen (and for ACTIVE_MS after the last event): every POLL_ACTIVE_US. At 4 ms a move was
 * seen 0 to 4 ms after the chip had it, 2 on average, and stamped when seen: with the chip's reports a few ms apart,
 * the times iOS measures a swipe's speed by were off by up to the whole interval between two of them (a flick to the
 * home screen or into an app came out uneven: "the touch is not quite right yet"). One GPIO read a millisecond, only
 * while touched.
 */
#define POLL_ACTIVE_US          1000
#define ACTIVE_MS               150

static vm_offset_t alive;
static uint32_t res_x = 4096, res_y = 4096;
static bool touch_aspect;
static uint32_t ldo_cycles = 1;       /* s6sy761_ldo=0: never switch the chip's supplies */
static struct {
	uint64_t events, downs;
} stats;
static bool finger_down[FINGERS];
/*
 * The lift's last sample (b1v188). Run v188b (2026-11-29, 24 strokes at 120 Hz, the chip's 7.7/8.8 ms): in 10 of the 11
 * fast swipes the last move before the release went 40-90% further than the steps before it, in the same direction
 * and at the same 8 ms (102 102 105 102 -> 147; 141 166 184 197 -> 274; 208 212 204 185 -> 301), while the steps
 * before varied by 15%; the contact's size and strength (bytes 4-6) did not fall to give it away. iOS takes the
 * release's speed from the last samples, so a flick flew on further and faster than the finger moved ("lift the finger
 * and it is still a bit loose"). Such a step (over LIFT_RATIO times the one before, at least LIFT_MIN_STEP, onward, and
 * the two steps before it within LIFT_STEADY of each other: a swipe going steadily, not one speeding up from its start)
 * is held back one report. Replayed on v188b's 253 moves: the 10 release steps held and dropped, 3 others held (8 ms late once):
 * a release next drops it (the finger up where it was before it); a move next drops it too (that move carries the way
 * on: posting the held one then would put two samples 0 ms apart, an infinite speed, into iOS's velocity: "khựng");
 * LIFT_HOLD_MS without either posts it with the time it came (hakios_touch_post_at). Boot-arg s6sy761_lift=0: every
 * move as it comes.
 */
#define LIFT_RATIO_X100         135
#define LIFT_MIN_STEP           40      /* chip units (of 4096) a report: slower than this is never held */
#define LIFT_STEADY_X100        125
#define LIFT_HOLD_MS            14
static uint32_t lift_filter = 1;
static struct {
	uint32_t n;                     /* positions posted since down (0..3 kept) */
	int32_t x[3], y[3];             /* the chip's coordinates of the last three posted, the newest last */
	uint32_t px, py;                /* what was last posted (normalised) */
	bool held;
	int32_t hx, hy;
	uint32_t hnx, hny;
	uint64_t held_at;
} lift[FINGERS];
static uint64_t lift_held_count, lift_dropped_count;
extern void hakios_touch_post_at(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, uint64_t when); /* patch 1203 */

static inline uint32_t
rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

/* the chip: a command and its data */
static uint32_t
chip_write(uint8_t cmd, const uint8_t *data, uint32_t len)
{
	uint8_t buf[8] = { cmd };

	if (len > sizeof(buf) - 1) {
		return 1;
	}
	memcpy(buf + 1, data, len);
	return hakios_hsi2c_message(&bus, CHIP, false, buf, 1 + len, true);
}

/* ... a command and its answer (a second try after a failure: the first transfer after a reset may be lost) */
static uint32_t
chip_read(uint8_t cmd, uint8_t *answer, uint32_t len)
{
	uint32_t error = 0;

	for (int attempt = 0; attempt < 2; attempt++) {
		/* (a STOP between the two: the bus's device tree asks for one after every message, stop-after-trans) */
		error = hakios_hsi2c_message(&bus, CHIP, false, &cmd, 1, true);
		if (error == 0) {
			error = hakios_hsi2c_message(&bus, CHIP, true, answer, len, true);
		}
		if (error == 0) {
			break;
		}
	}
	return error;
}

/*
 * The chip's touch functions (0x30, two bytes little-endian; sec_ts.h SEC_TS_BIT_SETFUNC_*): bit 0 touch, 1 hover,
 * 2 cover, 3 glove, 4 stylus, 5 palm, 6 wet, 7 proximity. Samsung's sec_ts y771 starts with TOUCH | PALM | WET (0x61,
 * SEC_TS_DEFAULT_ENABLE_BIT_SETFUNC), and so do exynos-woa's and ios-b1lte's drivers; nothing here wrote it before, so the
 * chip ran with whatever the boot loader left. With glove or hover on, the chip senses a finger above the glass: one
 * lifted is still "touching" for a moment before its release comes (b1v124: "lift the finger and the touch stays there
 * a short while"). The S10 gets 0x61 with glove, hover, stylus and proximity off (boot-arg s6sy761_func=<n>: that value).
 */
#define CMD_TOUCH_FUNCTION      0x30
#define FUNC_DEFAULT            0x0061u
#define FUNC_SENSE_ABOVE        0x009au /* hover, glove, stylus, proximity */

static void
set_touch_function(const char *when)
{
	uint8_t now[2] = { 0, 0 }, want[2];
	uint32_t value = FUNC_DEFAULT, before;
	bool asked;

	if (!y771) {
		return;
	}
	asked = PE_parse_boot_argn("s6sy761_func", &value, sizeof(value));
	if (chip_read(CMD_TOUCH_FUNCTION, now, sizeof(now)) != 0) {
		say("s6sy761: %s: touch functions not read\n", when);
		return;
	}
	before = (uint32_t)now[1] << 8 | now[0];
	if (!asked) {
		/* b1v126: writing 0x61 by default made touch worse on the phone (b1v125): only read, unless asked */
		say("s6sy761: %s: touch functions %04x, left as the boot loader set them\n", when, before);
		return;
	}
	want[0] = (uint8_t)value;
	want[1] = (uint8_t)(value >> 8);
	if (chip_write(CMD_TOUCH_FUNCTION, want, sizeof(want)) != 0) {
		say("s6sy761: %s: touch functions %04x, %04x not written\n", when, before, value);
		return;
	}
	(void)chip_read(CMD_TOUCH_FUNCTION, now, sizeof(now));
	say("s6sy761: %s: touch functions %04x -> %04x (read back %04x)%s\n", when, before, value,
	    (uint32_t)now[1] << 8 | now[0], (before & FUNC_SENSE_ABOVE) ? ": glove/hover sensing was on" : "");
}

/* ---- events ---- */

extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority,
    thread_t *new_thread);

/* s6sy761_trace=N: the first N finger events said, with the time (ms, the 24 MHz counter), to measure the rate */
static uint32_t trace_left;

static void
all_up(void)
{
	for (uint32_t f = 0; f < FINGERS; f++) {
		lift[f].held = false;
		lift[f].n = 0;
		if (finger_down[f]) {
			finger_down[f] = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, f, 0, 0);
		}
	}
}

static void
lift_posted(uint32_t id, int32_t x, int32_t y, uint32_t nx, uint32_t ny)
{
	lift[id].x[0] = lift[id].x[1];
	lift[id].y[0] = lift[id].y[1];
	lift[id].x[1] = lift[id].x[2];
	lift[id].y[1] = lift[id].y[2];
	lift[id].x[2] = x;
	lift[id].y[2] = y;
	lift[id].px = nx;
	lift[id].py = ny;
	if (lift[id].n < 3) {
		lift[id].n++;
	}
}

/* a held step posted after all (the finger stopped there), stamped when it came */
static void
lift_flush(uint32_t id)
{
	if (lift[id].held) {
		lift[id].held = false;
		hakios_touch_post_at(HAKIOS_TOUCH_MOVE, id, lift[id].hnx, lift[id].hny, lift[id].held_at);
		lift_posted(id, lift[id].hx, lift[id].hy, lift[id].hnx, lift[id].hny);
	}
}

/* whether this move is the lift's overshoot-like step, to be held */
static bool
lift_suspect(uint32_t id, int32_t x, int32_t y)
{
	if (!lift_filter || lift[id].n < 3) {
		return false;
	}
	int64_t sx = x - lift[id].x[2], sy = y - lift[id].y[2];
	int64_t px = lift[id].x[2] - lift[id].x[1], py = lift[id].y[2] - lift[id].y[1];
	int64_t qx = lift[id].x[1] - lift[id].x[0], qy = lift[id].y[1] - lift[id].y[0];
	int64_t step2 = sx * sx + sy * sy, prev2 = px * px + py * py, prev3 = qx * qx + qy * qy;
	const int64_t k = LIFT_STEADY_X100 * LIFT_STEADY_X100;

	return step2 >= (int64_t)LIFT_MIN_STEP * LIFT_MIN_STEP && prev2 > 0 && prev3 > 0 &&
	       step2 * 10000 > prev2 * LIFT_RATIO_X100 * LIFT_RATIO_X100 && sx * px + sy * py > 0 &&
	       prev2 * 10000 <= prev3 * k && prev3 * 10000 <= prev2 * k;
}

/* from the poll loop: a step held longer than LIFT_HOLD_MS goes out */
static void
lift_timeouts(uint64_t now, uint64_t hold)
{
	for (uint32_t f = 0; f < FINGERS; f++) {
		if (lift[f].held && now - lift[f].held_at >= hold) {
			lift_flush(f);
		}
	}
}

static void
handle_event(const uint8_t *e)
{
	uint32_t kind = e[0] & 3;

	if (trace_left > 0 && y771) {
		/* the S10: every event as the chip sent it, to see what a lift looks like on the y771 */
		say("s6sy761: t %llu ms: raw %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    (unsigned long long)(mach_absolute_time() / 26000), e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7]);
	}

	if (kind == 0) {
		uint32_t id = (e[0] >> 2) & 0xf, state = e[0] >> 6;
		uint32_t x = (uint32_t)e[1] << 4 | e[3] >> 4, y = (uint32_t)e[2] << 4 | (e[3] & 0xf);
		uint32_t nx, ny;

		if (id == 0 || id > FINGERS || state == 0) {
			return;
		}
		if (y771) {
			/* the touch type (sec_ts y771: ttype = b6[7:6] << 2 | b7[7:6]): normal, glove, palm, wet are fingers;
			 * hover, flip cover, stylus, proximity are not (the exynos-woa driver's 1.0.1 fix) */
			uint32_t ttype = (uint32_t)(e[6] >> 6) << 2 | e[7] >> 6;

			if (ttype != 0 && ttype != 3 && ttype != 5 && ttype != 6 && state != 3) {
				return;
			}
		}
		id--;
		/* the CPU governor's touch boost (cpufreq_gov=1): a stamp and, at the first event, its thread woken; no wait */
		hakios_exynos_cpufreq_touch();
		/* and the timed run's: it does not end under a finger (osfmk/arm64/loader_return.c) */
		__atomic_store_n(&loader_touch_last, mach_absolute_time(), __ATOMIC_RELEASE);
		if (trace_left > 0) {
			trace_left--;
			say("s6sy761: t %llu ms: finger %u %s at %u,%u\n", (unsigned long long)(mach_absolute_time() / (y771 ? 26000 : 24000)), id,
			    state == 3 ? "up" : (finger_down[id] ? "moved" : "down"), x, y);
		}
		nx = x >= res_x - 1 ? 65535 : x * 65535 / (res_x - 1);
		ny = y >= res_y - 1 ? 65535 : y * 65535 / (res_y - 1);
		if (touch_aspect) {
			struct hakios_viewport viewport;
			uint32_t pw, ph;
			if (hakios_scanout_viewport(&viewport, &pw, &ph)) {
				/* The chip's coordinate grid need not equal the panel's pixel grid. */
				nx = hakios_viewport_coordinate((uint32_t)((uint64_t)nx * (pw - 1) / 65535), viewport.x, viewport.width);
				ny = hakios_viewport_coordinate((uint32_t)((uint64_t)ny * (ph - 1) / 65535), viewport.y, viewport.height);
			}
		}
		stats.events++;
		if (state == 3) {
			if (finger_down[id]) {
				finger_down[id] = false;
				if (lift[id].held) {
					/* the step before the release: dropped, the finger up where it last was */
					lift[id].held = false;
					lift_dropped_count++;
					nx = lift[id].px;
					ny = lift[id].py;
				}
				hakios_touch_post(HAKIOS_TOUCH_UP, id, nx, ny);
			}
			lift[id].n = 0;
		} else if (!finger_down[id]) {
			finger_down[id] = true;
			stats.downs++;
			lift[id].n = 0;
			lift[id].held = false;
			hakios_touch_post(HAKIOS_TOUCH_DOWN, id, nx, ny);
			lift_posted(id, (int32_t)x, (int32_t)y, nx, ny);
		} else {
			if (lift[id].held) {
				/* the finger went on: the held step dropped, this move carries the way (its history kept) */
				lift[id].held = false;
				lift_posted(id, lift[id].hx, lift[id].hy, lift[id].px, lift[id].py);
			}
			if (lift_suspect(id, (int32_t)x, (int32_t)y)) {
				lift[id].held = true;
				lift[id].hx = (int32_t)x;
				lift[id].hy = (int32_t)y;
				lift[id].hnx = nx;
				lift[id].hny = ny;
				lift[id].held_at = mach_absolute_time();
				lift_held_count++;
			} else {
				hakios_touch_post(HAKIOS_TOUCH_MOVE, id, nx, ny);
				lift_posted(id, (int32_t)x, (int32_t)y, nx, ny);
			}
		}
	} else if (kind == 1) {
		uint32_t type = (e[0] >> 2) & 0xf, sid = e[1];

		if ((type == 2 || type == 7) && sid == 0 && e[2] == BOOT_APPLICATION) {
			/* the chip started again by itself (its watchdog): sensing is off again */
			say("s6sy761: the chip restarted itself: sense on again\n");
			all_up();
			set_touch_function("restart");
			(void)chip_write(CMD_SENSE_ON, NULL, 0);
		} else if (type == 1 && sid == 1) {
			say("s6sy761: the chip's event queue was full: emptied, every finger up\n");
			all_up();
			(void)chip_write(CMD_CLEAR_EVENTS, NULL, 0);
		}
	}
}

/* everything the chip has: one event, then the rest it says are waiting */
static void
read_events(void)
{
	uint8_t one[EVENT_SIZE], rest[EVENT_SIZE * EVENTS_MOST];
	uint32_t left;

	/* one retry: a lost read can be a finger's "up" (seen on the phone: ~3 failed transfers a minute) */
	if ((chip_read(CMD_ONE_EVENT, one, sizeof(one)) != 0 && chip_read(CMD_ONE_EVENT, one, sizeof(one)) != 0) || one[0] == 0) {
		return;
	}
	handle_event(one);
	left = one[7] & (y771 ? 0x1f : 0x3f);
	if (left == 0) {
		return;
	}
	if (left > EVENTS_MOST) {
		say("s6sy761: %u events waiting, more than %u: the queue emptied, every finger up\n", left, EVENTS_MOST);
		all_up();
		(void)chip_write(CMD_CLEAR_EVENTS, NULL, 0);
		return;
	}
	if (chip_read(CMD_ALL_EVENTS, rest, left * EVENT_SIZE) != 0 && chip_read(CMD_ALL_EVENTS, rest, left * EVENT_SIZE) != 0) {
		return;
	}
	for (uint32_t i = 0; i < left; i++) {
		handle_event(rest + i * EVENT_SIZE);
	}
}

static bool
irq_low(void)
{
	return ((rd(alive, GPA1 + 4) >> IRQ_PIN) & 1) == 0;
}

/* ---- the chip's supplies, switched off and on (see the header) ---- */

#define LDO35_CTRL              0x6c    /* tsp_io */
#define LDO43_CTRL              0x74    /* tsp_avdd */
#define LDO_ON_MODE             0xc0
#define LDO_OFF_MS              2000
#define LDO_AVDD_TO_DVDD_MS     4       /* sec_ts_power(): off, AVDD, then 4 ms, then DVDD */
#define LDO_DVDD_TO_AVDD_MS     1       /* ... on, DVDD, then 1 ms, then AVDD */

static bool
ldo_set(uint8_t reg, bool on)
{
	uint8_t v = 0;

	if (reg != LDO35_CTRL && reg != LDO43_CTRL) {
		return false;           /* nothing else of the PMIC, ever */
	}
	if (hakios_acpm_pmic_update(HAKIOS_ACPM_PMIC_PMIC, reg, on ? LDO_ON_MODE : 0, LDO_ON_MODE) != 0 ||
	    hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, reg, &v) != 0) {
		say("s6sy761: the PMIC's register %02x could not be %s\n", reg, on ? "switched on" : "switched off");
		return false;
	}
	if (((v & LDO_ON_MODE) == LDO_ON_MODE) != on) {
		say("s6sy761: the PMIC's register %02x reads %02x after it was switched %s\n", reg, v, on ? "on" : "off");
		return false;
	}
	return true;
}

static bool
power_cycle(void)
{
	uint8_t l35 = 0, l43 = 0;
	bool ok;

	if (!hakios_acpm_init(say)) {
		say("s6sy761: no ACPM: its supplies cannot be switched\n");
		return false;
	}
	(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, LDO35_CTRL, &l35);
	(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, LDO43_CTRL, &l43);
	say("s6sy761: its supplies: LDO35 %02x, LDO43 %02x; off for %u ms, then on\n", l35, l43, LDO_OFF_MS);
	/*
	 * Android's order (sec_ts_power): off, the analog supply first, 4 ms, then the I/O supply; on, the I/O supply
	 * first, 1 ms, then the analog one. The I/O supply is switched off only once the analog one is: never the
	 * chip's analog side powered with its I/O side not.
	 */
	ok = ldo_set(LDO43_CTRL, false);
	if (ok) {
		delay_for_interval(LDO_AVDD_TO_DVDD_MS, NSEC_PER_MSEC);
		ok = ldo_set(LDO35_CTRL, false);
	}
	delay_for_interval(LDO_OFF_MS, NSEC_PER_MSEC);
	/* on again whatever happened above: never leave the touch unpowered */
	ok = ldo_set(LDO35_CTRL, true) && ok;
	delay_for_interval(LDO_DVDD_TO_AVDD_MS, NSEC_PER_MSEC);
	ok = ldo_set(LDO43_CTRL, true) && ok;
	return ok;
}

/* ---- the steps ---- */

static void
touch_thread(void *arg, __unused wait_result_t wr_)
{
	uint32_t steps = (uint32_t)(uintptr_t)arg, step = 0, error;
	uint8_t answer[16];

	say("s6sy761: step 1: map the HSI2C, the PERIC0 clocks and system register, the pins\n");
	alive = ml_io_map(ALIVE_PA, 0x1000);
	if (!alive || !hakios_hsi2c_map(&bus, say)) {
		goto out;
	}
	say("s6sy761: the IRQ pin: CON %x, %s\n", rd(alive, GPA1) & 0xf, irq_low() ? "low (events waiting)" : "high");
	if (bus.ipclk_mhz == 0) {
		/* the S10: USI03's IP clock as the UEFI left it -- its user mux (bit 4: the 400 MHz CLKCMU_PERIC0_IP) and divider */
		uint32_t mux = rd(bus.cmu, bus.mux), div = rd(bus.cmu, bus.div) & 0xf;

		bus.ipclk_mhz = (mux & 0x10) ? 400 / (div + 1) : 26;
		say("s6sy761: USI03's clock: mux %x, divider %u: %u MHz\n", mux, div + 1, bus.ipclk_mhz);
	}
	if (++step >= steps) {
		goto out;
	}

	say("s6sy761: step 2: the clocks of USI03 on, USI03 to I2C, its pins to I2C\n");
	hakios_hsi2c_power(&bus);
	say("s6sy761: now: USI03 mode %x, gpp1 CON %x\n", *(volatile uint32_t *)bus.usi, *(volatile uint32_t *)bus.pins);
	if (++step >= steps) {
		goto out;
	}

	say("s6sy761: step 3: the bus reset, at %u kHz from %u MHz\n", bus.bus_hz / 1000, bus.ipclk_mhz);
	hakios_hsi2c_reset(&bus);
	if (++step >= steps) {
		goto out;
	}

	say("s6sy761: step 4: ask the chip at 0x%x\n", CHIP);
	error = chip_read(CMD_BOOT_STATUS, answer, 1);
	for (uint32_t cycle = 1; error != 0 && ldo_cycles != 0 && cycle <= 3; cycle++) {
		say("s6sy761: no answer (INT_STAT %x): its supplies switched off and on, cycle %u of 3\n", error, cycle);
		if (!power_cycle()) {
			break;
		}
		for (uint32_t probe = 0; probe < 24 && error != 0; probe++) {
			delay_for_interval(500, NSEC_PER_MSEC);
			error = chip_read(CMD_BOOT_STATUS, answer, 1);
		}
		if (error == 0) {
			say("s6sy761: the chip answers after %u cycle(s) of its supplies\n", cycle);
		}
	}
	if (error != 0) {
		say("s6sy761: no answer (INT_STAT %x): the bus is not working, or the chip has no power (its supplies are "
		    "the PMIC's LDO35 and LDO43%s)\n", error, ldo_cycles ? ", cycled without effect" : "; s6sy761_ldo=0 left them");
		goto out;
	}
	say("s6sy761: boot status %x (%s)\n", answer[0], answer[0] == BOOT_APPLICATION ? "its firmware runs" :
	    answer[0] == 0x10 ? "IN ITS BOOT LOADER: no firmware running" : "unknown");
	if (answer[0] != BOOT_APPLICATION) {
		say("s6sy761: not its application: no sensing asked of it (its firmware would have to be written first)\n");
		goto out;
	}
	if (chip_read(CMD_READ_ID, answer, 3) == 0) {
		say("s6sy761: id %02x %02x %02x\n", answer[0], answer[1], answer[2]);
	}
	if (chip_read(CMD_FW_CHECK, answer, 1) == 0) {
		say("s6sy761: firmware check %x (%s)\n", answer[0], (answer[0] & 0x80) ? "good" : "BAD");
	}
	if (chip_read(CMD_PANEL_INFO, answer, 11) == 0) {
		uint32_t x = (uint32_t)answer[0] << 8 | answer[1], y = (uint32_t)answer[2] << 8 | answer[3];

		say("s6sy761: panel: %u x %u, %u TX x %u RX channels\n", x, y, answer[8], answer[9]);
		if (x > 1 && y > 1 && !y771) {
			res_x = x, res_y = y;
		}
		/* (the S10's y771 reports 0-4095 on both axes: the live device tree's sec,max_coords 0x1000; kept) */
	}
	if (++step >= steps) {
		goto out;
	}

	say("s6sy761: step 5: sense on, the event queue emptied\n");
	set_touch_function("step 5");
	if ((error = chip_write(CMD_SENSE_ON, NULL, 0)) != 0) {
		say("s6sy761: sense on failed (%x)\n", error);
		goto out;
	}
	delay_for_interval(10, NSEC_PER_MSEC);
	(void)chip_write(CMD_CLEAR_EVENTS, NULL, 0);
	if (++step >= steps) {
		goto out;
	}

	{
		uint32_t aspect = 0, dpp = 0;
		PE_parse_boot_argn("fb_aspect", &aspect, sizeof(aspect));
		PE_parse_boot_argn("fb_dpp", &dpp, sizeof(dpp));
		touch_aspect = aspect && dpp;
	}
	say("s6sy761: step 6: watching the IRQ pin every %u ms, every %u us while touched; the coordinates are 0-%u x 0-%u\n", POLL_MS, POLL_ACTIVE_US,
	    res_x - 1, res_y - 1);
	uint64_t minute_at = mach_absolute_time(), active_until = 0, minute, active;

	nanoseconds_to_absolutetime(60ull * NSEC_PER_SEC, &minute);
	nanoseconds_to_absolutetime((uint64_t)ACTIVE_MS * NSEC_PER_MSEC, &active);
	uint64_t lift_hold;

	nanoseconds_to_absolutetime((uint64_t)LIFT_HOLD_MS * NSEC_PER_MSEC, &lift_hold);
	for (;;) {
		uint64_t now;
		bool any = false;

		for (int rounds = 0; rounds < 4 && irq_low(); rounds++) {
			read_events();
			any = true;
		}
		now = mach_absolute_time();
		lift_timeouts(now, lift_hold);
		for (int f = 0; f < FINGERS && !any; f++) {
			any = finger_down[f];
		}
		if (any) {
			active_until = now + active;
		}
		if (now - minute_at >= minute) {
			minute_at = now;
			say("s6sy761: a minute: %llu touches, %llu events, %llu transfers, %llu failed (last %x); lift steps held %llu, "
			    "dropped at a release %llu\n", stats.downs, stats.events, bus.transfers, bus.errors, bus.last_error,
			    lift_held_count, lift_dropped_count);
		}
		if (bus.errors >= 1000 && bus.errors * 2 > bus.transfers) {
			say("s6sy761: more than half of %llu transfers have failed: giving up\n", bus.transfers);
			all_up();               /* (no finger left down for good) */
			break;
		}
		if (now < active_until) {
			delay_for_interval(POLL_ACTIVE_US, NSEC_PER_USEC);
		} else {
			delay_for_interval(POLL_MS, NSEC_PER_MSEC);
		}
	}
out:
	if (step < 6 && steps < 6) {
		say("s6sy761: stopping here (s6sy761_steps=%u)\n", steps);
	}
	thread_terminate(current_thread());
}

void
hakios_s6sy761_init(void)
{
	uint32_t enabled = 0, steps = 6;
	thread_t thread;

	if (!PE_parse_boot_argn("s6sy761", &enabled, sizeof(enabled)) || enabled == 0) {
		return;
	}
	if (enabled == 2) {
		/* the Galaxy S10 (see "where things are") */
		y771 = true;
		ALIVE_PA = 0x15850000UL;
		GPA1 = 0x020;
		bus.name = "s6sy761 (S10 y771)";
		bus.usi_mode_pa = 0x1042101C;           /* PERIC0 USI system register 0x10421000 + 0x1C: USI03 */
		bus.gates[0] = 0x2008, bus.gates[1] = 0x2038, bus.gates[2] = 0x209C, bus.gates[3] = 0x20A0, bus.ngates = 4;
		bus.qch = 0x303C, bus.mux = 0x01E0;     /* the divider stays at +0x1810 */
		bus.ipclk_mhz = 0;                      /* from the CMU at step 1 */
		ldo_cycles = 0;                         /* never the PMIC on this phone */
	}
	PE_parse_boot_argn("s6sy761_steps", &steps, sizeof(steps));
	PE_parse_boot_argn("s6sy761_ldo", &ldo_cycles, sizeof(ldo_cycles));
	PE_parse_boot_argn("s6sy761_lift", &lift_filter, sizeof(lift_filter));
	PE_parse_boot_argn("s6sy761_ipclk", &bus.ipclk_mhz, sizeof(bus.ipclk_mhz));
	if (steps == 0 || (bus.ipclk_mhz != 0 && (bus.ipclk_mhz < 26 || bus.ipclk_mhz > 400))) {
		return;
	}
	/* b1v126: the S10's first 300 events traced by default (raw and decoded, with their times): what a lift looks like
	 * on the y771, to find where "the touch stays a moment after the finger is lifted" is (s6sy761_trace=0: none) */
	if (y771) {
		trace_left = 300;
	}
	PE_parse_boot_argn("s6sy761_trace", &trace_left, sizeof(trace_left));
	{
		/* s6sy761_pri=N: the polling thread's priority. Default 92 (BASEPRI_PREEMPT, as the display's presenter, fb_pri):
		 * at the kernel's default it lost the processors to the window server under load on two cores, and a
		 * finger's moves came in bursts (seen on the phone, 1 November: scrolling sticky, long presses by mistake). */
		uint32_t pri = 92;

		PE_parse_boot_argn("s6sy761_pri", &pri, sizeof(pri));
		if (kernel_thread_start_priority((thread_continue_t)touch_thread, (void *)(uintptr_t)steps, (integer_t)pri,
		    &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}
