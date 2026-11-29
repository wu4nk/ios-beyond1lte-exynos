/*
 * The Galaxy S10's vibration motor (beyond1lte, Exynos 9820): a linear resonant actuator driven by the haptic block of
 * the MAX77705 (the phone's PMIC and charger, on HSI2C45 = USI_CMGP03) from the SoC's PWM channel 1. A port of
 * exynos-woa's Windows driver (drivers/S10eBattery/Vibra.c, notes/s10-vibration.md: "rung ok" on this phone,
 * 2026-11-16), every value of which is the phone's own device tree's or its kernel's (drivers/motor/max77705_haptic.c,
 * sec_haptic.c, drivers/pwm/pwm-samsung.c of the LineageOS exynos9820 tree; GPL, read for these facts, not copied):
 *
 *   PWM          0x10510000 (s3c6400: 16-bit counters), channel 1: TCNTB1 0x18, TCMPB1 0x1C, TCNTO1 0x20, TCON bits 8..11
 *                (start, manual update, invert = the NORMAL polarity, autoreload); TCFG0 [7:0] prescaler of timers 0-1,
 *                TCFG1 [7:4] channel 1's divider. Period 48828 ns (20.48 kHz), duty 50 % = still, 75 % = the strongest
 *   its clock    CMU_PERIC0's PWM gate 0x10402020: only READ (MANUAL b20 set with CG_VAL b21 clear = off: then nothing
 *                is touched). Its input rate is measured (channel 1 counting down once, its pin not yet muxed)
 *   pins         PERIC0 GPIO 0x10430000: gpp3-1 (CON 0x060, PUD 0x068) to TOUT1 (function 2, pull-down), gpg1-7
 *                (CON 0x0A0, DAT 0x0A4) an output, high: the motor's boost enable
 *   the PMIC     0x66 on HSI2C45 (0x15D60000; USI_CMGP03's mode word 0x15C22030 = 4, I2C; SCL gpm12-0 0x15C30180,
 *                SDA gpm13-0 0x15C301A0, function 2; its clocks ACPM's, left running, never touched): MAINCTRL1 0x02
 *                |= BIASEN (b7) once; MCONFIG 0x10: EN (b6) off, LRA (b7) on, DIVIDER_128 (b1) on once; running =
 *                LRA|EN, stopped = both off. Its 1-byte reads come back 0 on this bus: every read is of two bytes
 *
 * What it plays is Darwin's: the HAL plug-in's "Actuator" device (userland/src/audio_plugin.c, actuator_write()) writes
 * the Taptic Engine's waveform to /dev/hakios-haptic, one channel of 16 bits at 48 kHz. The motor follows its envelope:
 * on while the waveform is not silence (at least MIN_ON_US, so that a tap is felt), as strong as its loudest sample of
 * the last few milliseconds; at most MAX_ON_US at a time, then a rest as long. Our thread drives the motor (the writer,
 * the audio server's real-time thread, never waits on the I2C), woken by the waveform's start.
 *
 * The same thread reads the battery, every BATTERY_US, as the Windows driver does (S10eBattery Max77705.c, "plug seen in
 * 2-3 s, % rises while plugged", 2026-11-17): the fuel gauge 0x36 (16-bit little-endian registers: STATUS 0x00 bit 3 no
 * battery, REMCAP_REP 0x05, SOCREP 0x06 in 1/256 %, TEMPERATURE 0x08 (high byte signed degrees, low 0.039), VCELL 0x09
 * (78.125 uV), AVG_CURRENT 0x0B (signed, 312.5 uA: fg_resistor 2), CYCLES 0x17 (1/100), DESIGNCAP 0x18 and
 * FULLCAP_REP 0x35 (mAh)) and the charger 0x69 (DETAILS_00 0xB3 bits 6:5 = 3: VBUS valid; DETAILS_01 0xB4 [3:0]: 0-2
 * charging, 3-4 full, 0xB the charger's watchdog ran out). Every reading kicks that watchdog as Windows' does (CNFG_06
 * 0xBD, bits 1:0 <- 01, nothing else): without it the charger stops charging after some tens of seconds. That is the only
 * write to the charger; its limits stay as the bootloader set them. What is read goes to iOS's power source
 * (hakios_battery_report, drivers/power/hakios.battery.c: HakiosBattery), whose IOPMPowerSource tells powerd at once
 * (kIOPMMessageBatteryStatusHasChanged): iOS is told, it does not ask.
 *
 * A charger plugged in or pulled out is not left for the next 5 s reading (b1v082: "it waits its turn"): the MAX77705
 * pulls its INTB low (gpa1-6 of ALIVE's GPIO, active low: the phone's device tree, max77705,irq-gpio) when its charger's
 * state changes; its level is looked at every tick of this thread (100 ms, 2 ms while the motor runs), and the charger's
 * DETAILS (0xB3) every 250 ms besides, since INTB is shared with the USB-C side, whose interrupts nobody here clears. A
 * change in either, and the whole battery is read and told to iOS there and then; CHG_INT (0xB0) is read to clear it.
 *
 * On by itself on this phone (loader_platform=beyond1lte); boot-arg s10_haptic=0 leaves it all alone. Any I2C error or
 * write that does not read back: the motor off, nothing more for the run. At the run's end (hakios_haptic_quiesce) the
 * motor off, the PWM channel stopped, the bus's mode word and pins as they were found.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/conf.h>
#include <sys/hakios.exynos_hsi2c.h>
#include <sys/hakios.input.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/uio.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority,
    thread_t *new_thread);
extern void loader_log_line(const char *line);

#define CMU_PERIC0_PAGE         0x10402000ull
#define   CMU_PWM_GATE          0x020u
#define   CMU_GATE_CG_VAL       (1u << 21)
#define   CMU_GATE_MANUAL       (1u << 20)
#define PWM_BASE                0x10510000ull
#define   PWM_TCFG0             0x00u
#define   PWM_TCFG1             0x04u
#define   PWM_TCON              0x08u
#define   PWM_TCNTB1            0x18u
#define   PWM_TCMPB1            0x1Cu
#define   PWM_TCNTO1            0x20u
#define   TCON0_START           (1u << 0)
#define   TCON1_START           (1u << 8)
#define   TCON1_MANUAL          (1u << 9)
#define   TCON1_INVERT          (1u << 10)
#define   TCON1_AUTORELOAD      (1u << 11)
#define   TCON1_ALL             (0xFu << 8)
#define PERIC0_GPIO             0x10430000ull
#define   GPP3_CON              0x060u
#define   GPP3_PUD              0x068u
#define   GPG1_CON              0x0A0u
#define   GPG1_DAT              0x0A4u
#define   PWM_PIN               1u      /* gpp3-1: TOUT1, function 2, pull-down */
#define   BOOST_PIN             7u      /* gpg1-7: an output, high */
#define CMGP_GPIO               0x15C30000ull
#define   GPM12_CON             0x180u  /* gpm12-0: SCL */
#define   GPM13_CON             0x1A0u  /* gpm13-0: SDA */
#define PMIC                    0x66u
#define   MAINCTRL1             0x02u
#define     BIASEN              0x80u
#define   MCONFIG               0x10u
#define     MOTOR_LRA           0x80u
#define     MOTOR_EN            0x40u
#define     DIVIDER_128         0x02u

#define PERIOD_NS               48828u
#define MAX_DUTY_NS             36621u
#define FULL                    10000u          /* Samsung's scale of intensity */
#define SILENT_BELOW            300u            /* of 32767: below this Darwin's waveform is silence */
#define LEAST                   3500u           /* the weakest felt: any waveform at least this */
#define HOLD_US                 15000ull        /* on after the last loud write (the writes come every ~5 ms) */
#define MIN_ON_US               25000ull        /* a tap: no shorter than this */
#define MAX_ON_US               5000000ull      /* then a rest as long */
#define GAUGE                   0x36u
#define CHARGER                 0x69u
#define BATTERY_US              5000000ull

static struct hakios_hsi2c bus = {
	.name = "HSI2C45 (USI_CMGP03: the MAX77705)", .regs_pa = 0x15D60000ull, .usi_mode_pa = 0x15C22030ull,
	.ipclk_mhz = 200, .bus_hz = 400000,
};
static vm_offset_t cmu, pwm, gpio, cmgp;
static uint32_t tin_hz, usi_before, gpm12_before, gpm13_before, tcnt;
static volatile bool ready, broken, leaving, motor_on, bus_up;
static volatile uint64_t heard_us, onset_us;
static volatile uint32_t heard_peak;            /* the loudest since our thread last looked */
static int wake_ev;
static uint64_t written_frames, runs, capped, on_us_total;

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
	if (!leaving && ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
	return length;
}

static inline uint32_t
rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
}

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}

/* ---- the PMIC ---------------------------------------------------------------------------------------------------- */

static bool
pmic_read(uint8_t reg, uint8_t *val)
{
	uint8_t two[2] = { 0, 0 };
	uint32_t e = hakios_hsi2c_read_reg(&bus, PMIC, reg, two, 2);

	*val = two[0];
	if (e != 0) {
		say("s10 haptic: the MAX77705's %#x not read (%#x): the motor is left alone for the run\n", reg, e);
		broken = true;
	}
	return e == 0;
}

/* (old & ~mask) | (val & mask), written only on a change, read back */
static bool
pmic_update(uint8_t reg, uint8_t val, uint8_t mask, uint8_t *before)
{
	uint8_t old, want, back, msg[2];

	if (!pmic_read(reg, &old)) {
		return false;
	}
	if (before != NULL) {
		*before = old;
	}
	want = (uint8_t)((old & ~mask) | (val & mask));
	if (want != old) {
		msg[0] = reg;
		msg[1] = want;
		if (hakios_hsi2c_message(&bus, PMIC, false, msg, 2, true) != 0) {
			say("s10 haptic: the MAX77705's %#x not written: the motor is left alone for the run\n", reg);
			broken = true;
			return false;
		}
	}
	if (!pmic_read(reg, &back)) {
		return false;
	}
	if (back != want) {
		say("s10 haptic: the MAX77705's %#x reads %#x, not the %#x written: the motor is left alone for the run\n", reg,
		    back, want);
		broken = true;
		return false;
	}
	return true;
}

/* ---- the PWM ----------------------------------------------------------------------------------------------------- */

/* channel 1 counting down once from 0xFFFF (its pin not muxed yet: nothing driven), against the clock; median of 3 */
static uint32_t
pwm_measure(void)
{
	uint32_t rate[3], tcfg0 = rd(pwm, PWM_TCFG0), tcon0 = rd(pwm, PWM_TCON);

	if ((tcon0 & TCON0_START) == 0 && (tcfg0 & 0xFFu) != 0) {
		wr(pwm, PWM_TCFG0, tcfg0 & ~0xFFu);     /* prescaler 0 to 1:1, while timer 0 is idle */
	}
	wr(pwm, PWM_TCFG1, rd(pwm, PWM_TCFG1) & ~(0xFu << 4));
	for (int i = 0; i < 3; i++) {
		uint32_t tcon = rd(pwm, PWM_TCON) & ~TCON1_ALL, c0, c1;
		uint64_t t0, t1, ns;
		boolean_t was;

		wr(pwm, PWM_TCNTB1, 0xFFFF);
		wr(pwm, PWM_TCMPB1, 0);
		wr(pwm, PWM_TCON, tcon | TCON1_MANUAL);
		wr(pwm, PWM_TCON, tcon | TCON1_START);
		was = ml_set_interrupts_enabled(FALSE);
		c0 = rd(pwm, PWM_TCNTO1);
		t0 = mach_absolute_time();
		{
			uint64_t until;

			nanoseconds_to_absolutetime(100 * NSEC_PER_USEC, &until);
			until += t0;
			while (mach_absolute_time() < until) {
			}
		}
		c1 = rd(pwm, PWM_TCNTO1);
		t1 = mach_absolute_time();
		ml_set_interrupts_enabled(was);
		wr(pwm, PWM_TCON, tcon);
		absolutetime_to_nanoseconds(t1 - t0, &ns);
		if (c1 == 0 || c1 >= c0 || ns == 0) {
			say("s10 haptic: PWM channel 1 does not count (%#x then %#x): the motor is left alone\n", c0, c1);
			return 0;
		}
		rate[i] = (uint32_t)((uint64_t)(c0 - c1) * 1000000000ull / ns);
	}
	for (int a = 0; a < 2; a++) {
		for (int b = 0; b < 2 - a; b++) {
			if (rate[b] > rate[b + 1]) {
				uint32_t t = rate[b];

				rate[b] = rate[b + 1];
				rate[b + 1] = t;
			}
		}
	}
	return rate[1];
}

static uint32_t
duty_for(uint32_t intensity)
{
	uint32_t half = PERIOD_NS / 2, ns = half + (uint32_t)((uint64_t)(MAX_DUTY_NS - half) * intensity / FULL);
	uint32_t ticks = (uint32_t)(((uint64_t)ns * tin_hz + 500000000ull) / 1000000000ull), tcmp = tcnt + 1 - ticks;

	if (tcmp == tcnt + 1) {
		tcmp--;
	}
	return tcmp - 1;
}

/* pwm-samsung's config and enable: manual update, then autoreload and start; NORMAL polarity = the invert bit */
static void
pwm_run(uint32_t intensity)
{
	uint32_t tcon = (rd(pwm, PWM_TCON) & ~TCON1_ALL) | TCON1_INVERT;

	wr(pwm, PWM_TCNTB1, tcnt);
	wr(pwm, PWM_TCMPB1, duty_for(intensity));
	wr(pwm, PWM_TCON, tcon | TCON1_MANUAL);
	wr(pwm, PWM_TCON, tcon | TCON1_AUTORELOAD | TCON1_START);
}

/* the duty changed while it runs: taken at the next period */
static void
pwm_set(uint32_t intensity)
{
	wr(pwm, PWM_TCMPB1, duty_for(intensity));
}

/* autoreload off: the channel stops after this period */
static void
pwm_stop(void)
{
	if (pwm != 0 && tin_hz != 0) {
		wr(pwm, PWM_TCON, rd(pwm, PWM_TCON) & ~TCON1_AUTORELOAD);
	}
}

/* gpp3-1 to TOUT1 with its pull-down, gpg1-7 an output, high (the boost) */
static void
pins_for_motor(void)
{
	uint32_t v = rd(gpio, GPP3_PUD);

	wr(gpio, GPP3_PUD, (v & ~(0xFu << (4 * PWM_PIN))) | (0x1u << (4 * PWM_PIN)));
	v = rd(gpio, GPP3_CON);
	wr(gpio, GPP3_CON, (v & ~(0xFu << (4 * PWM_PIN))) | (0x2u << (4 * PWM_PIN)));
	wr(gpio, GPG1_DAT, rd(gpio, GPG1_DAT) | (1u << BOOST_PIN));
	v = rd(gpio, GPG1_CON);
	wr(gpio, GPG1_CON, (v & ~(0xFu << (4 * BOOST_PIN))) | (0x1u << (4 * BOOST_PIN)));
}

/* ---- the motor --------------------------------------------------------------------------------------------------- */

static bool
motor_start(uint32_t intensity)
{
	pwm_run(intensity);
	if (!pmic_update(MCONFIG, MOTOR_LRA | MOTOR_EN, MOTOR_LRA | MOTOR_EN, NULL)) {
		pwm_stop();
		return false;
	}
	motor_on = true;
	return true;
}

static void
motor_stop(void)
{
	if (!motor_on) {
		return;
	}
	if (!broken) {
		(void)pmic_update(MCONFIG, 0, MOTOR_LRA | MOTOR_EN, NULL);
	}
	pwm_stop();
	motor_on = false;
}

/* ---- /dev/hakios-haptic ------------------------------------------------------------------------------------------ */

/* From the audio server's I/O thread: never waits */
static int
haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t samples[256];
	int error = 0;

	while (uio_resid(uio) >= 2) {
		user_ssize_t bytes = uio_resid(uio);
		uint32_t peak = 0;

		if (bytes > (user_ssize_t)sizeof(samples)) {
			bytes = sizeof(samples);
		}
		bytes &= ~(user_ssize_t)1;
		if ((error = uiomove((caddr_t)samples, (int)bytes, uio)) != 0) {
			break;
		}
		for (unsigned i = 0; i < bytes / 2; i++) {
			uint32_t v = samples[i] < 0 ? (uint32_t)-(int32_t)samples[i] : (uint32_t)samples[i];

			peak = v > peak ? v : peak;
		}
		written_frames += (uint64_t)bytes / 2;
		if (peak > SILENT_BELOW && ready) {
			uint64_t now = now_us();
			bool start = heard_us == 0 || now - heard_us > HOLD_US;

			if (peak > heard_peak) {
				heard_peak = peak;
			}
			heard_us = now;
			if (start) {
				onset_us = now;
				wakeup((caddr_t)&wake_ev);
			}
		}
	}
	return error;
}

static int
haptic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw haptic_cdevsw = {
	.d_open = haptic_open, .d_close = haptic_open, .d_read = eno_rdwrt, .d_write = haptic_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static uint32_t
intensity_for(uint32_t peak)
{
	uint32_t i = (uint32_t)((uint64_t)peak * FULL / 24000);

	return i > FULL ? FULL : i < LEAST ? LEAST : i;
}

/* ---- the battery ------------------------------------------------------------------------------------------------- */

static uint64_t battery_reads, battery_failures;
static struct hakios_battery_state last_battery;
static vm_offset_t alive;                       /* ALIVE's GPIO: gpa1-6 is the MAX77705's INTB */
#define ALIVE_GPIO              0x15850000ul
#define GPA1                    0x20u
#define INTB_PIN                6u
#define QUICK_US                250000ull
static uint64_t battery_events;

static bool
word(uint8_t addr, uint8_t reg, uint16_t *w)
{
	uint8_t two[2] = { 0, 0 };

	if (hakios_hsi2c_read_reg(&bus, addr, reg, two, 2) != 0) {
		return false;
	}
	*w = (uint16_t)(two[0] | two[1] << 8);
	return true;
}

static void
battery_poll(void)
{
	struct hakios_battery_state b;
	uint16_t status, soc, temp, vcell, cur, rem, full, design, cycles, chg, cnfg06;
	bool first = battery_reads == 0;

	if (!word(GAUGE, 0x00, &status) || !word(GAUGE, 0x06, &soc) || !word(GAUGE, 0x08, &temp) ||
	    !word(GAUGE, 0x09, &vcell) || !word(GAUGE, 0x0B, &cur) || !word(GAUGE, 0x05, &rem) ||
	    !word(GAUGE, 0x35, &full) || !word(GAUGE, 0x18, &design) || !word(GAUGE, 0x17, &cycles)) {
		if (battery_failures++ < 4) {
			say("s10 battery: the fuel gauge did not answer\n");
		}
		return;
	}
	memset(&b, 0, sizeof(b));
	b.size = sizeof(b);
	b.percent_hundredths = (int32_t)((uint32_t)soc * 100 / 256);
	b.percent_hundredths = b.percent_hundredths > 10000 ? 10000 : b.percent_hundredths;
	b.voltage_uv = (int32_t)((uint64_t)vcell * 78125 / 1000);
	b.current_ua = (int32_t)(int16_t)cur * 3125 / 10;
	b.temperature_hundredths = (int32_t)(int8_t)(temp >> 8) * 100 + (int32_t)(temp & 0xFF) * 39 / 100;
	b.present = !(status & 0x08);
	b.charge_uah = (int32_t)rem * 1000;
	b.full_uah = (int32_t)full * 1000;
	b.design_uah = (int32_t)design * 1000;
	b.cycles = cycles / 100;
	if (b.voltage_uv < 2500000 || b.voltage_uv > 5000000) {
		if (battery_failures++ < 4) {
			say("s10 battery: VCELL %u reads %d mV: not believed\n", vcell, b.voltage_uv / 1000);
		}
		return;
	}
	b.status = 2;                           /* discharging, unless the charger says otherwise */
	if (word(CHARGER, 0xB3, &chg)) {
		uint8_t details0 = chg & 0xFF, dtls = (chg >> 8) & 0x0F;

		b.external = ((details0 >> 5) & 3) == 3;
		b.status = dtls <= 2 ? 1 : dtls <= 4 ? 4 : b.external ? 3 : 2;
		b.usb_type = b.external ? 2 : 0;
		if (b.external && dtls == 0x0B && battery_reads % 12 == 0) {
			say("s10 battery: the charger's watchdog had run out (CHG_DTLS 0xb): kicked\n");
		}
	}
	/* the charger's watchdog: CNFG_06 bits 1:0 <- 01 (WDTCLR), the rest as it is */
	if (word(CHARGER, 0xBD, &cnfg06)) {
		uint8_t msg[2] = { 0xBD, (uint8_t)(((cnfg06 & 0xFF) & ~0x03u) | 0x01u) };

		(void)hakios_hsi2c_message(&bus, CHARGER, false, msg, 2, true);
	}
	battery_reads++;
	hakios_battery_report(&b);
	if (first || b.external != last_battery.external || b.status != last_battery.status || battery_reads % 120 == 0) {
		say("s10 battery: %d.%02d%%, %d mV, %d mA, %d.%02d C, %s, %s; %d of %d mAh (design %d), %d cycles\n",
		    b.percent_hundredths / 100, b.percent_hundredths % 100, b.voltage_uv / 1000, b.current_ua / 1000,
		    b.temperature_hundredths / 100, (b.temperature_hundredths < 0 ? -b.temperature_hundredths : b.temperature_hundredths) % 100,
		    b.external ? "plugged in" : "on battery",
		    b.status == 1 ? "charging" : b.status == 4 ? "full" : b.status == 3 ? "not charging" : "discharging",
		    b.charge_uah / 1000, b.full_uah / 1000, b.design_uah / 1000, b.cycles);
	}
	last_battery = b;
}

/* has the charger's state changed since the last reading? (one 2-byte read; the INTB pin's level read with it) */
static bool
charger_changed(bool *intb_low)
{
	uint16_t chg;

	*intb_low = alive != 0 && !(rd(alive, GPA1 + 4) & (1u << INTB_PIN));
	if (*intb_low) {
		uint16_t irq;

		(void)word(CHARGER, 0xB0, &irq);        /* CHG_INT, cleared by the read */
	}
	if (battery_reads == 0 || !word(CHARGER, 0xB3, &chg)) {
		return false;
	}
	{
		int32_t external = ((chg & 0xFF) >> 5 & 3) == 3, dtls = chg >> 8 & 0x0F;
		int32_t status = dtls <= 2 ? 1 : dtls <= 4 ? 4 : external ? 3 : 2;     /* (as battery_poll() works it out) */

		return external != last_battery.external || status != last_battery.status;
	}
}

static void
serve(void)
{
	uint64_t last_quick = 0;
	bool intb_was_low = false;
	uint64_t on_since = 0, rest_until = 0, last_report = 0, last_battery_us = 0;
	uint32_t intensity = 0;

	while (!leaving) {
		uint64_t now = now_us(), heard = heard_us;

		if (now - last_battery_us >= BATTERY_US && !motor_on) {
			battery_poll();
			last_battery_us = now;
		} else if (alive != 0 && battery_reads != 0) {
			bool falling = !(rd(alive, GPA1 + 4) & (1u << INTB_PIN)) && !intb_was_low;

			if (falling || now - last_quick >= QUICK_US) {
				bool low;

				last_quick = now;
				if (charger_changed(&low) || falling) {
					battery_events++;
					if (battery_events <= 20) {
						say("s10 battery: %s: read now\n", falling ? "the MAX77705's INTB went low" : "the charger's state changed");
					}
					battery_poll();
					last_battery_us = now;
				}
				intb_was_low = low;
			}
		}
		if (broken) {
			/* (the motor left alone; the battery still read) */
			struct timespec ts = { 0, 100 * NSEC_PER_MSEC };

			(void)msleep((caddr_t)&wake_ev, NULL, PRIBIO, "s10battery", &ts);
			continue;
		}
		bool want = heard != 0 && now >= rest_until && (now - heard <= HOLD_US || (motor_on && now - on_since < MIN_ON_US));
		uint32_t peak = heard_peak;

		heard_peak = 0;
		if (want && !motor_on) {
			intensity = intensity_for(peak);
			if (!motor_start(intensity)) {
				continue;
			}
			on_since = now;
			runs++;
			if (runs <= 8) {
				say("s10 haptic: the motor on (Darwin's waveform peaks at %u of 32767: intensity %u of %u)\n", peak,
				    intensity, FULL);
			}
		} else if (want && motor_on) {
			if (peak != 0 && intensity_for(peak) != intensity) {
				intensity = intensity_for(peak);
				pwm_set(intensity);
			}
			if (now - on_since > MAX_ON_US) {
				motor_stop();
				on_us_total += now - on_since;
				capped++;
				rest_until = now + MAX_ON_US;
				say("s10 haptic: on for %llu s: a rest as long\n", MAX_ON_US / 1000000);
			}
		} else if (!want && motor_on) {
			motor_stop();
			on_us_total += now - on_since;
		}
		if (now - last_report >= 60000000ull && runs != 0) {
			say("s10 haptic: %llu runs of the motor, %llu ms on in all, %llu capped; %llu frames from Darwin\n", runs,
			    on_us_total / 1000, capped, written_frames);
			last_report = now;
		}
		{
			struct timespec ts = { 0, (motor_on ? 2 : 100) * NSEC_PER_MSEC };

			(void)msleep((caddr_t)&wake_ev, NULL, PRIBIO, "s10haptic", &ts);
		}
	}
	motor_stop();
	ready = false;
}

/* the PWM's clock checked (only read), its input measured, the period worked out; false: the motor is left alone */
static bool
pwm_up(void)
{
	uint32_t gate = rd(cmu, CMU_PWM_GATE);

	if ((gate & CMU_GATE_MANUAL) && !(gate & CMU_GATE_CG_VAL)) {
		say("s10 haptic: the PWM's clock is gated off (CMU_PERIC0 %#x): the PWM is not touched\n", gate);
		return false;
	}
	tin_hz = pwm_measure();
	if (tin_hz < 1000000u || tin_hz > 250000000u) {
		say("s10 haptic: the PWM's input clock measured %u Hz: not believed, the motor is left alone\n", tin_hz);
		tin_hz = 0;
		return false;
	}
	tcnt = (uint32_t)(((uint64_t)PERIOD_NS * tin_hz + 500000000ull) / 1000000000ull);
	if (tcnt < 100 || tcnt > 0xFFFF) {
		say("s10 haptic: a period of %u ns is %u counts at %u Hz: not representable\n", PERIOD_NS, tcnt, tin_hz);
		tin_hz = 0;
		return false;
	}
	tcnt--;
	return true;
}

/* the bus (for the battery and the motor), then the motor's PWM and the PMIC's haptic block; false: no bus at all */
static bool
bring_up(void)
{
	uint8_t main1 = 0, mconf = 0, rev = 0;

	cmu = ml_io_map(CMU_PERIC0_PAGE, 0x2000);
	pwm = ml_io_map(PWM_BASE, 0x1000);
	gpio = ml_io_map(PERIC0_GPIO, 0x1000);
	cmgp = ml_io_map(CMGP_GPIO, 0x1000);
	alive = ml_io_map(ALIVE_GPIO, 0x1000);
	if (cmu == 0 || pwm == 0 || gpio == 0 || cmgp == 0 || !hakios_hsi2c_map(&bus, say)) {
		say("s10 haptic: a block could not be mapped\n");
		return false;
	}
	/* the bus: its mode word and pins kept to be put back, then I2C, then the controller reset at 400 kHz */
	usi_before = *(volatile uint32_t *)bus.usi;
	gpm12_before = rd(cmgp, GPM12_CON);
	gpm13_before = rd(cmgp, GPM13_CON);
	hakios_hsi2c_power(&bus);
	wr(cmgp, GPM12_CON, (gpm12_before & ~0xFu) | 0x2u);
	wr(cmgp, GPM13_CON, (gpm13_before & ~0xFu) | 0x2u);
	hakios_hsi2c_reset(&bus);
	wr(bus.regs, 0x60, 0x00F00000u);        /* the Windows driver's 400 kHz timing from 200 MHz, the proven one */
	wr(bus.regs, 0x64, 0x000000E0u);
	wr(bus.regs, 0x68, 0x00210000u);
	bus_up = true;
	if (!pmic_read(0x00, &rev)) {
		return true;            /* (broken: the motor left alone; the battery is still tried) */
	}
	if (!pwm_up()) {
		broken = true;
		return true;
	}
	/* max77705_haptic_init_reg: the bias on, the motor off, LRA mode, the divider 128 */
	if (!pmic_update(MAINCTRL1, BIASEN, BIASEN, &main1) || !pmic_update(MCONFIG, 0, MOTOR_EN, &mconf) ||
	    !pmic_update(MCONFIG, MOTOR_LRA, MOTOR_LRA, NULL) || !pmic_update(MCONFIG, DIVIDER_128, DIVIDER_128, NULL)) {
		return true;
	}
	pins_for_motor();
	say("s10 haptic: the MAX77705 answers (ID %#x; MAINCTRL1 was %#x, MCONFIG %#x); PWM input %u Hz, period %u counts; "
	    "USI_CMGP03 was %#x: the motor plays Darwin's haptics (/dev/hakios-haptic)\n", rev, main1, mconf, tin_hz,
	    tcnt + 1, usi_before);
	ready = true;
	return true;
}

static void
haptic_thread(__unused void *arg, __unused wait_result_t result)
{
	if (bring_up()) {
		serve();
	}
	thread_terminate(current_thread());
}

void hakios_haptic_init(void);
void hakios_haptic_quiesce(void);
void hakios_haptic_pretend(uint32_t peak);

void
hakios_haptic_init(void)
{
	char platform[32] = "";
	uint32_t on = 1;
	thread_t thread;
	int major;

	if (!PE_parse_boot_argn("loader_platform", platform, sizeof(platform)) || strcmp(platform, "beyond1lte") != 0) {
		return;
	}
	if (PE_parse_boot_argn("s10_haptic", &on, sizeof(on)) && on == 0) {
		say("s10 haptic: off (s10_haptic=0)\n");
		return;
	}
	major = cdevsw_add(-1, &haptic_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL) {
		say("s10 haptic: /dev/hakios-haptic could not be made\n");
		return;
	}
	if (kernel_thread_start_priority(haptic_thread, NULL, 92, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* the run's end: the motor off, the channel stopped, the bus's mode word and pins back */
void
hakios_haptic_quiesce(void)
{
	leaving = true;
	if (!bus_up) {
		return;
	}
	if (motor_on && !broken) {
		(void)pmic_update(MCONFIG, 0, MOTOR_LRA | MOTOR_EN, NULL);
	}
	pwm_stop();
	motor_on = false;
	ready = false;
	if (bus.usi != 0 && cmgp != 0) {
		*(volatile uint32_t *)bus.usi = usi_before;
		wr(cmgp, GPM12_CON, gpm12_before);
		wr(cmgp, GPM13_CON, gpm13_before);
	}
	say("s10 haptic: at the end: %llu runs of the motor, %llu ms on in all\n", runs, on_us_total / 1000);
}

/* a test's stand-in for Darwin's waveform (hakios.mic.c): as if a write of this loudness had come */
void
hakios_haptic_pretend(uint32_t peak)
{
	if (peak > SILENT_BELOW && ready) {
		uint64_t now = now_us();

		if (peak > heard_peak) {
			heard_peak = peak;
		}
		if (heard_us == 0 || now - heard_us > HOLD_US) {
			wakeup((caddr_t)&wake_ev);
		}
		heard_us = now;
	}
}
