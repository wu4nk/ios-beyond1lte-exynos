/*
 * The Galaxy S10's speakers (beyond1lte, Exynos 9820): what iOS plays (/dev/hakios-audio) goes memory -> ABOX's RDMA0 ->
 * SPUS -> SIFS1 -> UAIF1 (DSP-A, 4 slots of 32 bits, ABOX the clock master, 6.144 MHz) -> the two Cirrus CS35L40
 * amplifiers on hsi2c_38: the bottom loudspeaker (0x40, slot 1, iOS's right channel) and the earpiece (0x41, slot 0, the
 * left). ABOX's CPU is off (no calliope firmware): RDMA0 is programmed from here and fed by a thread of ours, which polls
 * its position; the amplifiers are powered up when iOS plays and down after 3 s of silence or while iOS is muted.
 *
 * WHERE IT COMES FROM. Every register and every sequence is exynos-woa's (github.com/wu4nk/exynos-woa, the Windows port to
 * the same phones), whose Windows driver plays both speakers of the S10 and the S10e (driver_status_s10.md: "Speakers:
 * both, stereo"): drivers/Exynos9820Audio/AboxHw.c (ABOX's stage 1 and 2, RDMA0's position), AmpI2c.c (the hsi2c_38
 * master, the CS35L40's errata, OTP trim unpack, configuration, power-up and power-down), AmpOtpMap.h (otp_map_2, from
 * Cirrus' cs35l41-tables.c) and Render.c (the frame: L in slot 0, R in slot 1). Their order and values are kept as they
 * are there, because that is what was heard: ABOX's stage 1 before any stream, UAIF1 and RDMA0 running with data before
 * the amplifiers' GLOBAL_EN (no PUP_DONE otherwise), the analog gain at most the stock music value (17).
 *
 * What differs from Windows, and why:
 *   - the ring: 256 KB below 4 GB that the loader keeps for it (/chosen hakios-audio-dma; XNU's RAM on the S10 is all
 *     above 4 GB and RDMA0's address registers are 32 bits), mapped uncached here;
 *   - ABOX's SysMMU (0x18E00000) is only read: the boot leaves it passing addresses through (CTRL 4: enable bit 0 clear),
 *     and exynos-woa found that writing it without page tables stalls every ABOX master;
 *   - the volume iOS sets is taken off the samples (as hakios.exynos_abox.c does on the S9), and everything goes through
 *     the speakers' guard (hakios.guard.c: a high-pass, power averages and a peak limiter) for want of Cirrus' DSP
 *     protection; the amplifiers' digital volume stays at 0 dB.
 *
 * On by itself on this phone (loader_platform=beyond1lte: its boot-args have no room left); s10_audio=0 leaves it all
 * alone. Built as EXYNOS9820_AUDIO, in the place of the S9's EXYNOS_ABOX (it answers the same two calls:
 * hakios_exynos_abox_init() from hakios.input.c, hakios_exynos_abox_quiesce() from loader_return.c).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/hakios.audio.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
#ifndef VM_WIMG_WCOMB
#define VM_WIMG_WCOMB           0x6     /* osfmk/arm/memory_types.h: Normal, uncached */
#endif
extern boolean_t pmap_valid_address(uint64_t addr);
extern kern_return_t thread_terminate(thread_t thread);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority,
    thread_t *new_thread);
extern void loader_log_line(const char *line);
extern void hakios_audio_input_set_pull(void (*pull)(void));      /* hakios.audio.c */

void hakios_exynos_abox_init(void);
void hakios_exynos_abox_quiesce(void);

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

static void cal_report(void);

/* ---- the blocks (exynos-woa Exynos9820.h, as Exynos9820Audio.h copies them) ------------------------------------------ */

struct block {
	const char *name;
	uint32_t pa, size;
	vm_offset_t va;
};

static struct block pmu = { "PMU (AUD)", 0x15861000, 0x1000, 0 };      /* PMU 0x15860000, the page of AUD_STATUS */
static struct block cmu = { "CMU_AUD", 0x18C00000, 0x3000, 0 };
static struct block sysreg = { "SYSREG_AUD", 0x18C10000, 0x1000, 0 };
static struct block abox = { "ABOX", 0x18C50000, 0x4000, 0 };
/*
 * b1v186: the codec <-> ABOX UAIF0 link's bit clock. exynos-woa (and b1v152-185) inverted it on both sides (the codec's
 * AIF1_BCLK_INV, UAIF0 BCLK_POLARITY 0: "IB"); Samsung's own DT links UAIF0 to the CS47L93 with a plain one ("i2s", no
 * bitclock-inversion: NB). The user's "rè rè như rò điện" in the microphone: single samples wrong by 2048 or 4096 now
 * and then, bits 0-12 alike and hardly 13-15 -- bits read as their line changes, a link sampled on the wrong edge.
 * bclk_nb: both sides plain (boot-arg s10_bclk=0 the old way); s10_ab=1: the two in turn, a capture each.
 */
static bool bclk_nb = true;   /* through WDMA1 (0x3100) */
static struct block gpio_aud = { "GPIO_AUD", 0x18C60000, 0x1000, 0 };
static struct block mmu = { "SYSMMU_ABOX", 0x18E00000, 0x1000, 0 };
static struct block i2c = { "hsi2c_38", 0x109A0000, 0x1000, 0 };
static struct block peric1 = { "GPIO_PERIC1", 0x10830000, 0x1000, 0 };

static inline uint32_t
rd(struct block *b, uint32_t off)
{
	return *(volatile uint32_t *)(b->va + off);
}

static inline void
wr(struct block *b, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(b->va + off) = v;
	__builtin_arm_dsb(0xf);
}

static inline void
wr8(struct block *b, uint32_t off, uint8_t v)
{
	*(volatile uint8_t *)(b->va + off) = v;
	__builtin_arm_dsb(0xf);
}

static inline uint8_t
rd8(struct block *b, uint32_t off)
{
	return *(volatile uint8_t *)(b->va + off);
}

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}

/* spins: usable with interrupts off (the quiesce), where delay() would sleep */
static void
spin_us(uint64_t us)
{
	uint64_t interval, deadline;

	nanoseconds_to_absolutetime(us * NSEC_PER_USEC, &interval);
	for (deadline = mach_absolute_time() + interval; mach_absolute_time() < deadline;) {
	}
}

/* ---- hsi2c_38: a polled master (AmpI2c.c I2cReset / I2cXfer) ------------------------------------------------------- */

#define HSI2C_CTL               0x00
#define   HSI2C_CTL_RXCHON        (1u << 6)
#define   HSI2C_CTL_TXCHON        (1u << 7)
#define   HSI2C_CTL_MASTER        (1u << 3)
#define   HSI2C_CTL_SW_RST        (1u << 31)
#define HSI2C_FIFO_CTL          0x04
#define HSI2C_TRAIL_CTL         0x08
#define HSI2C_INT_EN            0x20
#define HSI2C_INT_STAT          0x24
#define   HSI2C_INT_DONE          (1u << 7)
#define   HSI2C_INT_ERRORS        ((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11))    /* abort, no ack, no device, timeout */
#define   HSI2C_INT_ALL           0xFFFu
#define HSI2C_ERROR_STATUS      0x2C
#define HSI2C_FIFO_STAT         0x30
#define HSI2C_TX_DATA           0x34
#define HSI2C_RX_DATA           0x38
#define HSI2C_CONF              0x40
#define HSI2C_AUTO_CONF         0x44
#define HSI2C_TIMEOUT           0x48
#define HSI2C_TRANS_STATUS      0x50
#define   HSI2C_MASTER_BUSY       (1u << 17)
#define HSI2C_TIMING_FS1        0x60
#define HSI2C_TIMING_FS2        0x64
#define HSI2C_TIMING_FS3        0x68
#define HSI2C_ADDR              0x70
#define HSI2C_USI_CON           0xC4
#define HSI2C_WAIT_US           50000u

/* PERIC1's pins: gph0-6/7 hsi2c_38 (function 3), gph1-1/2 the amplifiers' resets (low = reset) */
#define GPH0                    0x0E0
#define GPH1                    0x100
#define GPIO_DAT                0x4

static bool bus_ready;

static void
i2c_reset(void)
{
	wr(&i2c, HSI2C_CTL, rd(&i2c, HSI2C_CTL) | HSI2C_CTL_SW_RST);
	wr(&i2c, HSI2C_CTL, rd(&i2c, HSI2C_CTL) & ~HSI2C_CTL_SW_RST);
	wr(&i2c, HSI2C_USI_CON, 0);
	wr(&i2c, HSI2C_TIMING_FS1, 0x00F00000);  /* 400 kHz from the 200 MHz clock */
	wr(&i2c, HSI2C_TIMING_FS2, 0x000000E0);
	wr(&i2c, HSI2C_TIMING_FS3, 0x00210000);
	wr(&i2c, HSI2C_CTL, HSI2C_CTL_MASTER);
	wr(&i2c, HSI2C_TRAIL_CTL, 0xFFFFFF);
	wr(&i2c, HSI2C_TIMEOUT, 0);
	wr(&i2c, HSI2C_CONF, 1u << 31);         /* auto mode */
	wr(&i2c, HSI2C_FIFO_CTL, 0);
	wr(&i2c, HSI2C_AUTO_CONF, 0);
	wr(&i2c, HSI2C_ADDR, 0);
	wr(&i2c, HSI2C_INT_STAT, HSI2C_INT_ALL);
}

static uint32_t i2c_errors;

static int
i2c_xfer(uint8_t slave, bool read, uint8_t *data, uint32_t length, bool stop)
{
	uint32_t ctl, auto_conf, addr, stat = 0;
	uint64_t us;

	if (!bus_ready || length == 0 || length > 16) {
		return EINVAL;
	}
	wr(&i2c, HSI2C_TIMEOUT, rd(&i2c, HSI2C_TIMEOUT) & ~(1u << 31));
	wr(&i2c, HSI2C_FIFO_CTL, 3u | ((length & 0x7F) << 4) | ((length & 0x7F) << 16));
	ctl = (rd(&i2c, HSI2C_CTL) | HSI2C_CTL_MASTER) & ~(HSI2C_CTL_RXCHON | HSI2C_CTL_TXCHON);
	wr(&i2c, HSI2C_CTL, ctl | (read ? HSI2C_CTL_RXCHON : HSI2C_CTL_TXCHON));
	auto_conf = (rd(&i2c, HSI2C_AUTO_CONF) & ~(0xFFFFu | (1u << 16) | (1u << 17))) | length | (read ? 1u << 16 : 0) |
	    (stop ? 1u << 17 : 0);
	addr = (rd(&i2c, HSI2C_ADDR) & ~((0x3FFu << 10) | 0x3FFu | (0xFFu << 24))) | ((uint32_t)(slave & 0x7F) << 10) | (0x7u << 24);
	wr(&i2c, HSI2C_ADDR, addr);
	for (us = 0; (rd(&i2c, HSI2C_TRANS_STATUS) & HSI2C_MASTER_BUSY) != 0; us += 100) {
		if (us >= HSI2C_WAIT_US) {
			i2c_errors++;
			i2c_reset();
			return EBUSY;
		}
		spin_us(100);
	}
	wr(&i2c, HSI2C_INT_STAT, HSI2C_INT_ALL);
	wr(&i2c, HSI2C_INT_EN, HSI2C_INT_DONE | HSI2C_INT_ERRORS);
	wr(&i2c, HSI2C_AUTO_CONF, auto_conf | (1u << 31));     /* MASTER_RUN */
	if (!read) {
		for (uint32_t i = 0; i < length; i++) {
			wr8(&i2c, HSI2C_TX_DATA, data[i]);
		}
	}
	for (us = 0; us < HSI2C_WAIT_US; us += 20) {
		stat = rd(&i2c, HSI2C_INT_STAT);
		if (stat & (HSI2C_INT_DONE | HSI2C_INT_ERRORS)) {
			break;
		}
		spin_us(20);
	}
	if ((stat & (HSI2C_INT_DONE | HSI2C_INT_ERRORS)) == 0 || (stat & HSI2C_INT_ERRORS)) {
		if (i2c_errors++ < 8) {
			say("s10 audio: hsi2c_38 @%#x %s: INT_STAT %#x ERROR %#x TRANS %#x\n", slave, read ? "read" : "write", stat,
			    rd(&i2c, HSI2C_ERROR_STATUS), rd(&i2c, HSI2C_TRANS_STATUS));
		}
		i2c_reset();
		return (stat & ((1u << 9) | (1u << 10))) ? ENXIO : EIO;
	}
	wr(&i2c, HSI2C_INT_STAT, stat);
	if (read) {
		for (uint32_t i = 0; i < length; i++) {
			for (us = 0; ((rd(&i2c, HSI2C_FIFO_STAT) >> 16) & 0x7F) == 0; us += 20) {
				if (us >= HSI2C_WAIT_US) {
					i2c_errors++;
					i2c_reset();
					return ETIMEDOUT;
				}
				spin_us(20);
			}
			data[i] = rd8(&i2c, HSI2C_RX_DATA);
		}
	}
	return 0;
}

/* the CS35L40's registers: 32-bit big-endian address, 32-bit big-endian value */
static int
amp_read(uint8_t slave, uint32_t reg, uint32_t *value)
{
	uint8_t b[4] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg };
	int e = i2c_xfer(slave, false, b, 4, false);

	if (e == 0) {
		b[0] = b[1] = b[2] = b[3] = 0;
		e = i2c_xfer(slave, true, b, 4, true);
	}
	*value = e == 0 ? ((uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]) : 0;
	return e;
}

static int
amp_write(uint8_t slave, uint32_t reg, uint32_t value)
{
	uint8_t b[8] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg,
		         (uint8_t)(value >> 24), (uint8_t)(value >> 16), (uint8_t)(value >> 8), (uint8_t)value };

	return i2c_xfer(slave, false, b, 8, true);
}

static int
amp_update(uint8_t slave, uint32_t reg, uint32_t mask, uint32_t value)
{
	uint32_t old;
	int e = amp_read(slave, reg, &old);

	return e != 0 ? e : amp_write(slave, reg, (old & ~mask) | (value & mask));
}

/* ---- the two CS35L40s (AmpI2c.c) ---------------------------------------------------------------------------------- */

#define CS_DEVID                0x00000000
#define CS_REVID                0x00000004
#define CS_OTPID                0x00000010
#define CS_TEST_KEY             0x00000040
#define CS_PWR_CTRL1            0x00002014      /* bit 0 GLOBAL_EN */
#define CS_AMP_OUT_MUTE         0x00002024      /* bit 4 */
#define CS_DIG_VOL              0x00006000      /* [13:3], 1/8 dB steps, 0x4CF = mute */
#define CS_GAIN                 0x00006C04      /* [9:5] the analog gain ("AMP PCM Gain") */
#define CS_IRQ1_STATUS1         0x00010010      /* bit 24 PUP_DONE, bit 23 PDN_DONE (write 1 to clear) */
#define CS_IRQ1_STATUS3         0x00010018      /* bit 31 OTP_BOOT_ERR */
#define CS_IRQ1_STATUS4         0x0001001C      /* bit 1 OTP_BOOT_DONE */
#define CS_PUP_DONE             (1u << 24)
#define CS_PDN_DONE             (1u << 23)
#define CS_STATUS1_ERRORS       0x800281C0u     /* amp short, temperature error and warning, boost short, UVP, OVP */
#define CS_OTP_MEM0             0x00000400
#define CS_VOL_MASK             0x00003FF8u
#define CS_VOL_MUTE             (0x4CFu << 3)
#define CS_GAIN_MAX             17u             /* stock gain-media-dual-speaker (mixer_gains.xml) */

struct amp {
	uint8_t addr;
	uint8_t reset_pin;              /* gph1-N */
	const char *name;
	uint32_t rx_slot;               /* SP_FRAME_RX_SLOT (0x4820): bottom 0x1 (slot 1), earpiece 0x100 (slot 0) */
	uint32_t gain;                  /* AMP_GAIN_CTRL [9:5] */
	bool present, otp_done, configured, powered;
};

/* the gains: exynos-woa's earpiece 12; the loudspeaker 12 (its 10 + 2: "a bit quiet" on the S10), both under stock's 17 */
static struct amp amps[2] = {
	{ 0x40, 1, "bottom", 0x00000001, 12, false, false, false, false },
	{ 0x41, 2, "earpiece", 0x00000100, 12, false, false, false, false },
};

enum amp_op { OP_END, OP_WRITE, OP_RMW, OP_POLL, OP_SLOT, OP_GAIN };

struct amp_step {
	enum amp_op op;
	uint32_t reg, mask, value, ms;
};

#define TEST_KEY_OPEN   { OP_WRITE, CS_TEST_KEY, 0, 0x5555, 0 }, { OP_WRITE, CS_TEST_KEY, 0, 0xAAAA, 0 }
#define TEST_KEY_CLOSE  { OP_WRITE, CS_TEST_KEY, 0, 0xCCCC, 0 }, { OP_WRITE, CS_TEST_KEY, 0, 0x3333, 0 }

/* rows 1.x: the A0 errata */
static const struct amp_step errata_seq[] = {
	TEST_KEY_OPEN,
	{ OP_WRITE, 0x00003854, 0, 0x05180240, 0 }, { OP_WRITE, 0x00007418, 0, 0x9091A1C8, 0 },
	{ OP_WRITE, 0x00003014, 0, 0x0200EE0E, 0 }, { OP_WRITE, 0x0000381C, 0, 0x00000051, 0 },
	{ OP_WRITE, 0x00000054, 0, 0x00000004, 0 }, { OP_WRITE, 0x00010318, 0, 0x00000000, 0 },
	{ OP_WRITE, 0x00010B18, 0, 0x00000000, 0 },
	TEST_KEY_CLOSE,
	{ OP_END, 0, 0, 0, 0 },
};

/* rows 3-5: cap trims, IRQ masks, boost, hi-z, noise gate, the PLL from the 6.144 MHz SCLK, 48 kHz, the ASP's DSP-A 32-bit
 * slot, the RX slot, the DAC from ASPRX1, the gain; left muted */
static const struct amp_step config_seq[] = {
	TEST_KEY_OPEN,
	{ OP_RMW, 0x00007418, 0x00000F80, 0, 0 }, { OP_RMW, 0x0000741C, 0x0000001F, 0, 0 },
	TEST_KEY_CLOSE,
	{ OP_WRITE, 0x00010110, 0, 0x7FFCFE3F, 0 }, { OP_RMW, 0x00003808, 0x0000007F, 0x00000042, 0 },
	{ OP_RMW, 0x0000480C, 0x00000003, 0x00000003, 0 }, { OP_WRITE, 0x00006808, 0, 0x00003F26, 0 },
	{ OP_WRITE, 0x00012004, 0, 0x00010206, 0 }, { OP_WRITE, 0x00012008, 0, 0x00010206, 0 },
	{ OP_RMW, 0x00004804, 0x0000003F, 0x00000028, 0 },
	{ OP_WRITE, 0x00002C04, 0, 0x00000810, 0 }, { OP_WRITE, 0x00002C04, 0, 0x00000D10, 0 },
	{ OP_WRITE, 0x00002C04, 0, 0x00000D00, 0 }, { OP_WRITE, 0x00002C04, 0, 0x00000D00, 0 },
	{ OP_WRITE, 0x00002C04, 0, 0x00000500, 0 }, { OP_WRITE, 0x00002C04, 0, 0x00000510, 0 },
	{ OP_RMW, 0x00002C0C, 0x0000001F, 0x00000003, 0 },
	{ OP_WRITE, 0x00004808, 0, 0x20200040, 0 }, { OP_SLOT, 0x00004820, 0, 0, 0 },
	{ OP_WRITE, 0x00004840, 0, 0x00000018, 0 }, { OP_WRITE, 0x00004C00, 0, 0x00000008, 0 },
	{ OP_GAIN, CS_GAIN, 0x000003E0, 0, 0 },
	{ OP_RMW, CS_DIG_VOL, CS_VOL_MASK, CS_VOL_MUTE, 0 },
	{ OP_WRITE, CS_AMP_OUT_MUTE, 0, 0x00000010, 0 },
	{ OP_END, 0, 0, 0, 0 },
};

/* rows 6.2-6.8 (UAIF1's data already flowing) */
static const struct amp_step power_up_seq[] = {
	{ OP_WRITE, CS_IRQ1_STATUS3, 0, 0x00000002, 0 }, { OP_WRITE, 0x00004800, 0, 0x00010000, 0 },
	{ OP_RMW, 0x0000201C, 0x00000010, 0x00000010, 0 }, { OP_WRITE, 0x00002018, 0, 0x00000021, 0 },
	TEST_KEY_OPEN,
	{ OP_WRITE, 0x00002084, 0, 0x002F1AA0, 0 },
	TEST_KEY_CLOSE,
	{ OP_RMW, CS_PWR_CTRL1, 1, 1, 0 },
	{ OP_POLL, CS_IRQ1_STATUS1, CS_PUP_DONE, CS_PUP_DONE, 100 },
	{ OP_END, 0, 0, 0, 0 },
};

/* rows 8.3-8.6 (muted first) */
static const struct amp_step power_down_seq[] = {
	{ OP_RMW, CS_PWR_CTRL1, 1, 0, 0 },
	{ OP_POLL, CS_IRQ1_STATUS1, CS_PDN_DONE, CS_PDN_DONE, 100 },
	TEST_KEY_OPEN,
	{ OP_WRITE, 0x00002084, 0, 0x002F1AA3, 0 },
	TEST_KEY_CLOSE,
	{ OP_WRITE, 0x00004800, 0, 0x00000000, 0 }, { OP_WRITE, 0x00002018, 0, 0x00000000, 0 },
	{ OP_END, 0, 0, 0, 0 },
};

/* otp_map_2 (Cirrus' cs35l41-tables.c, by way of exynos-woa's AmpOtpMap.h): where each trim field of the OTP goes */
static const struct {
	uint32_t reg;
	uint8_t shift, size;
} otp_map[] = {
	{ 0x00002030,  0,  4 },	/* TRIM_OSC_FREQ_TRIM */
	{ 0x00002030,  7,  1 },	/* TRIM_OSC_TRIM_DONE */
	{ 0x0000208C, 24,  6 },	/* TST_DIGREG_VREF_TRIM */
	{ 0x00002090, 14,  4 },	/* TST_REF_TRIM */
	{ 0x00002090, 10,  4 },	/* TST_REF_TEMPCO_TRIM */
	{ 0x0000300C, 11,  4 },	/* PLL_LDOA_TST_VREF_TRIM */
	{ 0x0000394C, 23,  2 },	/* BST_ATEST_CM_VOFF */
	{ 0x00003950,  0,  7 },	/* BST_ATRIM_IADC_OFFSET */
	{ 0x00003950,  8,  7 },	/* BST_ATRIM_IADC_GAIN1 */
	{ 0x00003950, 16,  8 },	/* BST_ATRIM_IPKCOMP_OFFSET1 */
	{ 0x00003950, 24,  8 },	/* BST_ATRIM_IPKCOMP_GAIN1 */
	{ 0x00003954,  0,  7 },	/* BST_ATRIM_IADC_OFFSET2 */
	{ 0x00003954,  8,  7 },	/* BST_ATRIM_IADC_GAIN2 */
	{ 0x00003954, 16,  8 },	/* BST_ATRIM_IPKCOMP_OFFSET2 */
	{ 0x00003954, 24,  8 },	/* BST_ATRIM_IPKCOMP_GAIN2 */
	{ 0x00003958,  0,  7 },	/* BST_ATRIM_IADC_OFFSET3 */
	{ 0x00003958,  8,  7 },	/* BST_ATRIM_IADC_GAIN3 */
	{ 0x00003958, 16,  8 },	/* BST_ATRIM_IPKCOMP_OFFSET3 */
	{ 0x00003958, 24,  8 },	/* BST_ATRIM_IPKCOMP_GAIN3 */
	{ 0x0000395C,  0,  7 },	/* BST_ATRIM_IADC_OFFSET4 */
	{ 0x0000395C,  8,  7 },	/* BST_ATRIM_IADC_GAIN4 */
	{ 0x0000395C, 16,  8 },	/* BST_ATRIM_IPKCOMP_OFFSET4 */
	{ 0x0000395C, 24,  8 },	/* BST_ATRIM_IPKCOMP_GAIN4 */
	{ 0x0000416C,  0,  8 },	/* VMON_GAIN_OTP_VAL */
	{ 0x00004160,  0,  7 },	/* VMON_OFFSET_OTP_VAL */
	{ 0x0000416C,  8,  8 },	/* IMON_GAIN_OTP_VAL */
	{ 0x00004160, 16, 10 },	/* IMON_OFFSET_OTP_VAL */
	{ 0x0000416C, 16, 12 },	/* VMON_CM_GAIN_OTP_VAL */
	{ 0x0000416C, 28,  1 },	/* VMON_CM_GAIN_SIGN_OTP_VAL */
	{ 0x00004170,  0,  6 },	/* IMON_CAL_TEMPCO_OTP_VAL */
	{ 0x00004170,  6,  1 },	/* IMON_CAL_TEMPCO_SIGN_OTP */
	{ 0x00004170,  8,  6 },	/* IMON_CAL_TEMPCO2_OTP_VAL */
	{ 0x00004170, 14,  1 },	/* IMON_CAL_TEMPCO2_DN_UPB_OTP_VAL */
	{ 0x00004170, 16,  9 },	/* IMON_CAL_TEMPCO_TBASE_OTP_VAL */
	{ 0x00004360,  0,  5 },	/* TEMP_GAIN_OTP_VAL */
	{ 0x00004360,  6,  9 },	/* TEMP_OFFSET_OTP_VAL */
	{ 0x00004448,  0,  8 },	/* VP_SARADC_OFFSET */
	{ 0x00004448,  8,  8 },	/* VP_GAIN_INDEX */
	{ 0x00004448, 16,  8 },	/* VBST_SARADC_OFFSET */
	{ 0x00004448, 24,  8 },	/* VBST_GAIN_INDEX */
	{ 0x0000444C,  0,  3 },	/* ANA_SELINVREF */
	{ 0x00006E30,  0,  5 },	/* GAIN_ERR_COEFF_0 */
	{ 0x00006E30,  8,  5 },	/* GAIN_ERR_COEFF_1 */
	{ 0x00006E30, 16,  5 },	/* GAIN_ERR_COEFF_2 */
	{ 0x00006E30, 24,  5 },	/* GAIN_ERR_COEFF_3 */
	{ 0x00006E34,  0,  5 },	/* GAIN_ERR_COEFF_4 */
	{ 0x00006E34,  8,  5 },	/* GAIN_ERR_COEFF_5 */
	{ 0x00006E34, 16,  5 },	/* GAIN_ERR_COEFF_6 */
	{ 0x00006E34, 24,  5 },	/* GAIN_ERR_COEFF_7 */
	{ 0x00006E38,  0,  5 },	/* GAIN_ERR_COEFF_8 */
	{ 0x00006E38,  8,  5 },	/* GAIN_ERR_COEFF_9 */
	{ 0x00006E38, 16,  5 },	/* GAIN_ERR_COEFF_10 */
	{ 0x00006E38, 24,  5 },	/* GAIN_ERR_COEFF_11 */
	{ 0x00006E3C,  0,  5 },	/* GAIN_ERR_COEFF_12 */
	{ 0x00006E3C,  8,  5 },	/* GAIN_ERR_COEFF_13 */
	{ 0x00006E3C, 16,  5 },	/* GAIN_ERR_COEFF_14 */
	{ 0x00006E3C, 24,  5 },	/* GAIN_ERR_COEFF_15 */
	{ 0x00006E40,  0,  5 },	/* GAIN_ERR_COEFF_16 */
	{ 0x00006E40,  8,  5 },	/* GAIN_ERR_COEFF_17 */
	{ 0x00006E40, 16,  5 },	/* GAIN_ERR_COEFF_18 */
	{ 0x00006E40, 24,  5 },	/* GAIN_ERR_COEFF_19 */
	{ 0x00006E44,  0,  5 },	/* GAIN_ERR_COEFF_20 */
	{ 0x00006E48,  0, 10 },	/* VOFF_GAIN_0 */
	{ 0x00006E48, 10, 10 },	/* VOFF_GAIN_1 */
	{ 0x00006E48, 20, 10 },	/* VOFF_GAIN_2 */
	{ 0x00006E4C,  0, 10 },	/* VOFF_GAIN_3 */
	{ 0x00006E4C, 10, 10 },	/* VOFF_GAIN_4 */
	{ 0x00006E4C, 20, 10 },	/* VOFF_GAIN_5 */
	{ 0x00006E50,  0, 10 },	/* VOFF_GAIN_6 */
	{ 0x00006E50, 10, 10 },	/* VOFF_GAIN_7 */
	{ 0x00006E50, 20, 10 },	/* VOFF_GAIN_8 */
	{ 0x00006E54,  0, 10 },	/* VOFF_GAIN_9 */
	{ 0x00006E54, 10, 10 },	/* VOFF_GAIN_10 */
	{ 0x00006E54, 20, 10 },	/* VOFF_GAIN_11 */
	{ 0x00006E58,  0, 10 },	/* VOFF_GAIN_12 */
	{ 0x00006E58, 10, 10 },	/* VOFF_GAIN_13 */
	{ 0x00006E58, 20, 10 },	/* VOFF_GAIN_14 */
	{ 0x00006E5C,  0, 10 },	/* VOFF_GAIN_15 */
	{ 0x00006E5C, 10, 10 },	/* VOFF_GAIN_16 */
	{ 0x00006E5C, 20, 10 },	/* VOFF_GAIN_17 */
	{ 0x00006E60,  0, 10 },	/* VOFF_GAIN_18 */
	{ 0x00006E60, 10, 10 },	/* VOFF_GAIN_19 */
	{ 0x00006E60, 20, 10 },	/* VOFF_GAIN_20 */
	{ 0x00006E64,  0, 10 },	/* VOFF_INT1 */
	{ 0x00007418,  7,  5 },	/* DS_SPK_INT1_CAP_TRIM */
	{ 0x0000741C,  0,  5 },	/* DS_SPK_INT2_CAP_TRIM */
	{ 0x0000741C, 11,  4 },	/* DS_SPK_LPF_CAP_TRIM */
	{ 0x0000741C, 19,  4 },	/* DS_SPK_QUAN_CAP_TRIM */
	{ 0x00007434, 17,  1 },	/* FORCE_CAL */
	{ 0x00007434, 18,  7 },	/* CAL_OVERRIDE */
	{ 0x00007068,  0,  9 },	/* MODIX */
	{ 0x0000410C,  7,  1 },	/* VIMON_DLY_NOT_COMB */
	{ 0x0000400C,  0,  7 },	/* VIMON_DLY */
	{ 0x00004000, 11,  1 },	/* VMON_POL */
	{ 0x00017040,  0,  8 },	/* X_COORDINATE */
	{ 0x00017040,  8,  8 },	/* Y_COORDINATE */
	{ 0x00017040, 16,  8 },	/* WAFER_ID */
	{ 0x00017040, 24,  8 },	/* DVS */
	{ 0x00017044,  0, 24 },	/* LOT_NUMBER */
};

/* a sequence; stop_on_error false (a teardown): every row, the first failure returned */
static int
amp_run(struct amp *a, const struct amp_step *seq, const char *what, bool stop_on_error)
{
	int first = 0;

	for (unsigned i = 0; seq[i].op != OP_END; i++) {
		const struct amp_step *s = &seq[i];
		uint32_t v = 0;
		int e = 0;

		switch (s->op) {
		case OP_WRITE:
			e = amp_write(a->addr, s->reg, s->value);
			break;
		case OP_RMW:
			e = amp_update(a->addr, s->reg, s->mask, s->value);
			break;
		case OP_SLOT:
			e = amp_write(a->addr, s->reg, a->rx_slot);
			break;
		case OP_GAIN:
			e = amp_update(a->addr, s->reg, s->mask, (a->gain > CS_GAIN_MAX ? CS_GAIN_MAX : a->gain) << 5);
			break;
		case OP_POLL: {
			uint32_t ms;

			for (ms = 0;; ms++) {
				e = amp_read(a->addr, s->reg, &v);
				if (e != 0 || (v & s->mask) == s->value) {
					break;
				}
				if (ms >= s->ms) {
					e = ETIMEDOUT;
					break;
				}
				spin_us(1000);
			}
			(void)amp_write(a->addr, s->reg, s->mask);      /* write 1 to clear, after a timeout too */
			if (e != 0) {
				say("s10 audio: amp %s %s: [%#x] = %#x after %u ms\n", a->name, what, s->reg, v, ms);
			}
			break;
		}
		default:
			break;
		}
		if (e != 0) {
			say("s10 audio: amp %s %s: row %u ([%#x]) failed (%d)\n", a->name, what, i, s->reg, e);
			if (stop_on_error) {
				return e;
			}
			first = first != 0 ? first : e;
		}
	}
	return first;
}

/* rows 2.1-2.5: the OTP's trims unpacked into their registers (Cirrus' cs35l41_otp_unpack) */
static int
amp_otp_unpack(struct amp *a)
{
	uint32_t mem[32], otpid = 0, bit = 16, word = 2;
	int first = 0, e;

	first = amp_write(a->addr, CS_TEST_KEY, 0x5555);
	e = amp_write(a->addr, CS_TEST_KEY, 0xAAAA);
	first = first != 0 ? first : e;
	e = amp_read(a->addr, CS_OTPID, &otpid);
	first = first != 0 ? first : e;
	for (unsigned i = 0; i < 32; i++) {
		e = amp_read(a->addr, CS_OTP_MEM0 + 4 * i, &mem[i]);
		first = first != 0 ? first : e;
	}
	if (first != 0 || (mem[1] & ~1u) != 0x1500u || (mem[2] & 0xFFFFu) != 0x0300u || (otpid != 2 && otpid != 3)) {
		say("s10 audio: amp %s: the OTP's header is not otp_map_2's (I2C %d, OTPID %#x, MEM1 %#x, MEM2 %#x): no unpack\n",
		    a->name, first, otpid, mem[1], mem[2]);
		(void)amp_write(a->addr, CS_TEST_KEY, 0xCCCC);
		(void)amp_write(a->addr, CS_TEST_KEY, 0x3333);
		return first != 0 ? first : EIO;
	}
	for (unsigned i = 0; i < sizeof(otp_map) / sizeof(otp_map[0]); i++) {
		uint32_t size = otp_map[i].size, v;

		if (bit + size - 1 >= 32) {
			v = (uint32_t)(((uint64_t)mem[word] & (0xFFFFFFFFull << bit) & 0xFFFFFFFFull) >> bit);
			word++;
			v |= (mem[word] & (uint32_t)((1ull << (bit + size - 32)) - 1)) << (32 - bit);
			bit += size - 32;
		} else {
			v = (uint32_t)(((uint64_t)mem[word] >> bit) & ((1ull << size) - 1));
			bit += size;
		}
		if (bit == 32) {
			bit = 0;
			word++;
		}
		if (otp_map[i].reg != 0) {
			e = amp_update(a->addr, otp_map[i].reg, (uint32_t)(((1ull << size) - 1) << otp_map[i].shift), v << otp_map[i].shift);
			first = first != 0 ? first : e;
		}
	}
	e = amp_write(a->addr, CS_TEST_KEY, 0xCCCC);
	first = first != 0 ? first : e;
	e = amp_write(a->addr, CS_TEST_KEY, 0x3333);
	first = first != 0 ? first : e;
	say("s10 audio: amp %s: OTP %#x unpacked (%u fields): %d\n", a->name, otpid, (unsigned)(sizeof(otp_map) / sizeof(otp_map[0])),
	    first);
	return first;
}

static bool
amp_identify(struct amp *a)
{
	uint32_t devid = 0, revid = 0, otpid = 0, s4 = 0, s3 = 0, want;

	if (amp_read(a->addr, CS_DEVID, &devid) != 0) {
		return false;
	}
	(void)amp_read(a->addr, CS_REVID, &revid);
	(void)amp_read(a->addr, CS_OTPID, &otpid);
	(void)amp_read(a->addr, CS_IRQ1_STATUS4, &s4);
	(void)amp_read(a->addr, CS_IRQ1_STATUS3, &s3);
	want = (revid & 0x0F) % 2 ? 0x35B40u : 0x35A40u;
	say("s10 audio: amp %s (%#x): DEVID %#x REVID %#x OTPID %#x, OTP boot %s%s: %s\n", a->name, a->addr, devid, revid, otpid,
	    (s4 & 2) ? "done" : "NOT done", (s3 & (1u << 31)) ? ", OTP_BOOT_ERR" : "", devid == want ? "a CS35L40" : "NOT a CS35L40");
	return devid == want;
}

static bool
amp_boot_done(struct amp *a)
{
	uint32_t v = 0;

	for (unsigned ms = 0; ms < 100; ms++) {
		if (amp_read(a->addr, CS_IRQ1_STATUS4, &v) == 0 && (v & 2)) {
			break;
		}
		spin_us(1000);
	}
	if (!(v & 2)) {
		return false;
	}
	(void)amp_read(a->addr, CS_IRQ1_STATUS3, &v);
	return !(v & (1u << 31));
}

static void
pin_func(uint32_t bank, uint32_t pin, uint32_t func)
{
	wr(&peric1, bank, (rd(&peric1, bank) & ~(0xFu << (pin * 4))) | (func << (pin * 4)));
}

/* DAT first, then CON = output: the pin never glitches */
static void
pin_drive(uint32_t bank, uint32_t pin, bool high)
{
	uint32_t dat = rd(&peric1, bank + GPIO_DAT);

	wr(&peric1, bank + GPIO_DAT, high ? dat | (1u << pin) : dat & ~(1u << pin));
	pin_func(bank, pin, 1);
}

/* the bus up, the amplifiers found (their resets released when they do not answer), their OTP booted */
static bool
amps_init(void)
{
	bool released = false;

	say("s10 audio: the amplifiers' bus: gph0 CON %#x, gph1 CON %#x DAT %#x, hsi2c_38 CTL %#x USI_CON %#x\n", rd(&peric1, GPH0),
	    rd(&peric1, GPH1), rd(&peric1, GPH1 + GPIO_DAT), rd(&i2c, HSI2C_CTL), rd(&i2c, HSI2C_USI_CON));
	pin_func(GPH0, 6, 3);
	pin_func(GPH0, 7, 3);
	i2c_reset();
	bus_ready = true;
	for (unsigned i = 0; i < 2; i++) {
		amps[i].present = amp_identify(&amps[i]);
	}
	for (unsigned i = 0; i < 2; i++) {
		struct amp *a = &amps[i];
		uint32_t con = (rd(&peric1, GPH1) >> (a->reset_pin * 4)) & 0xF, level = (rd(&peric1, GPH1 + GPIO_DAT) >> a->reset_pin) & 1;

		if (!a->present && (con != 1 || level == 0)) {
			pin_drive(GPH1, a->reset_pin, false);
			released = true;
		}
	}
	if (released) {
		spin_us(1000);
		for (unsigned i = 0; i < 2; i++) {
			if (!amps[i].present) {
				pin_drive(GPH1, amps[i].reset_pin, true);
			}
		}
		spin_us(3000);
		say("s10 audio: the amplifiers' resets released: gph1 CON %#x DAT %#x\n", rd(&peric1, GPH1), rd(&peric1, GPH1 + GPIO_DAT));
		for (unsigned i = 0; i < 2; i++) {
			if (!amps[i].present) {
				amps[i].present = amp_identify(&amps[i]);
			}
		}
	}
	for (unsigned i = 0; i < 2; i++) {
		if (amps[i].present && !amp_boot_done(&amps[i])) {
			say("s10 audio: amp %s: its OTP did not boot: left alone\n", amps[i].name);
			amps[i].present = false;
		}
	}
	return amps[0].present || amps[1].present;
}

static void
amp_mute(struct amp *a, bool mute)
{
	if (mute) {
		(void)amp_update(a->addr, CS_DIG_VOL, CS_VOL_MASK, CS_VOL_MUTE);
		spin_us(2000);                  /* the volume's ramp */
		(void)amp_write(a->addr, CS_AMP_OUT_MUTE, 0x10);
	} else {
		(void)amp_write(a->addr, CS_AMP_OUT_MUTE, 0);
		(void)amp_update(a->addr, CS_DIG_VOL, CS_VOL_MASK, 0);    /* 0 dB: iOS's volume is taken off the samples */
	}
}

static void
amp_power_down(struct amp *a)
{
	if (!a->powered) {
		return;
	}
	amp_mute(a, true);
	(void)amp_run(a, power_down_seq, "power-down", false);
	a->powered = false;
}

/* with UAIF1 and RDMA0 running: configured (once), powered up, checked, unmuted */
static unsigned
amps_power_up(void)
{
	unsigned on = 0;

	for (unsigned i = 0; i < 2; i++) {
		struct amp *a = &amps[i];
		uint32_t s1 = 0;

		if (!a->present || a->powered) {
			on += a->powered;
			continue;
		}
		if (!a->otp_done) {
			/* (the errata and the OTP's read-modify-writes are not to be made twice: once per reset) */
			if (amp_run(a, errata_seq, "errata", true) != 0 || amp_otp_unpack(a) != 0) {
				say("s10 audio: amp %s: errata or OTP failed: it stays off\n", a->name);
				a->present = false;
				continue;
			}
			a->otp_done = true;
		}
		if (!a->configured) {
			if (amp_run(a, config_seq, "configuration", true) != 0) {
				continue;
			}
			a->configured = true;
		}
		a->powered = true;
		if (amp_run(a, power_up_seq, "power-up", true) != 0) {
			amp_power_down(a);
			continue;
		}
		(void)amp_read(a->addr, CS_IRQ1_STATUS1, &s1);
		if (s1 & CS_STATUS1_ERRORS) {
			say("s10 audio: amp %s: error bits after power-up (IRQ1_STATUS1 %#x): powered down\n", a->name, s1);
			amp_power_down(a);
			continue;
		}
		amp_mute(a, false);
		on++;
	}
	return on;
}

static void
amps_power_down(void)
{
	for (unsigned i = 0; i < 2; i++) {
		amp_power_down(&amps[i]);
	}
}

/* their own word on how they play: power, IRQ1 status (error bits), volume, gain */
static void
amps_status(const char *when)
{
	for (unsigned i = 0; i < 2; i++) {
		uint32_t pwr = 0, s1 = 0, vol = 0, gain = 0;

		if (!amps[i].present) {
			continue;
		}
		(void)amp_read(amps[i].addr, CS_PWR_CTRL1, &pwr);
		(void)amp_read(amps[i].addr, CS_IRQ1_STATUS1, &s1);
		(void)amp_read(amps[i].addr, CS_DIG_VOL, &vol);
		(void)amp_read(amps[i].addr, CS_GAIN, &gain);
		say("s10 audio: amp %s %s: PWR_CTRL1 %#x IRQ1_STATUS1 %#x%s DIG_VOL %#x GAIN %#x\n", amps[i].name, when, pwr, s1,
		    (s1 & CS_STATUS1_ERRORS) ? " (ERRORS)" : "", vol, gain);
	}
}

/* ---- ABOX (AboxHw.c) ---------------------------------------------------------------------------------------------- */

#define PMU_AUD_STATUS          0x904           /* 0x15861904, bit 0: the AUD domain on */
#define ABOX_IP_INDEX           0x0000          /* "ABOX" */
#define ABOX_VERSION            0x0004
#define ABOX_SYSPOWER_CTRL      0x0010
#define ABOX_QCHANNEL_DISABLE   0x0038
#define ABOX_ROUTE_CTRL0        0x0040
#define ABOX_SPUS_SBANK_RDMA0   0x0220
#define ABOX_UAIF1_CTRL0        0x0510
#define ABOX_UAIF1_CTRL1        0x0514
#define ABOX_UAIF1_STATUS       0x051C
#define   UAIF_SPK_ENABLE         1u
#define ABOX_RDMA0_CTRL0        0x1000
#define   RDMA_CTRL0_RESET        0x00400000u   /* BURST_LEN 8 */
#define   RDMA_FORMAT_4X32        (0x1Bu << 8)
#define   RDMA_ENABLE             1u
#define ABOX_RDMA0_BUF_STR      0x1008
#define ABOX_RDMA0_BUF_END      0x100C
#define ABOX_RDMA0_BUF_OFFSET   0x1010
#define ABOX_RDMA0_STR_POINT    0x1014
#define ABOX_RDMA0_VOL_FACTOR   0x1018
#define ABOX_RDMA0_STATUS       0x1030
#define   RDMA_PROGRESS           (1u << 31)
#define CMU_DIV_UAIF1           0x1830
#define GPIO_GPB1_CON           0x0020
#define SYSREG_MISC_CON         0x0504

static bool aud_on(void) { return (rd(&pmu, PMU_AUD_STATUS) & 1) != 0; }

/* nothing of the AUD block is read unless its domain is on (exynos-woa's rule F5) */
static bool
abox_look(void)
{
	uint32_t ip;

	if (!aud_on()) {
		say("s10 audio: the AUD power domain is off (PMU AUD_STATUS %#x): ABOX left alone\n", rd(&pmu, PMU_AUD_STATUS));
		return false;
	}
	ip = rd(&abox, ABOX_IP_INDEX);
	say("s10 audio: ABOX IP_INDEX %#x VERSION %#x, SysMMU CTRL %#x (bit 0 clear: addresses pass through), UAIF1 CTRL0 %#x, "
	    "RDMA0 CTRL0 %#x, DIV_UAIF1 %#x, gpb1 CON %#x, MISC_CON %#x\n", ip, rd(&abox, ABOX_VERSION), rd(&mmu, 0),
	    rd(&abox, ABOX_UAIF1_CTRL0), rd(&abox, ABOX_RDMA0_CTRL0), rd(&cmu, CMU_DIV_UAIF1), rd(&gpio_aud, GPIO_GPB1_CON),
	    rd(&sysreg, SYSREG_MISC_CON));
	if (ip != 0x41424F58u) {
		say("s10 audio: ABOX does not answer \"ABOX\": left alone\n");
		return false;
	}
	if (rd(&mmu, 0) & 1) {
		say("s10 audio: ABOX's SysMMU translates: RDMA0 cannot be given physical addresses; left alone\n");
		return false;
	}
	return true;
}

/* stage 1: UAIF1's 6.144 MHz BCLK, its pins, ABOX the master of a DSP-A 4 x 32 frame, RDMA0 -> SIFS1 -> UAIF1 */
static bool
abox_stage1(void)
{
	uint32_t us;

	wr(&cmu, CMU_DIV_UAIF1, (rd(&cmu, CMU_DIV_UAIF1) & ~0x1FFu) | 95u);   /* AUDIF 589.824 MHz / 96 */
	for (us = 0; (rd(&cmu, CMU_DIV_UAIF1) & (1u << 16)) && us < 1000; us += 10) {
		spin_us(10);
	}
	wr(&gpio_aud, GPIO_GPB1_CON, (rd(&gpio_aud, GPIO_GPB1_CON) & ~0xFFFFu) | 0x2222u);    /* gpb1-0..3 aud_i2s1 */
	wr(&sysreg, SYSREG_MISC_CON, 1);
	wr(&abox, ABOX_SYSPOWER_CTRL, 1);
	wr(&abox, ABOX_QCHANNEL_DISABLE, rd(&abox, ABOX_QCHANNEL_DISABLE) | (1u << 3));     /* UAIF1's BCLK kept */
	wr(&abox, ABOX_UAIF1_CTRL1, 0x1B4DF7DFu);       /* DSP-A, 4 slots x 32 bits */
	wr(&abox, ABOX_UAIF1_CTRL0, 0x01000014u);       /* ABOX the master */
	wr(&abox, ABOX_SPUS_SBANK_RDMA0, 0x02000000u);
	wr(&abox, ABOX_ROUTE_CTRL0, (rd(&abox, ABOX_ROUTE_CTRL0) & ~0xF0u) | 0x20u);       /* UAIF1 from SIFS1 */
	say("s10 audio: ABOX stage 1: DIV_UAIF1 %#x%s, gpb1 CON %#x, UAIF1 CTRL0 %#x CTRL1 %#x STATUS %#x, ROUTE_CTRL0 %#x\n",
	    rd(&cmu, CMU_DIV_UAIF1), us >= 1000 ? " (STILL BUSY)" : "", rd(&gpio_aud, GPIO_GPB1_CON), rd(&abox, ABOX_UAIF1_CTRL0),
	    rd(&abox, ABOX_UAIF1_CTRL1), rd(&abox, ABOX_UAIF1_STATUS), rd(&abox, ABOX_ROUTE_CTRL0));
	return us < 1000;
}

/*
 * ---- the ring: 16384 frames of 4 x 32 bits (341 ms, the loader's 256 KB), in periods of 512 ------------------------------
 *
 * Who writes it. Not a thread of ours woken every few milliseconds: on this phone, under the load iOS puts on it, such a
 * thread was found woken about every 85 ms (b1v077: 48000 frames a second from iOS, 9000 a second fed, the rest skipped
 * while RDMA0 went round onto old periods -- a clatter). What iOS plays comes from its audio server's real-time thread,
 * on time by design, through /dev/hakios-audio's sink: s10_sink() writes each block straight into the ring, a little
 * ahead of where RDMA0 reads (LEAD_FRAMES), and zeroes what follows it, so that a writer that stops leaves silence, not
 * the last 341 ms going round. The two clocks (iOS's by mach time, UAIF1's from CMU_AUD) drift a few frames a second:
 * a frame is dropped or doubled when the lead leaves its band, and the writer is put back at the lead when it is far
 * off (a stall, a start). Our thread only starts and stops the stream and the amplifiers, and clears the ring when
 * iOS has stopped writing.
 */

#define SLOTS                   4u
#define HW_FRAME                (SLOTS * 4u)    /* 16 bytes */
#define PERIOD_FRAMES           512u
#define PERIOD_BYTES            (PERIOD_FRAMES * HW_FRAME)
#define PERIODS                 32u
#define RING_FRAMES             (PERIODS * PERIOD_FRAMES)      /* 16384: a power of two */
#define RING_MASK               (RING_FRAMES - 1)
#define RING_BYTES              (PERIODS * PERIOD_BYTES)       /* 256 KB */
#define LEAD_FRAMES             1536u           /* 32 ms ahead of RDMA0 */
#define LEAD_LOW                768u            /* under it a frame is doubled, over LEAD_HIGH one dropped */
#define LEAD_HIGH               3072u
#define LEAD_MIN                64u             /* outside LEAD_MIN..LEAD_MAX the writer is put back at LEAD_FRAMES */
#define LEAD_MAX                8192u
#define ZERO_AHEAD              6144u           /* silence kept written after the last block (128 ms): a writer that stops */
#define POLL_MS                 5u
#define IDLE_POLL_MS            20u
#define QUIET_STOP_US           15000000ull     /* (iOS's alerts and clicks come seconds apart: each start costs ~0.1 s) */

static uint64_t ring_pa, dma_bytes;
static vm_offset_t ring;
static volatile bool rdma_on, uaif_on, quiesced;

static bool
ring_find(void)
{
	DTEntry chosen;
	void const *prop;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "hakios-audio-dma", &prop, &size) != kSuccess || size < 16) {
		say("s10 audio: no /chosen hakios-audio-dma: the loader kept no memory below 4 GB for the ring\n");
		return false;
	}
	ring_pa = ((const uint64_t *)prop)[0];
	dma_bytes = ((const uint64_t *)prop)[1];
	if (((const uint64_t *)prop)[1] < RING_BYTES || ring_pa == 0 || ring_pa + RING_BYTES > 0x100000000ull || (ring_pa & PAGE_MASK) ||
	    pmap_valid_address(ring_pa)) {
		say("s10 audio: the loader's memory (%#llx + %#llx) cannot hold the ring\n", ring_pa, ((const uint64_t *)prop)[1]);
		return false;
	}
	ring = ml_io_map_unmappable((vm_offset_t)ring_pa, round_page(RING_BYTES), VM_WIMG_WCOMB);
	if (ring == 0) {
		return false;
	}
	for (uint32_t i = 0; i < RING_BYTES / 8; i++) {
		((volatile uint64_t *)ring)[i] = 0;
	}
	return true;
}

/* stage 2: UAIF1's speaker side on, then RDMA0 on the ring (physical addresses: the SysMMU passes them through) */
static void
abox_rdma_start(void)
{
	uint32_t str = (uint32_t)ring_pa;

	wr(&abox, ABOX_RDMA0_BUF_STR, str);
	wr(&abox, ABOX_RDMA0_BUF_END, str + RING_BYTES);
	wr(&abox, ABOX_RDMA0_BUF_OFFSET, PERIOD_BYTES);
	wr(&abox, ABOX_RDMA0_STR_POINT, str);
	wr(&abox, ABOX_RDMA0_VOL_FACTOR, 0x00800000u);
	wr(&abox, ABOX_RDMA0_CTRL0, RDMA_CTRL0_RESET | RDMA_FORMAT_4X32 | RDMA_ENABLE);
	rdma_on = true;
}

static void
abox_start(void)
{
	wr(&abox, ABOX_UAIF1_CTRL0, rd(&abox, ABOX_UAIF1_CTRL0) | UAIF_SPK_ENABLE);
	uaif_on = true;
	abox_rdma_start();
}

/* RDMA0 off, until it says it is idle (50 ms at most) */
static void
abox_rdma_stop(void)
{
	uint32_t ms;

	wr(&abox, ABOX_RDMA0_CTRL0, RDMA_CTRL0_RESET);
	for (ms = 0; ms < 50 && (rd(&abox, ABOX_RDMA0_STATUS) & RDMA_PROGRESS); ms++) {
		spin_us(1000);
	}
	rdma_on = (rd(&abox, ABOX_RDMA0_STATUS) & RDMA_PROGRESS) != 0;
	if (rdma_on) {
		say("s10 audio: RDMA0 still in progress 50 ms after its stop (STATUS %#x)\n", rd(&abox, ABOX_RDMA0_STATUS));
	}
}

/* the amplifiers off first; UAIF1 off, then RDMA0 */
static void
abox_stop(void)
{
	wr(&abox, ABOX_UAIF1_CTRL0, rd(&abox, ABOX_UAIF1_CTRL0) & ~UAIF_SPK_ENABLE);
	uaif_on = false;
	abox_rdma_stop();
}

/* the headphones (below, with the codec) */
static volatile bool jack_in, hp_route, hp_broken;
static bool hp_start(void);
static void hp_stop(void);

/* RDMA0's place in the ring, in frames: the current period's first frame [27:12] plus the frames into it [11:0] */
static uint32_t
abox_position(uint32_t *status)
{
	uint32_t s = rd(&abox, ABOX_RDMA0_STATUS);

	for (int i = 0; i < 3; i++) {
		uint32_t s2 = rd(&abox, ABOX_RDMA0_STATUS);

		if (((s2 ^ s) >> 12 & 0xFFFF) == 0) {
			s = s2;
			break;
		}
		s = s2;
	}
	*status = s;
	return (((s >> 12) & 0xFFFF) + (s & 0xFFF)) & RING_MASK;
}

/* stereo 16-bit frames into the ring at `at' (wrapping): left to slot 0 (the earpiece), right to slot 1 (the bottom) */
static void
ring_put(uint32_t at, const int16_t *frames, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		volatile int32_t *d = (volatile int32_t *)(ring + ((at + i) & RING_MASK) * HW_FRAME);

		d[0] = (int32_t)frames[2 * i] * 65536;
		d[1] = (int32_t)frames[2 * i + 1] * 65536;
		d[2] = 0;
		d[3] = 0;
	}
}

static void
ring_zero(uint32_t at, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		volatile uint64_t *d = (volatile uint64_t *)(ring + ((at + i) & RING_MASK) * HW_FRAME);

		d[0] = 0;
		d[1] = 0;
	}
}

/* the ring's writer and our thread never at once (the writer never waits long: our thread holds it for a clear, < 1 ms) */
static volatile UInt32 ring_lock;

static inline void
ring_take(void)
{
	while (!OSCompareAndSwap(0, 1, &ring_lock)) {
	}
	OSMemoryBarrier();
}

static inline void
ring_give(void)
{
	OSMemoryBarrier();
	ring_lock = 0;
}

/* ---- what iOS writes, straight into the ring ------------------------------------------------------------------------- */

#define SILENCE                 8

static volatile bool direct;            /* the stream runs and the amplifiers are up: blocks go into the ring */
static uint32_t wp;                     /* where the next block goes */
static bool wp_valid;
static uint32_t zeroed_past;            /* frames already silence after wp */
static volatile uint64_t chime_until_us;
static volatile uint64_t last_sound_us, last_write_us;
static volatile uint32_t sink_peak;
static uint64_t sink_frames, fed_frames, resyncs, drops, dups;
static uint32_t lead_seen_min = UINT32_MAX, lead_seen_max;

/* iOS's volume: `below' eighths of a dB under the loudest, 10^(-below/160) in Q16 (hakios.exynos_abox.c's tables) */
static volatile uint32_t sink_below;
static const uint16_t db_whole[20] = { 65535, 58409, 52057, 46396, 41350, 36854, 32846, 29274, 26090, 23253, 20724, 18471,
	                               16462, 14672, 13076, 11654, 10387, 9257, 8250, 7353 };
static const uint16_t db_eighth[8] = { 65535, 64600, 63677, 62767, 61870, 60986, 60115, 59256 };

static uint32_t
below_gain(uint32_t below)
{
	uint32_t g = (uint32_t)db_whole[(below % 160) / 8] * db_eighth[below % 8] >> 16;

	for (uint32_t tens = below / 160; tens != 0 && g != 0; tens--) {
		g /= 10;
	}
	return below == 0 ? 65535 : g;
}

#define BLOCK_FRAMES            512u
static int16_t block_buf[(BLOCK_FRAMES + 1) * 2];

/*
 * What iOS plays while the stream is off: kept, from its first sound, until the stream and the amplifiers are up
 * (RDMA0 and UAIF1, then the CS35L40s' power-up over I2C: ~0.1 s, more under load), then written into the ring at
 * once. An alert, a click or the lock's sound is shorter than that start: without this it was all lost (b1v079: media
 * heard, iOS's notifications not). Our thread is woken by the first sound, not left to its next look.
 */
#define PREROLL_FRAMES          12288u          /* 256 ms */
static int16_t preroll[PREROLL_FRAMES * 2];
static uint32_t preroll_n;
static uint64_t preroll_lost, prerolled;
static volatile bool preroll_ok;        /* our thread: not muted, not failed */
static int wake_ev;

/*
 * b1v163, the headphones' bass (the user: "chưa có chút lực"): x/2 plus 0.91 of a one-pole low-pass at ~140 Hz, so the
 * bass sits +9 dB over the rest, whose 6 dB less the DAC gives back (HP_DAC_VOL 0x6B -> 0x77); the peaks through a
 * soft knee over 24000, not clipped.
 */
static int32_t hp_lp[2];        /* Q8 */

static int16_t
soft_knee(int32_t y)
{
	int32_t a = y < 0 ? -y : y;

	a = a <= 24000 ? a : 24000 + (a - 24000) * 8700 / (a - 24000 + 8700);
	return (int16_t)(y < 0 ? -a : a);
}

static void
hp_bass(int16_t *b, uint32_t frames)
{
	for (uint32_t i = 0; i < 2 * frames; i++) {
		int32_t x = b[i], *lp = &hp_lp[i & 1];

		*lp += (int32_t)((((int64_t)x << 8) - *lp) * 596 >> 15);
		b[i] = soft_knee((x * 16384 + (*lp >> 8) * 29819) >> 15);
	}
}

/* frames into the ring at wp: iOS's volume, then the guard, a block at a time */
static void
ring_write_frames(const int16_t *frames, uint32_t count)
{
	uint32_t g = below_gain(sink_below);

	for (uint32_t done = 0; done < count;) {
		uint32_t n = count - done < BLOCK_FRAMES ? count - done : BLOCK_FRAMES;

		for (uint32_t i = 0; i < 2 * n; i++) {
			block_buf[i] = (int16_t)(((int32_t)frames[2 * done + i] * (int32_t)g) >> 16);
		}
		if (!hp_route) {
			hakios_guard_process(block_buf, n);     /* (the speakers' guard: its 200 Hz high-pass not for headphones) */
		} else {
			hp_bass(block_buf, n);
		}
		ring_put(wp, block_buf, n);
		wp = (wp + n) & RING_MASK;
		fed_frames += n;
		done += n;
	}
}

/* from the writer's thread (iOS's audio server, real-time), under hakios.audio.c's lock: never waits for long */
static uint32_t
s10_sink(const int16_t *frames, uint32_t count)
{
	uint32_t peak = 0;

	for (uint32_t i = 0; i < 2 * count; i++) {
		uint32_t a = (uint32_t)(frames[i] < 0 ? -(int32_t)frames[i] : frames[i]);

		peak = a > peak ? a : peak;
	}
	sink_frames += count;
	if (peak > SILENCE) {
		last_sound_us = now_us();
		if (peak > sink_peak) {
			sink_peak = peak;
		}
	}
	ring_take();
	if (!direct) {
		bool first = false;

		/* the stream is off: kept for its start, from the first sound (not over the chime) */
		if (preroll_ok && now_us() >= chime_until_us && (peak > SILENCE || preroll_n != 0)) {
			uint32_t n = count < PREROLL_FRAMES - preroll_n ? count : PREROLL_FRAMES - preroll_n;

			first = preroll_n == 0;
			bcopy(frames, preroll + 2 * preroll_n, (size_t)n * 4);
			preroll_n += n;
			preroll_lost += count - n;
		}
		ring_give();
		if (first) {
			wakeup((caddr_t)&wake_ev);
		}
		return count;
	}
	if (now_us() < chime_until_us) {
		ring_give();
		return count;
	}
	{
		uint32_t status, pos = abox_position(&status), lead = (wp - pos) & RING_MASK, g = below_gain(sink_below);

		if (!wp_valid || lead < LEAD_MIN || lead > LEAD_MAX) {
			resyncs += wp_valid;
			wp = (pos + LEAD_FRAMES) & RING_MASK;
			wp_valid = true;
			zeroed_past = 0;
			lead = LEAD_FRAMES;
		}
		lead_seen_min = lead < lead_seen_min ? lead : lead_seen_min;
		lead_seen_max = lead > lead_seen_max ? lead : lead_seen_max;
		for (uint32_t done = 0; done < count;) {
			uint32_t n = count - done < BLOCK_FRAMES ? count - done : BLOCK_FRAMES, out = 0;
			const int16_t *in = frames + 2 * done;

			for (uint32_t i = 0; i < n; i++) {
				if (i == 0 && done == 0 && lead > LEAD_HIGH && n > 1) {
					drops++;        /* the writer runs ahead of UAIF1: one frame less */
					continue;
				}
				block_buf[2 * out] = (int16_t)(((int32_t)in[2 * i] * (int32_t)g) >> 16);
				block_buf[2 * out + 1] = (int16_t)(((int32_t)in[2 * i + 1] * (int32_t)g) >> 16);
				out++;
				if (i == 0 && done == 0 && lead < LEAD_LOW) {
					block_buf[2 * out] = block_buf[2 * out - 2];    /* behind: that frame twice */
					block_buf[2 * out + 1] = block_buf[2 * out - 1];
					out++;
					dups++;
				}
			}
			if (!hp_route) {
				hakios_guard_process(block_buf, out);   /* b1v155: the 200 Hz high-pass took the headphones' bass */
			} else {
				hp_bass(block_buf, out);
			}
			ring_put(wp, block_buf, out);
			wp = (wp + out) & RING_MASK;
			zeroed_past = zeroed_past > out ? zeroed_past - out : 0;
			fed_frames += out;
			done += n;
		}
		ring_zero(wp + zeroed_past, ZERO_AHEAD - zeroed_past);       /* (only what is new: the rest is silence already) */
		zeroed_past = ZERO_AHEAD;
		last_write_us = now_us();
	}
	ring_give();
	return count;
}

/*
 * The chime when the speakers are ready (once a boot, before iOS has anything to say): two notes, A5 for 0.12 s and E6
 * for 0.18 s, each with a 2 ms attack and a quadratic decay, 12 dB under full scale -- the speakers heard to work
 * whatever iOS does (its ring/silent switch keeps the system's own sounds off). Written into the ring at once.
 */
#define CHIME_FIRST             5760u
#define CHIME_FRAMES            14400u
#define CHIME_PEAK              8000
static bool chime_wanted;
static uint32_t chime_phase;
static const int16_t sine256[256] = {
	0, 804, 1608, 2410, 3212, 4011, 4808, 5602, 6393, 7179, 7962, 8739,
	9512, 10278, 11039, 11793, 12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
	18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594, 23170, 23731, 24279, 24811,
	25329, 25832, 26319, 26790, 27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
	30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971, 32137, 32285, 32412, 32521,
	32609, 32678, 32728, 32757, 32767, 32757, 32728, 32678, 32609, 32521, 32412, 32285,
	32137, 31971, 31785, 31580, 31356, 31113, 30852, 30571, 30273, 29956, 29621, 29268,
	28898, 28510, 28105, 27683, 27245, 26790, 26319, 25832, 25329, 24811, 24279, 23731,
	23170, 22594, 22005, 21403, 20787, 20159, 19519, 18868, 18204, 17530, 16846, 16151,
	15446, 14732, 14010, 13279, 12539, 11793, 11039, 10278, 9512, 8739, 7962, 7179,
	6393, 5602, 4808, 4011, 3212, 2410, 1608, 804, 0, -804, -1608, -2410,
	-3212, -4011, -4808, -5602, -6393, -7179, -7962, -8739, -9512, -10278, -11039, -11793,
	-12539, -13279, -14010, -14732, -15446, -16151, -16846, -17530, -18204, -18868, -19519, -20159,
	-20787, -21403, -22005, -22594, -23170, -23731, -24279, -24811, -25329, -25832, -26319, -26790,
	-27245, -27683, -28105, -28510, -28898, -29268, -29621, -29956, -30273, -30571, -30852, -31113,
	-31356, -31580, -31785, -31971, -32137, -32285, -32412, -32521, -32609, -32678, -32728, -32757,
	-32767, -32757, -32728, -32678, -32609, -32521, -32412, -32285, -32137, -31971, -31785, -31580,
	-31356, -31113, -30852, -30571, -30273, -29956, -29621, -29268, -28898, -28510, -28105, -27683,
	-27245, -26790, -26319, -25832, -25329, -24811, -24279, -23731, -23170, -22594, -22005, -21403,
	-20787, -20159, -19519, -18868, -18204, -17530, -16846, -16151, -15446, -14732, -14010, -13279,
	-12539, -11793, -11039, -10278, -9512, -8739, -7962, -7179, -6393, -5602, -4808, -4011,
	-3212, -2410, -1608, -804,
};

static int16_t
chime_sample(uint32_t k)
{
	bool first = k < CHIME_FIRST;
	uint32_t t = first ? k : k - CHIME_FIRST, length = first ? CHIME_FIRST : CHIME_FRAMES - CHIME_FIRST;
	int64_t a = t < 96 ? (int64_t)CHIME_PEAK * t / 96 :
	    (int64_t)CHIME_PEAK * (length - t) * (length - t) / ((int64_t)length * length);

	chime_phase += first ? 78741834u : 118112751u;  /* 880 Hz, 1320 Hz: f x 2^32 / 48000 */
	return (int16_t)(a * sine256[chime_phase >> 24] / 32767);
}

static void
chime(void)
{
	uint32_t status, at;
	int16_t two[2];

	ring_take();
	at = (abox_position(&status) + LEAD_FRAMES) & RING_MASK;
	for (uint32_t k = 0; k < CHIME_FRAMES; k++) {
		two[0] = two[1] = chime_sample(k);
		ring_put(at + k, two, 1);
	}
	ring_zero(at + CHIME_FRAMES, RING_FRAMES - CHIME_FRAMES - LEAD_FRAMES);
	chime_until_us = now_us() + (uint64_t)(LEAD_FRAMES + CHIME_FRAMES) * 1000000 / 48000;
	last_sound_us = chime_until_us;
	wp = (at + CHIME_FRAMES) & RING_MASK;   /* (what follows it is silence: cleared by our thread once played) */
	wp_valid = false;
	ring_give();
}

/* ---- our thread: the stream and the amplifiers started when iOS plays, stopped after its silence ------------------- */

static unsigned amps_on;

static bool
stream_start(void)
{
	uint32_t status, before, after, pos;
	uint64_t began = now_us();

	for (uint32_t i = 0; i < RING_BYTES / 8; i++) {
		((volatile uint64_t *)ring)[i] = 0;
	}
	hp_route = false;
	if (jack_in && !hp_broken) {
		if (hp_start()) {
			hp_route = true;
			amps_on = 0;
			goto started;
		}
		hp_broken = true;       /* (said by hp_start; the speakers for the rest of the run) */
		hakios_audio_set_route(true, false);
	}
	abox_start();
	before = abox_position(&status);
	spin_us(3000);
	after = abox_position(&status);
	say("s10 audio: the stream started: RDMA0 at %u then %u frames 3 ms later (STATUS %#x, CTRL0 %#x), UAIF1 STATUS %#x\n",
	    before, after, status, rd(&abox, ABOX_RDMA0_CTRL0), rd(&abox, ABOX_UAIF1_STATUS));
	amps_on = amps_power_up();
	amps_status("after power-up");
	if (amps_on == 0) {
		say("s10 audio: no amplifier came up: the stream stops\n");
		abox_stop();
		return false;
	}
started:
	if (chime_wanted) {
		chime_wanted = false;
		chime();
	}
	ring_take();
	if (chime_until_us > now_us()) {
		preroll_n = 0;          /* (the chime first, at boot: what came meanwhile is not played over it) */
		wp_valid = false;
	} else {
		pos = abox_position(&status);
		wp = (pos + LEAD_FRAMES) & RING_MASK;
		ring_write_frames(preroll, preroll_n);
		ring_zero(wp, ZERO_AHEAD);
		zeroed_past = ZERO_AHEAD;
		wp_valid = true;
		last_write_us = now_us();
		prerolled += preroll_n;
	}
	after = preroll_n;
	preroll_n = 0;
	direct = true;
	ring_give();
	say("s10 audio: up %llu ms after the first sound's look; %u frames iOS played meanwhile written first (%llu cut)\n",
	    (now_us() - began) / 1000, after, preroll_lost);
	return true;
}

static void
stream_stop(const char *why)
{
	struct hakios_guard_report r;

	ring_take();
	direct = false;
	wp_valid = false;
	ring_give();
	hakios_guard_take_report(&r);
	say("s10 audio: %s: the amplifiers off, then UAIF1 and RDMA0; iOS's sound peaked at %u (the guard's out %u), %llu frames "
	    "fed; %llu resyncs, %llu dropped, %llu doubled\n", why, sink_peak, r.peak_out, fed_frames, resyncs, drops, dups);
	if (hp_route) {
		hp_stop();
		hp_route = false;
		return;
	}
	amps_power_down();
	amps_on = 0;
	spin_us(1000);
	abox_stop();
}

static void
feeder(void)
{
	uint64_t last_volume = 0, last_report = 0, last_poll = 0, hw_frames = 0, hw_at_report = 0, fed_at_report = 0, late = 0;
	uint64_t worst_gap = 0;
	uint32_t generation, last_pos = 0;
	bool playing = false, muted = false, failed = false, cleared = true;

	hakios_guard_configure(true, 6 * 8);    /* +6 dB before the guard: the amplifiers sit 5 dB under stock (gain 12 of 17) */
	hakios_guard_attenuation(0);            /* reckoned at the amplifiers' loudest: the most careful */
	hakios_guard_monitor(0);
	hakios_audio_set_sink("ABOX: RDMA0 -> UAIF1 -> the CS35L40s (the S10's speakers)", s10_sink);
	say("s10 audio: /dev/hakios-audio plays through ABOX and the two CS35L40s, written into the ring by iOS's own audio "
	    "thread; they start when iOS plays (the chime first, with s10_chime=1)\n");
	{
		/* the chime only with boot-arg s10_chime=1 (b1v109: the user wants the start silent) */
		uint32_t chime = 0;

		PE_parse_boot_argn("s10_chime", &chime, sizeof(chime));
		chime_wanted = chime != 0;
	}
	last_sound_us = now_us();
	while (!quiesced) {
		uint64_t now = now_us(), sounded = last_sound_us, since = sounded > now ? 0 : now - sounded;

		if (now - last_volume >= 100000) {
			uint32_t below;
			bool m = false;

			last_volume = now;
			if (hakios_audio_volume(&below, &m, &generation)) {
				if (m != muted) {
					muted = m;
					say("s10 audio: iOS %s\n", muted ? "mutes" : "unmutes");
				}
				if (below != sink_below) {
					sink_below = below;
					say("s10 audio: iOS's volume: %u.%03u dB under the loudest\n", below / 8, below % 8 * 125);
				}
			}
		}
		if (!playing) {
			if (!failed && !muted && sounded != 0 && since < 100000) {
				sink_peak = 0;
				if (stream_start()) {
					uint32_t st;

					playing = true;
					cleared = false;
					last_report = last_poll = now_us();
					last_pos = abox_position(&st);
					hw_frames = hw_at_report = 0;
					fed_at_report = fed_frames;
					worst_gap = 0;
				} else {
					failed = true;  /* (said once; the rest of the run is silent) */
				}
			}
			preroll_ok = !failed && !muted;
			if (!preroll_ok && preroll_n != 0) {
				ring_take();
				preroll_n = 0;
				ring_give();
			}
			{
				struct timespec ts = { 0, IDLE_POLL_MS * NSEC_PER_MSEC };

				(void)msleep((caddr_t)&wake_ev, NULL, PRIBIO, "s10audio", &ts);
			}
			continue;
		}
		if (muted || since > QUIET_STOP_US) {
			stream_stop(muted ? "muted" : "three seconds of silence");
			playing = false;
			continue;
		}
		if ((jack_in && !hp_broken) != hp_route) {
			stream_stop(jack_in ? "headphones plugged in" : "the headphones pulled out");
			playing = false;
			continue;
		}
		if (!(rd(&abox, ABOX_RDMA0_CTRL0) & RDMA_ENABLE)) {
			say("s10 audio: RDMA0's ENABLE reads 0 of itself (STATUS %#x): the stream stops\n", rd(&abox, ABOX_RDMA0_STATUS));
			stream_stop("RDMA0 stopped");
			playing = false;
			failed = true;
			continue;
		}
		{
			uint64_t written = last_write_us > now ? now : last_write_us;
			uint32_t status, pos = abox_position(&status);

			hw_frames += (pos - last_pos) & RING_MASK;
			last_pos = pos;
			worst_gap = now - last_poll > worst_gap ? now - last_poll : worst_gap;
			late += now - last_poll > 300000;       /* (RDMA0 may have gone round the ring unseen: the rate below is short) */
			last_poll = now;
			/*
			 * RDMA0 has gone past the last block (iOS stopped writing, or the chime has played): the whole ring is old
			 * by now, cleared before RDMA0 comes round to it; the next block starts at the lead again
			 */
			if (!cleared && now >= chime_until_us) {
				ring_take();
				if (((wp - pos) & RING_MASK) > LEAD_MAX) {
					ring_zero(0, RING_FRAMES);
					wp_valid = false;
					cleared = true;
				}
				ring_give();
			}
			if (now - written < 20000) {
				cleared = false;
			}
			if (now - last_report >= 10000000) {
				say("s10 audio: playing: UAIF1 at %llu frames a second; iOS's blocks %llu frames a second into the ring; lead "
				    "%u..%u; %llu resyncs, %llu dropped, %llu doubled; our thread's worst gap %llu ms (%llu over 300)\n",
				    (hw_frames - hw_at_report) * 1000000 / (now - last_report),
				    (fed_frames - fed_at_report) * 1000000 / (now - last_report), lead_seen_min, lead_seen_max, resyncs, drops,
				    dups, worst_gap / 1000, late);
				amps_status("playing");
				cal_report();
				lead_seen_min = UINT32_MAX;
				lead_seen_max = 0;
				hw_at_report = hw_frames;
				fed_at_report = fed_frames;
				worst_gap = 0;
				last_report = now;
			}
		}
		delay_for_interval(POLL_MS, NSEC_PER_MSEC);
	}
}

/*
 * ---- the microphones: the CS47L93 codec on spi_2, its DMIC1/2 -> AIF1 TX -> ABOX UAIF0 -> NSRC0 -> SPUM -> SIFM0 -> WDMA1 --
 *
 * As exynos-woa's Windows driver records them on this phone (driver_status_s10.md: "Microphones: built-in mics after
 * CodecEnable 1", 2026-11-16): Codec.c (the SPI and the codec's reset, ID and BOOT_DONE), CodecTone.c (Cirrus's patch,
 * the 32 kHz clock from MCLK2, FLL1 -> SYSCLK 98.304 MHz), CodecHp.c CodecAif1Prepare (AIF1 DSP-A 4 x 32 at 48 kHz, the
 * codec its BCLK/LRCLK master: with ABOX the master the codec never got the clock), Mic.c (MICVDD, MICBIAS1, IN3L/IN4L
 * from DMIC1/2 into AIF1TX1/2, AIF1 RX on too: without it the codec drove BCLK but no LRCLK) and AboxHw.c
 * (AboxUaif0Link with UAIF0 a slave clocked from its BCLK pin, AboxCaptureStart). Their values and order are kept.
 *
 * Here: the codec is brought up once (its reset pulsed, every register at its default, the patch), then left idle; when
 * iOS opens /dev/hakios-mic the clocks, the microphones' supplies and the capture start, and a thread of ours copies
 * slot 0 (DMIC1, the main microphone) of what WDMA1 has written, the top 16 bits of each 32, into hakios.audio.c's ring
 * every 5 ms; 3 s after iOS has closed it everything goes off again. The ring: 128 KB of the loader's memory after the
 * speakers' (16 periods of 512 frames, 170 ms).
 */

static struct block spi2 = { "spi_2", 0x10470000, 0x1000, 0 };
static struct block usi_peric0 = { "SYSREG_PERIC0 (USI)", 0x10421000, 0x1000, 0 };
static struct block gpio_peric0 = { "GPIO_PERIC0", 0x10430000, 0x1000, 0 };

#define SPI_CH_CFG              0x00u
#define   SPI_CH_HS_EN            (1u << 6)
#define   SPI_CH_SW_RST           (1u << 5)
#define   SPI_CH_SLAVE            (1u << 4)
#define   SPI_CPOL_L              (1u << 3)
#define   SPI_CPHA_B              (1u << 2)
#define   SPI_CH_RXCH_ON          (1u << 1)
#define   SPI_CH_TXCH_ON          (1u << 0)
#define SPI_MODE_CFG            0x08u
#define   SPI_MODE_CH_TSZ_MASK    (3u << 29)
#define   SPI_MODE_BUS_TSZ_MASK   (3u << 17)
#define   SPI_MODE_TRAILCNT       (0x3FFu << 19)
#define   SPI_MODE_RXDMA_ON       (1u << 2)
#define   SPI_MODE_TXDMA_ON       (1u << 1)
#define   SPI_MODE_4BURST         (1u << 0)
#define SPI_SLAVE_SEL           0x0Cu
#define   SPI_SLAVE_SIG_INACT     (1u << 0)
#define SPI_INT_EN              0x10u
#define SPI_STATUS              0x14u
#define   SPI_TX_LVL(s)           (((s) >> 6) & 0x7F)
#define   SPI_RX_LVL(s)           (((s) >> 15) & 0x7F)
#define SPI_TX_DATA             0x18u
#define SPI_RX_DATA             0x1Cu
#define SPI_PACKET_CNT          0x20u
#define   SPI_PACKET_CNT_EN       (1u << 16)
#define SPI_PENDING_CLR         0x24u
#define SPI_SWAP_CFG            0x28u
#define SPI_FB_CLK              0x2Cu
#define SPI_USI_CON             0xC4u

#define USI01_MODE              0x0Cu           /* 2: SPI */
#define GPP0                    0x000u          /* gpp0-4..7: spi_2 (function 2) */
#define GPG1                    0x0A0u          /* gpg1-0: the codec's reset, low holds it */

/* the codec's registers (Cirrus's madera registers.h, as exynos-woa names them) */
#define C_SOFTWARE_RESET        0x0000u         /* reads the ID: 0x6371 for the CS47L92/93 */
#define C_HW_REVISION           0x0001u
#define C_CLOCK_32K_1           0x0100u
#define C_SYSTEM_CLOCK_1        0x0101u
#define C_SAMPLE_RATE_1         0x0102u
#define C_ASYNC_SAMPLE_RATE_1   0x0113u
#define C_MIC_CHARGE_PUMP_1     0x0200u
#define C_MIC_BIAS_CTRL_1       0x0218u
#define C_MIC_BIAS_CTRL_5       0x021Cu
#define C_INPUT_ENABLES         0x0300u
#define C_IN3L_CONTROL          0x0320u
#define C_ADC_DIG_VOL_3L        0x0321u
#define C_IN4L_CONTROL          0x0328u
#define C_ADC_DIG_VOL_4L        0x0329u
#define C_AIF1_BCLK_CTRL        0x0500u
#define C_AIF1_TX_PIN_CTRL      0x0501u
#define C_AIF1_RX_PIN_CTRL      0x0502u
#define C_AIF1_RATE_CTRL        0x0503u
#define C_AIF1_FORMAT           0x0504u
#define C_AIF1_RX_BCLK_RATE     0x0506u
#define C_AIF1_FRAME_CTRL_1     0x0507u
#define C_AIF1_FRAME_CTRL_2     0x0508u
#define C_AIF1_FRAME_CTRL_11    0x0511u
#define C_AIF1_FRAME_CTRL_12    0x0512u
#define C_AIF1_TX_ENABLES       0x0519u
#define C_AIF1_RX_ENABLES       0x051Au
#define C_AIF1TX1MIX_SRC1       0x0700u
#define C_AIF1TX2MIX_SRC1       0x0708u
#define C_GPIO5_CTRL_1          0x1708u
#define C_IRQ1_RAW_STATUS_1     0x1880u         /* bit 7 BOOT_DONE */
#define C_IRQ1_RAW_STATUS_2     0x1881u         /* bit 8 FLL1 locked */
#define C_FLL1                  0x0170u
#define   FLL1_LOCK               0x0100u

/* the ADC digital volume, 0.5 dB steps, 0x80 = 0 dB: b1v163 -6 dB (+12 dB, then 0 dB, still clipped when spoken into: "xẹt xẹt") */
#define MIC_VOL                 0x74u

static const uint16_t codec_patch16[][2] = {    /* cs47l92_patch (CodecTone.c CodecPatch16) */
	{ 0x3A2, 0x2C29 }, { 0x3A3, 0x0E00 }, { 0x281, 0x0000 }, { 0x282, 0x0000 }, { 0x4EA, 0x0100 },
	{ 0x22B, 0x0000 }, { 0x4A0, 0x0080 }, { 0x4A1, 0x0000 }, { 0x4A2, 0x0000 }, { 0x180B, 0x033F },
	{ 0x190B, 0x033F }, { 0x442, 0x0304 }, { 0x34C, 0x0003 }, { 0x124, 0x0C49 }, { 0x120, 0x0345 },
	{ 0x120, 0x0305 }, { 0x4FA, 0x5064 }, { 0x1300, 0x050E }, { 0x1302, 0x0101 }, { 0x1380, 0x02E0 },
	{ 0x1381, 0xF942 }, { 0x1382, 0x04CE }, { 0x1383, 0xFF06 }, { 0x1390, 0x0304 }, { 0x1391, 0xF8FF },
	{ 0x1392, 0x04F3 }, { 0x1393, 0xFF00 }, { 0x13A0, 0x02E0 }, { 0x13A1, 0xF942 }, { 0x13A2, 0x04CE },
	{ 0x13A3, 0xFF06 }, { 0x13B0, 0x0304 }, { 0x13B1, 0xF8FF }, { 0x13B2, 0x04F3 }, { 0x13B3, 0xFF00 },
	{ 0x412, 0x0005 }, { 0x41A, 0x0005 }, { 0x422, 0x0005 },
};

static const uint32_t codec_patch32[][2] = {    /* CodecTone.c CodecPatch32: the write sequencer's steps */
	{ 0x3030, 0x04A00C01 }, { 0x3032, 0x0225F501 }, { 0x3044, 0x04A00C00 }, { 0x3046, 0x0225FF01 },
	{ 0x3080, 0x04A00C01 }, { 0x3082, 0x0226F501 }, { 0x3094, 0x04A00C00 }, { 0x3096, 0x0226FF01 },
	{ 0x30D1, 0x04A10C01 }, { 0x30D2, 0x0227F501 }, { 0x30E4, 0x04A10C00 }, { 0x30E6, 0x0227FF01 },
	{ 0x3120, 0x04A10C01 }, { 0x3122, 0x0228F501 }, { 0x3134, 0x04A10C00 }, { 0x3136, 0x0228FF01 },
	{ 0x3170, 0x04A20C01 }, { 0x3172, 0x022B0101 }, { 0x3174, 0x0229F501 }, { 0x3184, 0x04A20C00 },
	{ 0x3186, 0x022B0100 }, { 0x3188, 0x0229FF01 }, { 0x31C0, 0x04A20C01 }, { 0x31C2, 0x022B0001 },
	{ 0x31C4, 0x022AF501 }, { 0x31D4, 0x04A20C00 }, { 0x31D6, 0x022B0000 }, { 0x31D8, 0x022AFF01 },
};

/* an FLL's numbers (CodecTone.c CODEC_FLL) */
struct codec_fll {
	const char *name;
	uint16_t ref_src, n, theta, lambda, fb_div, ref_div, gains, hp, lock_thr, fast_clk;
};

static const struct codec_fll fll_mclk2 = { "MCLK2 (32 kHz)", 1, 375, 0, 1, 4, 0, 0x23F0, 0, 2, 0 };
static const struct codec_fll fll_mclk1 = { "MCLK1 (26 MHz)", 0, 22, 0x045A, 0x0659, 1, 1, 0x21F0, 3, 8, 3 };

static bool codec_up, codec_broken;
static uint16_t saved_cp, saved_bias1;

static void
spi_flush(void)
{
	uint32_t n;

	wr(&spi2, SPI_CH_CFG, rd(&spi2, SPI_CH_CFG) & ~(SPI_CH_RXCH_ON | SPI_CH_TXCH_ON));
	wr(&spi2, SPI_PACKET_CNT, 0);
	wr(&spi2, SPI_CH_CFG, (rd(&spi2, SPI_CH_CFG) & ~SPI_CH_HS_EN) | SPI_CH_SW_RST);
	for (n = 0; n < 1000 && SPI_TX_LVL(rd(&spi2, SPI_STATUS)) != 0; n++) {
		spin_us(1);
	}
	for (n = 0; n < 1000 && SPI_RX_LVL(rd(&spi2, SPI_STATUS)) != 0; n++) {
		(void)rd(&spi2, SPI_RX_DATA);
	}
	wr(&spi2, SPI_CH_CFG, rd(&spi2, SPI_CH_CFG) & ~SPI_CH_SW_RST);
	wr(&spi2, SPI_MODE_CFG, rd(&spi2, SPI_MODE_CFG) & ~(SPI_MODE_TXDMA_ON | SPI_MODE_RXDMA_ON));
}

static void
spi_init(void)
{
	wr(&spi2, SPI_USI_CON, 0);
	wr(&spi2, SPI_SLAVE_SEL, SPI_SLAVE_SIG_INACT);
	wr(&spi2, SPI_INT_EN, 0);
	wr(&spi2, SPI_MODE_CFG, 0);
	wr(&spi2, SPI_PACKET_CNT, 0);
	wr(&spi2, SPI_PENDING_CLR, 0x1E);
	wr(&spi2, SPI_PENDING_CLR, 0);
	wr(&spi2, SPI_SWAP_CFG, 0);
	wr(&spi2, SPI_MODE_CFG, (rd(&spi2, SPI_MODE_CFG) & ~(SPI_MODE_4BURST | SPI_MODE_TRAILCNT)) | SPI_MODE_TRAILCNT);
	spi_flush();
	wr(&spi2, SPI_CH_CFG, rd(&spi2, SPI_CH_CFG) & ~(SPI_CH_SLAVE | SPI_CPOL_L | SPI_CPHA_B));     /* mode 0, master */
	wr(&spi2, SPI_MODE_CFG, rd(&spi2, SPI_MODE_CFG) & ~(SPI_MODE_BUS_TSZ_MASK | SPI_MODE_CH_TSZ_MASK));       /* 8 bits */
	wr(&spi2, SPI_FB_CLK, 1);
}

/* full duplex, at most the FIFO's 64 bytes, the chip select held round it (SpiXfer) */
static bool
spi_xfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	uint32_t ch = (rd(&spi2, SPI_CH_CFG) & ~SPI_CH_TXCH_ON) | SPI_CH_RXCH_ON, mode, us;

	mode = rd(&spi2, SPI_MODE_CFG) & ~SPI_MODE_4BURST;
	wr(&spi2, SPI_PACKET_CNT, rd(&spi2, SPI_PACKET_CNT) & ~SPI_PACKET_CNT_EN);
	wr(&spi2, SPI_PACKET_CNT, length & 0xFFFF);
	wr(&spi2, SPI_PACKET_CNT, rd(&spi2, SPI_PACKET_CNT) | SPI_PACKET_CNT_EN);
	wr(&spi2, SPI_MODE_CFG, mode);
	mode = rd(&spi2, SPI_MODE_CFG) & ~(SPI_MODE_TXDMA_ON | SPI_MODE_RXDMA_ON);
	for (uint32_t i = 0; i < length; i++) {
		wr8(&spi2, SPI_TX_DATA, tx[i]);
	}
	wr(&spi2, SPI_MODE_CFG, mode);
	wr(&spi2, SPI_CH_CFG, ch | SPI_CH_TXCH_ON);
	wr(&spi2, SPI_SLAVE_SEL, 0);
	for (us = 0; SPI_RX_LVL(rd(&spi2, SPI_STATUS)) < length; us += 10) {
		if (us >= 10000) {
			wr(&spi2, SPI_SLAVE_SEL, SPI_SLAVE_SIG_INACT);
			spi_flush();
			memset(rx, 0, length);
			return false;
		}
		spin_us(10);
	}
	for (uint32_t i = 0; i < length; i++) {
		rx[i] = rd8(&spi2, SPI_RX_DATA);
	}
	wr(&spi2, SPI_SLAVE_SEL, SPI_SLAVE_SIG_INACT);
	spi_flush();
	return true;
}

/* Madera's SPI words: a 32-bit address (bit 31 a read), 16 bits of padding, the value, all big-endian */
static void
codec_frame(uint8_t *tx, uint32_t reg, bool read)
{
	tx[0] = (uint8_t)((read ? 0x80 : 0) | ((reg >> 24) & 0x7F));
	tx[1] = (uint8_t)(reg >> 16);
	tx[2] = (uint8_t)(reg >> 8);
	tx[3] = (uint8_t)reg;
	tx[4] = tx[5] = 0;
}

static uint16_t
codec_rd(uint32_t reg)
{
	uint8_t tx[8] = { 0 }, rx[8] = { 0 };

	codec_frame(tx, reg, true);
	if (!spi_xfer(tx, rx, 8)) {
		codec_broken = true;
	}
	return (uint16_t)(rx[6] << 8 | rx[7]);
}

static void
codec_wr(uint32_t reg, uint16_t value)
{
	uint8_t tx[8], rx[8];

	codec_frame(tx, reg, false);
	tx[6] = (uint8_t)(value >> 8);
	tx[7] = (uint8_t)value;
	if (!spi_xfer(tx, rx, 8)) {
		codec_broken = true;
	}
}

static void
codec_update(uint32_t reg, uint16_t mask, uint16_t value)
{
	uint16_t old = codec_rd(reg);

	codec_wr(reg, (uint16_t)((old & ~mask) | (value & mask)));
}

static void
codec_wr32(uint32_t reg, uint32_t value)
{
	uint8_t tx[10], rx[10];

	codec_frame(tx, reg, false);
	tx[6] = (uint8_t)(value >> 24);
	tx[7] = (uint8_t)(value >> 16);
	tx[8] = (uint8_t)(value >> 8);
	tx[9] = (uint8_t)value;
	if (!spi_xfer(tx, rx, 10)) {
		codec_broken = true;
	}
}

static uint32_t
codec_rd32(uint32_t reg)
{
	uint8_t tx[10] = { 0 }, rx[10] = { 0 };

	codec_frame(tx, reg, true);
	if (!spi_xfer(tx, rx, 10)) {
		codec_broken = true;
	}
	return (uint32_t)rx[6] << 24 | (uint32_t)rx[7] << 16 | (uint32_t)rx[8] << 8 | rx[9];
}

static void
peric0_pin(uint32_t bank, uint32_t pin, uint32_t func)
{
	wr(&gpio_peric0, bank, (rd(&gpio_peric0, bank) & ~(0xFu << (pin * 4))) | func << (pin * 4));
}

/* CodecInit + CodecSetup: the reset held, the bus up, the reset let go; the ID, BOOT_DONE; the patch, the 32 kHz clock */
static bool
codec_init(void)
{
	uint16_t id, rev, raw1 = 0;
	uint32_t ms, bad16 = 0, bad32 = 0;
	size_t n16 = sizeof(codec_patch16) / sizeof(codec_patch16[0]), n32 = sizeof(codec_patch32) / sizeof(codec_patch32[0]);

	say("s10 mic: before: USI01 mode %#x, gpp0 CON %#x, gpg1 CON %#x DAT %#x, spi_2 CH_CFG %#x MODE_CFG %#x USI_CON %#x\n",
	    rd(&usi_peric0, USI01_MODE), rd(&gpio_peric0, GPP0), rd(&gpio_peric0, GPG1), rd(&gpio_peric0, GPG1 + 4),
	    rd(&spi2, SPI_CH_CFG), rd(&spi2, SPI_MODE_CFG), rd(&spi2, SPI_USI_CON));
	wr(&gpio_peric0, GPG1 + 4, rd(&gpio_peric0, GPG1 + 4) & ~1u);
	peric0_pin(GPG1, 0, 1);
	wr(&usi_peric0, USI01_MODE, 2);
	for (uint32_t pin = 4; pin < 8; pin++) {
		peric0_pin(GPP0, pin, 2);
	}
	spi_init();
	delay(2000);
	wr(&gpio_peric0, GPG1 + 4, rd(&gpio_peric0, GPG1 + 4) | 1u);
	delay(2000);
	codec_broken = false;
	id = codec_rd(C_SOFTWARE_RESET);
	rev = codec_rd(C_HW_REVISION);
	for (ms = 0; !codec_broken && ms <= 25; ms += 5) {
		raw1 = codec_rd(C_IRQ1_RAW_STATUS_1);
		if (raw1 & 0x80) {
			break;
		}
		delay(5000);
	}
	if (codec_broken || id != 0x6371 || !(raw1 & 0x80)) {
		say("s10 mic: the codec answers ID %#x (0x6371 wanted), revision %#x, IRQ1_RAW_STATUS_1 %#x%s: put back in reset; "
		    "no microphone\n", id, rev & 0xFF, raw1, codec_broken ? ", the SPI timed out" : "");
		wr(&gpio_peric0, GPG1 + 4, rd(&gpio_peric0, GPG1 + 4) & ~1u);
		return false;
	}
	for (size_t i = 0; i < n16; i++) {
		codec_wr(codec_patch16[i][0], codec_patch16[i][1]);
		bad16 += codec_rd(codec_patch16[i][0]) != codec_patch16[i][1];
	}
	for (size_t i = 0; i < n32; i++) {
		codec_wr32(codec_patch32[i][0], codec_patch32[i][1]);
		bad32 += codec_rd32(codec_patch32[i][0]) != codec_patch32[i][1];
	}
	codec_update(C_CLOCK_32K_1, 0x0043, 0x0041);    /* the 32 kHz clock on, from MCLK2 */
	say("s10 mic: the CS47L93 answers (ID %#x, revision %#x, BOOT_DONE after %u ms); Cirrus's patch: %u of %u 16-bit "
	    "and %u of %u 32-bit registers read back exact; the 32 kHz clock %#x\n", id, rev & 0xFF, ms, (unsigned)(n16 - bad16), (unsigned)n16,
	    (unsigned)(n32 - bad32), (unsigned)n32, codec_rd(C_CLOCK_32K_1));
	codec_up = !codec_broken && (bad16 < n16 || bad32 < n32);
	return codec_up;
}

static void
fll_disable(uint32_t b)
{
	codec_update(b + 0xB, 0x0001, 0);
	codec_update(b + 0x1, 0x0004, 0x0004);
	codec_update(b + 0x1, 0x0001, 0);
	for (uint32_t ms = 0; ms < 300 && (codec_rd(C_IRQ1_RAW_STATUS_2) & FLL1_LOCK); ms++) {
		delay(1000);
	}
	codec_update(b + 0x2, 0x8000, 0);
}

/* madera_fllhj_enable (CodecFllEnable) */
static bool
fll_enable(uint32_t b, const struct codec_fll *c)
{
	codec_update(b + 0x1, 0x0004, 0x0004);
	codec_wr(b + 0x2, c->n);
	codec_update(b + 0x3, 0xFFFF, c->theta);
	codec_update(b + 0x4, 0xFFFF, c->lambda);
	codec_update(b + 0x5, 0x03FF, c->fb_div);
	codec_update(b + 0x6, 0x00C0, (uint16_t)(c->ref_div << 6));
	codec_update(b + 0x8, 0xFFFF, c->gains);
	codec_update(b + 0xA, 0xC000 | 0x1000, (uint16_t)(c->hp << 14 | 0x1000));
	codec_update(b + 0xB, 0x001E, (uint16_t)(c->lock_thr << 1));
	codec_update(b + 0xD, 0x0103, c->fast_clk);
	codec_update(b + 0x1, 0xF000, (uint16_t)(c->ref_src << 12));
	codec_update(b + 0x1, 0x0001, 0x0001);
	codec_update(b + 0xB, 0x0001, 0x0001);
	codec_update(b + 0x2, 0x8000, 0x8000);
	codec_update(b + 0x1, 0x0004, 0);
	for (uint32_t ms = 0; ms <= 300; ms++) {
		if (codec_rd(C_IRQ1_RAW_STATUS_2) & FLL1_LOCK) {
			say("s10 mic: FLL1 locked to %s after %u ms\n", c->name, ms);
			return true;
		}
		delay(1000);
	}
	say("s10 mic: FLL1 did not lock to %s\n", c->name);
	return false;
}

/*
 * The codec's users (b1v152): the microphones (1) and the headphones (2) share its clocks and AIF1 -- the codec is
 * AIF1's clock master, so its BCLK/LRCLK pace UAIF0 for both -- and the SPI, one thread at a time (codec_take).
 */
#define CODEC_MIC               1u
#define CODEC_HP                2u
static volatile UInt32 codec_lock;
static unsigned clk_users;

static void
codec_take(void)
{
	while (!OSCompareAndSwap(0, 1, &codec_lock)) {
		delay(500);
	}
	OSMemoryBarrier();
}

static void
codec_give(void)
{
	OSMemoryBarrier();
	codec_lock = 0;
}

/* CodecClockOn + CodecAif1Prepare (HpMaster 1): once, for the first user; AIF1 RX on (without it no LRCLK) */
static bool
codec_clk_on(unsigned user)
{
	if (clk_users != 0) {
		clk_users |= user;
		return !codec_broken;
	}
	codec_update(C_SAMPLE_RATE_1, 0x001F, 0x0003);          /* 48 kHz */
	codec_update(C_SYSTEM_CLOCK_1, 0x870F, 0x0404);         /* 98.304 MHz from FLL1 */
	if (!fll_enable(C_FLL1, &fll_mclk2)) {
		fll_disable(C_FLL1);
		if (!fll_enable(C_FLL1, &fll_mclk1)) {
			fll_disable(C_FLL1);
			return false;
		}
	}
	codec_update(C_SYSTEM_CLOCK_1, 0x0040, 0x0040);         /* SYSCLK on */
	for (int i = 0; i < 4; i++) {
		(void)codec_rd(C_SOFTWARE_RESET);
	}
	delay(300);
	for (uint32_t i = 0; i < 4; i++) {
		codec_wr(C_GPIO5_CTRL_1 + 2 * i, 0x2000);       /* GPIO5..8: AIF1 */
	}
	codec_wr(C_AIF1_FORMAT, 0x0000);                        /* DSP-A */
	/* 6.144 MHz, the codec its master; BCLK inverted as exynos-woa has it, or not (b1v186: bclk_nb, see uaif0_polarity) */
	codec_wr(C_AIF1_BCLK_CTRL, (bclk_nb ? 0x000F : 0x008F) | 0x0020);
	codec_wr(C_AIF1_TX_PIN_CTRL, 0x0001);                   /* LRCLK master */
	codec_wr(C_AIF1_RX_PIN_CTRL, 0x0001);
	codec_wr(C_AIF1_RX_BCLK_RATE, 0x0080);                  /* 128 bit clocks a frame */
	codec_wr(C_AIF1_FRAME_CTRL_1, 0x2020);                  /* 32-bit words in 32-bit slots */
	codec_wr(C_AIF1_FRAME_CTRL_2, 0x2020);
	codec_wr(C_AIF1_FRAME_CTRL_11, 0);
	codec_wr(C_AIF1_FRAME_CTRL_12, 1);
	codec_wr(C_ASYNC_SAMPLE_RATE_1, 0x0003);
	codec_wr(C_AIF1_RATE_CTRL, 0x0000);                     /* SAMPLE_RATE_1 on SYSCLK */
	codec_update(C_AIF1_RX_ENABLES, 0x0003, 0x0003);
	clk_users = user;
	return !codec_broken;
}

static void
codec_clk_off(unsigned user)
{
	if ((clk_users & user) == 0) {
		return;
	}
	clk_users &= ~user;
	if (clk_users != 0) {
		return;
	}
	codec_update(C_AIF1_RX_ENABLES, 0x0003, 0);
	codec_update(C_SYSTEM_CLOCK_1, 0x0040, 0);
	fll_disable(C_FLL1);
}

/* MicCodecOn */
static bool
codec_mic_on(void)
{
	uint16_t v = (uint16_t)MIC_VOL;
	bool ok;

	codec_take();
	if (!codec_clk_on(CODEC_MIC)) {
		codec_give();
		return false;
	}
	/* the microphones: MICVDD (2.5 V regulated), MICBIAS1 1.8 V and both its switches, IN3L/IN4L from DMIC1/2 */
	saved_cp = codec_rd(C_MIC_CHARGE_PUMP_1);
	codec_wr(C_MIC_CHARGE_PUMP_1, 0x0005);
	delay(3000);
	saved_bias1 = codec_rd(C_MIC_BIAS_CTRL_1);
	codec_wr(C_MIC_BIAS_CTRL_1, 0x8065);
	codec_update(C_MIC_BIAS_CTRL_5, 0x0011, 0x0011);
	delay(10000);
	codec_update(C_IN3L_CONTROL, 0x9800, 0x8800);           /* the high-pass on, the DMIC's supply MICBIAS1 */
	codec_update(C_IN4L_CONTROL, 0x9800, 0x8800);
	codec_wr(C_ADC_DIG_VOL_3L, v);
	codec_wr(C_ADC_DIG_VOL_4L, (uint16_t)(0x0200 | v));
	codec_update(C_AIF1TX1MIX_SRC1, 0x00FF, 0x0014);        /* AIF1TX1 <- IN3L */
	codec_update(C_AIF1TX2MIX_SRC1, 0x00FF, 0x0016);        /* AIF1TX2 <- IN4L */
	codec_update(C_INPUT_ENABLES, 0x00A0, 0x00A0);
	codec_update(C_AIF1_TX_ENABLES, 0x0003, 0x0003);
	say("s10 mic: codec on: SYSCLK %#x, AIF1 BCLK %#x RATE %#x, MICVDD %#x, MICBIAS1 %#x/%#x, IN3L %#x vol %#x, IN4L %#x "
	    "vol %#x, AIF1TX mix %#x/%#x, inputs %#x, AIF1 TX %#x RX %#x%s\n", codec_rd(C_SYSTEM_CLOCK_1),
	    codec_rd(C_AIF1_BCLK_CTRL), codec_rd(C_AIF1_RATE_CTRL), codec_rd(C_MIC_CHARGE_PUMP_1), codec_rd(C_MIC_BIAS_CTRL_1),
	    codec_rd(C_MIC_BIAS_CTRL_5), codec_rd(C_IN3L_CONTROL), codec_rd(C_ADC_DIG_VOL_3L), codec_rd(C_IN4L_CONTROL),
	    codec_rd(C_ADC_DIG_VOL_4L), codec_rd(C_AIF1TX1MIX_SRC1), codec_rd(C_AIF1TX2MIX_SRC1), codec_rd(C_INPUT_ENABLES),
	    codec_rd(C_AIF1_TX_ENABLES), codec_rd(C_AIF1_RX_ENABLES), codec_broken ? " (THE SPI TIMED OUT)" : "");
	ok = !codec_broken;
	codec_give();
	return ok;
}

/* MicCodecOff + CodecClockOff */
static void
codec_mic_off(void)
{
	codec_take();
	codec_update(C_AIF1_TX_ENABLES, 0x0003, 0);
	codec_update(C_INPUT_ENABLES, 0x00A0, 0);
	codec_wr(C_ADC_DIG_VOL_3L, 0x0100 | 0x0080);
	codec_wr(C_ADC_DIG_VOL_4L, 0x0200 | 0x0100 | 0x0080);
	codec_update(C_AIF1TX1MIX_SRC1, 0x00FF, 0);
	codec_update(C_AIF1TX2MIX_SRC1, 0x00FF, 0);
	codec_update(C_MIC_BIAS_CTRL_5, 0x0011, 0);
	codec_wr(C_MIC_BIAS_CTRL_1, saved_bias1);
	codec_wr(C_MIC_CHARGE_PUMP_1, saved_cp);
	codec_clk_off(CODEC_MIC);
	codec_give();
}

/* ABOX's side (AboxHw.c AboxUaif0Link with HpMaster 1, AboxCaptureStart with MicWdmaIdx 1) */
#define CMU_MUX_UAIF0           0x100C          /* bit 0: 1 = UAIF0's clock from its BCLK pin; bit 16 busy */
#define CMU_DIV_UAIF0           0x182C
#define GPIO_GPB0_CON           0x0000          /* gpb0-1..4 aud_i2s0 (gpb0-0, the codec's MCLK, untouched) */
#define ABOX_ROUTE_CTRL1        0x0044          /* [3:0] NSRC0's source: 8 = UAIF0 */
#define ABOX_ROUTE_CTRL2        0x0048
#define ABOX_SPUM_CTRL0         0x0300          /* [7:4] NSRC0's chain 0 (to WDMA, no ASRC); bit 1 RSRC_RECP */
#define ABOX_SPUM_SBANK_NSRC0   0x0328
#define ABOX_UAIF0_CTRL0        0x0500
#define   UAIF_MIC_ENABLE         (1u << 1)
#define ABOX_UAIF0_CTRL1        0x0504
#define ABOX_UAIF0_STATUS       0x050C
#define ABOX_WDMA1              0x3100
#define   WDMA_CTRL               0x00
#define   WDMA_BUF_STR            0x08
#define   WDMA_BUF_END            0x0C
#define   WDMA_BUF_OFFSET         0x10
#define   WDMA_STR_POINT          0x14
#define   WDMA_VOL_FACTOR         0x18
#define   WDMA_STATUS             0x30

#define CAP_PERIOD_FRAMES       512u
#define CAP_PERIODS             16u
#define CAP_FRAMES              (CAP_PERIODS * CAP_PERIOD_FRAMES)       /* 8192: 170 ms */
#define CAP_BYTES               (CAP_FRAMES * HW_FRAME)                 /* 128 KB */
#define CAP_IDLE_STOP_US        3000000ull

static uint64_t cap_pa;
static vm_offset_t cap;
static volatile bool cap_on, uaif0_linked;
static uint32_t uaif0_saved[6], cap_saved[4];

static void
uaif0_link(void)
{
	uint32_t us;

	if (uaif0_linked) {
		return;
	}
	uaif0_saved[0] = rd(&cmu, CMU_DIV_UAIF0);
	uaif0_saved[1] = rd(&cmu, CMU_MUX_UAIF0);
	uaif0_saved[2] = rd(&gpio_aud, GPIO_GPB0_CON);
	uaif0_saved[3] = rd(&abox, ABOX_QCHANNEL_DISABLE);
	uaif0_saved[4] = rd(&abox, ABOX_UAIF0_CTRL1);
	uaif0_saved[5] = rd(&abox, ABOX_UAIF0_CTRL0);
	wr(&cmu, CMU_DIV_UAIF0, (uaif0_saved[0] & ~0x1FFu) | 95u);
	for (us = 0; (rd(&cmu, CMU_DIV_UAIF0) & (1u << 16)) && us < 1000; us += 10) {
		spin_us(10);
	}
	wr(&cmu, CMU_MUX_UAIF0, rd(&cmu, CMU_MUX_UAIF0) | 1u);
	for (us = 0; (rd(&cmu, CMU_MUX_UAIF0) & (1u << 16)) && us < 1000; us += 10) {
		spin_us(10);
	}
	wr(&gpio_aud, GPIO_GPB0_CON, (rd(&gpio_aud, GPIO_GPB0_CON) & ~0x000FFFF0u) | 0x00022220u);
	wr(&abox, ABOX_QCHANNEL_DISABLE, rd(&abox, ABOX_QCHANNEL_DISABLE) | (1u << 2));     /* UAIF0's BCLK kept */
	wr(&abox, ABOX_UAIF0_CTRL1, 0x1B4DF7DFu | (bclk_nb ? 1u << 23 : 0));    /* DSP-A, 4 slots x 32 bits; BCLK_POLARITY */
	wr(&abox, ABOX_UAIF0_CTRL0, 0x01000010u);       /* a slave: the codec drives BCLK and LRCLK */
	uaif0_linked = true;
	say("s10 mic: UAIF0 linked: DIV_UAIF0 %#x -> %#x, MUX_UAIF0 %#x -> %#x, gpb0 CON %#x -> %#x, UAIF0 CTRL0 %#x CTRL1 %#x\n",
	    uaif0_saved[0], rd(&cmu, CMU_DIV_UAIF0), uaif0_saved[1], rd(&cmu, CMU_MUX_UAIF0), uaif0_saved[2],
	    rd(&gpio_aud, GPIO_GPB0_CON), rd(&abox, ABOX_UAIF0_CTRL0), rd(&abox, ABOX_UAIF0_CTRL1));
}

static void
capture_start(void)
{
	uint32_t str = (uint32_t)cap_pa;

	for (uint32_t i = 0; i < CAP_BYTES / 8; i++) {
		((volatile uint64_t *)cap)[i] = 0;
	}
	uaif0_link();
	cap_saved[0] = rd(&abox, ABOX_ROUTE_CTRL1);
	cap_saved[1] = rd(&abox, ABOX_SPUM_CTRL0);
	cap_saved[2] = rd(&abox, ABOX_SPUM_SBANK_NSRC0);
	cap_saved[3] = rd(&abox, ABOX_ROUTE_CTRL2);
	wr(&abox, ABOX_SPUM_SBANK_NSRC0, 0x02000400u);
	wr(&abox, ABOX_SPUM_CTRL0, (cap_saved[1] & ~0xF0u) | 0x2u);
	wr(&abox, ABOX_ROUTE_CTRL1, (cap_saved[0] & ~0xFu) | 0x8u);
	wr(&abox, ABOX_WDMA1 + WDMA_BUF_STR, str);
	wr(&abox, ABOX_WDMA1 + WDMA_BUF_END, str + CAP_BYTES);
	wr(&abox, ABOX_WDMA1 + WDMA_BUF_OFFSET, CAP_PERIOD_FRAMES * HW_FRAME);
	wr(&abox, ABOX_WDMA1 + WDMA_STR_POINT, str);
	wr(&abox, ABOX_WDMA1 + WDMA_VOL_FACTOR, 0x00800000u);
	wr(&abox, ABOX_WDMA1 + WDMA_CTRL, RDMA_CTRL0_RESET | RDMA_FORMAT_4X32 | RDMA_ENABLE);
	cap_on = true;
	wr(&abox, ABOX_UAIF0_CTRL0, rd(&abox, ABOX_UAIF0_CTRL0) | UAIF_MIC_ENABLE);
}

static void
capture_stop(void)
{
	uint32_t ms;

	wr(&abox, ABOX_UAIF0_CTRL0, rd(&abox, ABOX_UAIF0_CTRL0) & ~UAIF_MIC_ENABLE);
	wr(&abox, ABOX_WDMA1 + WDMA_CTRL, RDMA_CTRL0_RESET);
	for (ms = 0; ms < 50 && (rd(&abox, ABOX_WDMA1 + WDMA_STATUS) & RDMA_PROGRESS); ms++) {
		spin_us(1000);
	}
	cap_on = (rd(&abox, ABOX_WDMA1 + WDMA_STATUS) & RDMA_PROGRESS) != 0;
	wr(&abox, ABOX_ROUTE_CTRL1, cap_saved[0]);
	wr(&abox, ABOX_SPUM_CTRL0, cap_saved[1]);
	wr(&abox, ABOX_SPUM_SBANK_NSRC0, cap_saved[2]);
	wr(&abox, ABOX_ROUTE_CTRL2, cap_saved[3]);
	if (cap_on) {
		say("s10 mic: WDMA1 still in progress 50 ms after its stop (STATUS %#x)\n", rd(&abox, ABOX_WDMA1 + WDMA_STATUS));
	}
}

/* WDMA1's place in the ring in frames, read as RDMA0's */
static uint32_t
capture_position(uint32_t *status)
{
	uint32_t s = rd(&abox, ABOX_WDMA1 + WDMA_STATUS);

	for (int i = 0; i < 3; i++) {
		uint32_t s2 = rd(&abox, ABOX_WDMA1 + WDMA_STATUS);

		if (((s2 ^ s) >> 12 & 0xFFFF) == 0) {
			s = s2;
			break;
		}
		s = s2;
	}
	*status = s;
	return (((s >> 12) & 0xFFFF) + (s & 0xFFF)) % CAP_FRAMES;
}


/*
 * ---- the headphones (b1v152): the 3.5 mm jack, the CS47L93's HPOUT2 ---------------------------------------------------
 *
 * As exynos-woa's Windows driver plays them on the S10e (notes/d8-jack-windows.md: "Codec master works", user: "yeah i
 * can hear it now"): CodecJack.c (JD1/JD2 and the clamp in mode 8; IRQ1_RAW_STATUS_7 bit 4 clear = plugged in) and
 * CodecHp.c (HpMaster 1): the codec AIF1's clock master on SYSCLK, as for the microphones; ABOX UAIF0 its slave
 * (uaif0_link), fed from SIFS1 instead of UAIF1 (ROUTE_CTRL0 [3:0] 2, [7:4] 0: one UAIF at a time), so RDMA0 runs on
 * the codec's clock; OUT2L/R mixed from AIF1RX1/2 (slots 0/1: iOS's left and right), OUT2 on, 12 ms, its short-circuit
 * flags read, then its DAC volume. Stopping: muted, OUT2 off, 2 ms, RDMA0 stopped, the clocks given back, the route
 * back to the speakers. The jack is read every 500 ms by the microphones' thread (it owns the codec's bring-up) and
 * taken after two reads alike; a change while playing stops the stream, which starts again on the other output.
 * iOS is told (hakios_audio_set_route: the plug-in's kAudioDevicePropertyJackIsConnected). Boot-arg s10_hp=0: never.
 */
#define C_HEADPHONE_DETECT_0    0x0299u         /* bit 15 the output's clamp (madera's extcon, a jack going in or out) */
#define C_MICD_CLAMP_CONTROL    0x02C6u
#define C_JACK_DETECT_ANALOGUE  0x02D3u
#define C_OUTPUT_ENABLES_1      0x0400u         /* 0x000C OUT2L and OUT2R */
#define C_OUTPUT_VOLUME_RAMP    0x0409u         /* [6:4] OUT_VD_RAMP, [2:0] OUT_VI_RAMP (madera.h) */
#define C_DAC_DIG_VOL_2L        0x0419u
#define C_DAC_DIG_VOL_2R        0x041Du
#define C_OUT2LMIX_SRC1         0x0690u
#define C_OUT2RMIX_SRC1         0x0698u
#define C_IRQ1_RAW_STATUS_7     0x1886u         /* bit 4 MICD_CLAMP: clear = something in the jack */
#define C_IRQ1_RAW_STATUS_12    0x188Bu         /* 0x000C HP2L/R short circuit */
#define C_INTERRUPT_DEBOUNCE_7  0x1A06u
/* the DAC's volume: stock media-on-headset, 0x6B (-10.5 dB); iOS's samples come without the speakers' guard (b1v155) */
#define HP_DAC_VOL              0x77u     /* b1v163: +6 dB for hp_bass's x/2 (was 0x6B) */
#define ABOX_UAIF0_SPK          1u

static bool jack_ready, hp_allowed = true, jack_paused;
static uint16_t jack_clamp0, jack_jd0;
static uint32_t hp_route_saved, jack_reads, jack_changes;
static uint16_t jack_raw;
static char hp_note[300] = "no start on the headphones yet", jack_note[200] = "the jack's detection not set up (the codec not up?)";

/* (the codec taken) */
static void
jack_begin(void)
{
	uint32_t want = 1;

	if (PE_parse_boot_argn("s10_hp", &want, sizeof(want)) && want == 0) {
		hp_allowed = false;
		say("s10 hp: s10_hp=0: the headphone jack is not watched\n");
		return;
	}
	jack_clamp0 = codec_rd(C_MICD_CLAMP_CONTROL);
	jack_jd0 = codec_rd(C_JACK_DETECT_ANALOGUE);
	codec_update(C_INTERRUPT_DEBOUNCE_7, 0x0015, 0x0015);
	codec_update(C_MICD_CLAMP_CONTROL, 0x000F, 0x0008);
	codec_update(C_JACK_DETECT_ANALOGUE, 0x0003, 0x0003);
	delay(2000);
	jack_ready = !codec_broken;
	snprintf(jack_note, sizeof(jack_note), "detection on%s: MICD_CLAMP %#x, JACK_DETECT %#x, DEBOUNCE_7 %#x, RAW_7 at first %#x",
	    jack_ready ? "" : " (THE SPI FAILED)", codec_rd(C_MICD_CLAMP_CONTROL), codec_rd(C_JACK_DETECT_ANALOGUE),
	    codec_rd(C_INTERRUPT_DEBOUNCE_7), codec_rd(C_IRQ1_RAW_STATUS_7));
	say("s10 hp: the jack's %s\n", jack_note);
	if (jack_ready) {
		hakios_audio_set_route(false, false);
	}
}

static void
jack_poll(void)
{
	static bool last, known;
	static unsigned alike;
	uint16_t r7;
	bool in;

	if (!jack_ready || codec_broken || jack_paused) {
		return;
	}
	codec_take();
	r7 = codec_rd(C_IRQ1_RAW_STATUS_7);
	codec_give();
	if (codec_broken) {
		return;
	}
	in = (r7 & 0x0010) == 0;
	jack_raw = r7;
	/* b1v153: "known && ..." here kept alike at 1 for ever (known is set below only from alike 2): never a change */
	alike = jack_reads > 0 && in == last ? alike + 1 : 1;
	jack_reads++;
	last = in;
	if (alike >= 2 && (!known || in != jack_in)) {
		known = true;
		jack_in = in;
		jack_changes++;
		if (!in) {
			hp_broken = false;      /* (a start that failed is tried again at the next plug) */
		}
		say("s10 hp: the jack: %s (IRQ1_RAW_STATUS_7 %#x)\n", in ? "HEADPHONES PLUGGED IN" : "nothing plugged in", r7);
		hakios_audio_set_route(in, in && !hp_broken);
	}
}

/* the headphones on: the codec's side, then ABOX's, then the output; false: nothing of it left on */
static bool
hp_start(void)
{
	uint32_t status, before, after;
	uint16_t clamp, shorted;

	codec_take();
	if (!codec_clk_on(CODEC_HP)) {
		codec_clk_off(CODEC_HP);
		codec_give();
		snprintf(hp_note, sizeof(hp_note), "the last start: THE CODEC'S CLOCKS DID NOT COME UP");
		say("s10 hp: the codec's clocks did not come up\n");
		return false;
	}
	codec_update(C_OUT2LMIX_SRC1, 0x00FF, 0x0020);          /* OUT2L <- AIF1RX1 */
	codec_update(C_OUT2RMIX_SRC1, 0x00FF, 0x0021);          /* OUT2R <- AIF1RX2 */
	codec_give();
	uaif0_link();
	hp_route_saved = rd(&abox, ABOX_ROUTE_CTRL0);
	wr(&abox, ABOX_ROUTE_CTRL0, (hp_route_saved & ~0xFFu) | 0x02u);  /* UAIF0 from SIFS1; UAIF1 from nothing */
	wr(&abox, ABOX_UAIF0_CTRL0, rd(&abox, ABOX_UAIF0_CTRL0) | ABOX_UAIF0_SPK);
	abox_rdma_start();
	before = abox_position(&status);
	spin_us(3000);
	after = abox_position(&status);
	codec_take();
	clamp = codec_rd(C_HEADPHONE_DETECT_0);
	if (!(clamp & 0x8000) && before != after) {
		/*
		 * b1v189: "tai nghe bị tạch phát khi mới mở nhạc": the DAC (muted by hp_stop()) was unmuted at once into the
		 * music already playing. The unmute now ramps up, 2 ms per 6 dB (OUT_VI_RAMP 3), from the output turned on
		 * with the DAC still muted.
		 */
		codec_wr(C_DAC_DIG_VOL_2L, 0x0200 | 0x0100 | HP_DAC_VOL);
		codec_wr(C_DAC_DIG_VOL_2R, 0x0200 | 0x0100 | HP_DAC_VOL);
		codec_update(C_OUTPUT_VOLUME_RAMP, 0x0007, 0x0003);
		codec_update(C_OUTPUT_ENABLES_1, 0x000C, 0x000C);
		delay(12000);
		shorted = codec_rd(C_IRQ1_RAW_STATUS_12);
		if (shorted & 0x000C) {
			codec_update(C_OUTPUT_ENABLES_1, 0x000C, 0);
		} else {
			codec_wr(C_DAC_DIG_VOL_2L, 0x0200 | HP_DAC_VOL);
			codec_wr(C_DAC_DIG_VOL_2R, 0x0200 | HP_DAC_VOL);
		}
	} else {
		shorted = 0xFFFF;
	}
	snprintf(hp_note, sizeof(hp_note), "the last start: %s (RDMA0 %u then %u, UAIF0 STATUS %#x, OUT_EN1 %#x, clamp %#x, short %#x)",
	    shorted == 0xFFFF ? (before == after ? "NO CLOCK FROM THE CODEC" : "THE OUTPUT CLAMPED") :
	    (shorted & 0x000C) ? "A SHORT CIRCUIT" : "playing", before, after, rd(&abox, ABOX_UAIF0_STATUS),
	    codec_rd(C_OUTPUT_ENABLES_1), clamp, shorted == 0xFFFF ? 0 : shorted);
	say("s10 hp: %s: RDMA0 at %u then %u frames 3 ms later (STATUS %#x), UAIF0 CTRL0 %#x STATUS %#x, ROUTE_CTRL0 %#x; "
	    "OUT2 mix %#x/%#x, OUT_EN1 %#x, DAC %#x/%#x, ramp %#x, clamp %#x, short %#x\n",
	    shorted == 0xFFFF ? (before == after ? "NO CLOCK FROM THE CODEC (RDMA0 still)" : "THE OUTPUT IS CLAMPED") :
	    (shorted & 0x000C) ? "A SHORT CIRCUIT ON THE OUTPUT" : "playing to the headphones", before, after, status,
	    rd(&abox, ABOX_UAIF0_CTRL0), rd(&abox, ABOX_UAIF0_STATUS), rd(&abox, ABOX_ROUTE_CTRL0), codec_rd(C_OUT2LMIX_SRC1),
	    codec_rd(C_OUT2RMIX_SRC1), codec_rd(C_OUTPUT_ENABLES_1), codec_rd(C_DAC_DIG_VOL_2L), codec_rd(C_DAC_DIG_VOL_2R),
	    codec_rd(C_OUTPUT_VOLUME_RAMP), clamp,
	    shorted == 0xFFFF ? 0 : shorted);
	codec_give();
	if (shorted == 0xFFFF || (shorted & 0x000C)) {
		hp_stop();
		return false;
	}
	return true;
}

static void
hp_stop(void)
{
	codec_take();
	codec_wr(C_DAC_DIG_VOL_2L, 0x0200 | 0x0100 | 0x0080);
	codec_wr(C_DAC_DIG_VOL_2R, 0x0200 | 0x0100 | 0x0080);
	codec_update(C_OUTPUT_ENABLES_1, 0x000C, 0);
	delay(2000);
	codec_give();
	wr(&abox, ABOX_UAIF0_CTRL0, rd(&abox, ABOX_UAIF0_CTRL0) & ~ABOX_UAIF0_SPK);
	abox_rdma_stop();                               /* (while the codec still clocks UAIF0) */
	codec_take();
	codec_update(C_OUT2LMIX_SRC1, 0x00FF, 0);
	codec_update(C_OUT2RMIX_SRC1, 0x00FF, 0);
	codec_clk_off(CODEC_HP);
	codec_give();
	wr(&abox, ABOX_ROUTE_CTRL0, hp_route_saved);
}

static int16_t cap_mono[CAP_PERIOD_FRAMES];
static volatile UInt32 drain_lock;
static volatile bool draining_on;               /* the capture runs: mic_drain() may read the ring */
static volatile bool drain_wanted;
static uint32_t drain_rp, drain_peak[2], drain_zeroes, drain_clipped, drain_status;
/*
 * How far behind WDMA1's position we read: its STATUS counts a frame before the frame is in memory (b1v083: 210 samples
 * a second exactly 0 and a crackle, with reads up to the position itself: the ring's old or zeroed frames read as
 * new). exynos-woa copies only periods the WDMA has finished; 256 frames (5 ms) are kept back here.
 */
#define CAP_BEHIND              256u
static uint64_t drain_frames, drain_pulls;
/*
 * b1v183: the user's recording (Voice Memos) had a burst of 10-20 broken samples every 17-19 ms -- about every read of
 * the audio server's -- the crackle ("không sạch"). The guess: 256 frames behind STATUS is not always behind what WDMA1
 * has put in memory, so a read takes some of the ring's old frames. Checked here, not guessed: the last CHECK_FRAMES
 * frames copied are kept and looked at again at the next drain; a frame changed since = one read before WDMA1 wrote it.
 * And the cure exynos-woa has: only whole periods, up to the first frame of the period WDMA1 is in (STATUS [27:12]).
 * s10_mic_mode=0 the old way (256 behind, the default), 1 whole periods; s10_ab=1 the two in turn, a capture each.
 * Measured (b1v183, then s10_mab=1): 0 frames changed after being read of 480000 checked, either way: not the crackle.
 */
#define CHECK_FRAMES            256u
static int32_t check_val[CHECK_FRAMES];
static uint32_t check_at, check_n, drain_mode;
static uint64_t drain_changed, drain_changed_drains, drain_checked, drain_spikes;
static int32_t sp_h[2];

/*
 * What WDMA1 has written since the last look: slot 0 (DMIC1), the top 16 bits, into /dev/hakios-mic's ring. Called by
 * our thread every 5 ms and by every read of the device (hakios_audio_input_set_pull: on the audio server's real-time
 * thread, which is on time where ours is not); whoever comes second while the other copies just returns.
 */
/*
 * b1v163: what iOS gets of the main microphone. The user: a hum ("ù ù") that swelled, and loud speech broken ("vỡ, rè").
 * A first-order high-pass at about 115 Hz (y = x - x1 + a y1, a = 0.985: the hum and the DC out, speech kept), then a
 * soft knee over 24000 instead of the hard clip at 32767.
 */
static int32_t mic_x1, mic_y1;

static int16_t
mic_clean(int32_t x)
{
	int32_t y = x - mic_x1 + (int32_t)(((int64_t)mic_y1 * 32276) >> 15);

	mic_x1 = x;
	mic_y1 = y;
	return soft_knee(y);
}

static void
mic_drain(void)
{
	uint32_t pos;

	if (!draining_on || !OSCompareAndSwap(0, 1, &drain_lock)) {
		return;
	}
	if (draining_on) {
		uint32_t ahead, changed = 0;

		/* what the last drain copied: still the same? */
		for (uint32_t i = 0; i < check_n; i++) {
			const volatile int32_t *f = (const volatile int32_t *)(cap + (vm_offset_t)((check_at + i) % CAP_FRAMES) * HW_FRAME);

			changed += *f != check_val[i];
		}
		drain_checked += check_n;
		drain_changed += changed;
		drain_changed_drains += changed != 0;
		pos = capture_position(&drain_status);
		if (drain_mode == 1) {
			/* whole periods: up to the start of the one being written */
			pos = ((drain_status >> 12) & 0xFFFF) % CAP_FRAMES;
			ahead = (pos + CAP_FRAMES - drain_rp) % CAP_FRAMES;
			pos = ahead >= CAP_FRAMES - CAP_PERIOD_FRAMES ? drain_rp : pos;        /* (behind us: nothing new) */
		} else {
			ahead = (pos + CAP_FRAMES - drain_rp) % CAP_FRAMES;
			pos = ahead > CAP_BEHIND ? (drain_rp + ahead - CAP_BEHIND) % CAP_FRAMES : drain_rp;
		}
		uint32_t total = (pos + CAP_FRAMES - drain_rp) % CAP_FRAMES;

		if (total > 0) {
			uint32_t keep = total < CHECK_FRAMES ? total : CHECK_FRAMES;

			check_at = (pos + CAP_FRAMES - keep) % CAP_FRAMES;
			check_n = keep;
			for (uint32_t i = 0; i < keep; i++) {
				check_val[i] = *(const volatile int32_t *)(cap + (vm_offset_t)((check_at + i) % CAP_FRAMES) * HW_FRAME);
			}
		} else {
			check_n = 0;
		}
		while (drain_rp != pos) {
			uint32_t n = pos > drain_rp ? pos - drain_rp : CAP_FRAMES - drain_rp;
			const volatile int32_t *slots = (const volatile int32_t *)(cap + (vm_offset_t)drain_rp * HW_FRAME);

			n = n > CAP_PERIOD_FRAMES ? CAP_PERIOD_FRAMES : n;
			for (uint32_t i = 0; i < n; i++) {
				int32_t s0 = slots[4 * i], s1 = slots[4 * i + 1];
				uint32_t a0 = (uint32_t)(s0 < 0 ? -(s0 >> 16) : s0 >> 16), a1 = (uint32_t)(s1 < 0 ? -(s1 >> 16) : s1 >> 16);

				cap_mono[i] = mic_clean(s0 >> 16);
				{
					/* b1v186: a single sample off its neighbours (a bit read wrong), by over 1000 */
					int32_t v = s0 >> 16, d1 = sp_h[1] - sp_h[0], d2 = sp_h[1] - v;

					if (((d1 > 1000 && d2 > 1000) || (d1 < -1000 && d2 < -1000)) &&
					    (v - sp_h[0] < 0 ? sp_h[0] - v : v - sp_h[0]) * 2 < (d1 < 0 ? -d1 : d1)) {
						drain_spikes++;
					}
					sp_h[0] = sp_h[1];
					sp_h[1] = v;
				}
				drain_peak[0] = a0 > drain_peak[0] ? a0 : drain_peak[0];
				drain_peak[1] = a1 > drain_peak[1] ? a1 : drain_peak[1];
				drain_zeroes += s0 == 0;
				drain_clipped += a0 >= 32000;
			}
			if (drain_wanted) {
				hakios_audio_input_put(cap_mono, n);
			}
			drain_frames += n;
			drain_rp = (drain_rp + n) % CAP_FRAMES;
		}
	}
	__atomic_store_n(&drain_lock, 0, __ATOMIC_RELEASE);
}

static void
mic_pull(void)
{
	drain_pulls++;
	mic_drain();
}

/*
 * b1v163, one run's A/B: from b1v153 (the jack first watched) the phone sat at -105..-115 dBm on both SIMs and calls
 * no longer fell back to 3G (cause 0x18), where b1v151-152 had -75..-80 dBm. The detection (the clamp in mode 8, JD1/JD2)
 * off from 90 s to 150 s of uptime, as before b1v153, then on again: the modem's dBm lines say if it is the cause.
 * Not while playing on the headphones. b1v191: off unless boot-arg s10_hp_ab=1 -- the headphones plugged in between
 * 90 and 150 s went unseen, and the question it asked was answered long ago (the dBm came back with b1v163's fixes).
 */
static void
jack_ab(uint64_t now)
{
	static uint32_t phase, want = 0;
	static bool args;

	if (!args) {
		args = true;
		PE_parse_boot_argn("s10_hp_ab", &want, sizeof(want));
	}
	if (!want || !jack_ready || codec_broken) {
		return;
	}
	uint64_t up_s = now / 1000000;

	/* (b1v163 paused at 90 s while the headphones played, then never resumed: hp_route kept it out) */
	if (phase == 0 && up_s >= 90 && hp_route) {
		phase = 3;
		say("s10 hp: A/B at %llu s: not run (playing on the headphones)\n", up_s);
	} else if (phase == 0 && up_s >= 90) {
		phase = 1;
		codec_take();
		codec_update(C_JACK_DETECT_ANALOGUE, 0x0003, jack_jd0 & 0x0003);
		codec_update(C_MICD_CLAMP_CONTROL, 0x000F, jack_clamp0 & 0x000F);
		codec_give();
		jack_paused = true;
		say("s10 hp: A/B at %llu s: the jack's detection OFF (MICD_CLAMP %#x, JACK_DETECT %#x, as before b1v153) until 150 s\n",
		    up_s, jack_clamp0, jack_jd0);
	} else if (phase == 1 && up_s >= 150) {
		phase = 2;
		codec_take();
		codec_update(C_MICD_CLAMP_CONTROL, 0x000F, 0x0008);
		codec_update(C_JACK_DETECT_ANALOGUE, 0x0003, 0x0003);
		codec_give();
		jack_paused = false;
		say("s10 hp: A/B at %llu s: the jack's detection ON again\n", up_s);
	}
}

static void
mic_thread(__unused void *arg, __unused wait_result_t result)
{
	uint64_t began = 0, said = 0, closed_at = 0, starts = 0, pulls_at = 0;
	bool running = false;

	if (!codec_init()) {
		thread_terminate(current_thread());
		return;
	}
	codec_take();
	jack_begin();
	codec_give();
	if (!hakios_audio_input_create("the Galaxy S10's main microphone (the CS47L93's DMIC1) through ABOX's UAIF0 and WDMA1")) {
		thread_terminate(current_thread());
		return;
	}
	hakios_audio_input_set_pull(mic_pull);
	say("s10 mic: /dev/hakios-mic is the main microphone; the codec and the capture start when iOS listens, and each of "
	    "iOS's reads takes what WDMA1 has written up to then\n");
	while (!quiesced) {
		bool wanted = hakios_audio_input_wanted();
		uint64_t now = now_us();
		static uint64_t jack_at;

		if (now - jack_at >= 500000) {
			jack_at = now;
			jack_poll();
			jack_ab(now);
		}

		if (!running) {
			if (wanted && !codec_broken) {
				uint32_t status, p0, p1;

				{
					static uint32_t ab = 2;

					if (ab == 2) {
						uint32_t b = 1;

						ab = 0;
						PE_parse_boot_argn("s10_mic_mode", &drain_mode, sizeof(drain_mode));
						PE_parse_boot_argn("s10_ab", &ab, sizeof(ab));
						{
							char t[16];

							/* (the self test's runs, s10_vt=: the A/B too -- no room left for another boot-arg) */
							if (PE_parse_boot_arg_str("s10_vt", t, sizeof(t))) {
								ab = 1;
							}
						}
						if (PE_parse_boot_argn("s10_bclk", &b, sizeof(b))) {
							bclk_nb = b != 0;
						}
					}
					if (ab == 1) {
						bclk_nb = (starts & 1) != 0;    /* (the first capture, starts 0, the old way: inverted) */
					}
				}
				if (!codec_mic_on()) {
					say("s10 mic: the codec's clocks or the SPI failed: no microphone for the run\n");
					codec_mic_off();
					codec_broken = true;
					continue;
				}
				/* (the link's bit clock as chosen, whether the codec's clocks were on already or not) */
				codec_take();
				codec_update(C_AIF1_BCLK_CTRL, 0x0080, bclk_nb ? 0 : 0x0080);
				uint16_t bclk_reg = codec_rd(C_AIF1_BCLK_CTRL);
				codec_give();
				wr(&abox, ABOX_UAIF0_CTRL1, (rd(&abox, ABOX_UAIF0_CTRL1) & ~(1u << 23)) | (bclk_nb ? 1u << 23 : 0));
				capture_start();
				p0 = capture_position(&status);
				delay(20000);
				p1 = capture_position(&status);
				say("s10 mic: listening (%llu): WDMA1 at %u then %u frames 20 ms later (STATUS %#x, CTRL %#x), UAIF0 CTRL0 %#x "
				    "CTRL1 %#x STATUS %#x, ROUTE_CTRL1 %#x, SPUM_CTRL0 %#x; the bit clock %s (codec AIF1_BCLK_CTRL %#x)\n", ++starts,
				    p0, p1, status, rd(&abox, ABOX_WDMA1 + WDMA_CTRL), rd(&abox, ABOX_UAIF0_CTRL0), rd(&abox, ABOX_UAIF0_CTRL1),
				    rd(&abox, ABOX_UAIF0_STATUS), rd(&abox, ABOX_ROUTE_CTRL1), rd(&abox, ABOX_SPUM_CTRL0),
				    bclk_nb ? "plain (NB, as Samsung's)" : "inverted (IB, as exynos-woa's)", bclk_reg);
				check_n = 0;
				drain_changed = drain_checked = drain_changed_drains = 0;
				hakios_audio_input_begin();
				drain_rp = p1;
				drain_frames = 0;
				drain_peak[0] = drain_peak[1] = drain_zeroes = drain_clipped = 0;
				pulls_at = drain_pulls;
				drain_wanted = true;
				draining_on = true;
				began = said = now_us();
				closed_at = 0;
				running = true;
				continue;
			}
			delay_for_interval(50, NSEC_PER_MSEC);
			continue;
		}
		drain_wanted = wanted;
		if (!wanted) {
			closed_at = closed_at == 0 ? now : closed_at;
		} else {
			closed_at = 0;
		}
		mic_drain();
		if (now - said >= (drain_frames < 48000 * 20 ? 1000000ull : 10000000ull)) {
			uint64_t skipped = 0, dry = 0;

			hakios_audio_input_counts(&skipped, &dry);
			say("s10 mic: %llu frames in %llu ms (WDMA1 STATUS %#x); peaks DMIC1 %u, DMIC2 %u (of 32768); %u samples exactly 0, "
			    "%u clipped; %llu skipped, %llu reads short; %llu reads pulled; read before written: %llu of %llu frames "
			    "checked, in %llu drains (%s); %llu single-sample spikes (the bit clock %s)\n", drain_frames, (now - began) / 1000,
			    drain_status, drain_peak[0], drain_peak[1], drain_zeroes, drain_clipped, skipped, dry, drain_pulls - pulls_at,
			    drain_changed, drain_checked, drain_changed_drains, drain_mode ? "whole periods" : "256 behind", drain_spikes,
			    bclk_nb ? "NB" : "IB");
			drain_spikes = 0;
			drain_peak[0] = drain_peak[1] = drain_zeroes = drain_clipped = 0;
			said = now;
		}
		if (closed_at != 0 && now - closed_at >= CAP_IDLE_STOP_US) {
			uint64_t skipped = 0, dry = 0;

			draining_on = false;
			while (drain_lock != 0) {
				spin_us(10);
			}
			hakios_audio_input_counts(&skipped, &dry);
			capture_stop();
			codec_mic_off();
			running = false;
			say("s10 mic: iOS stopped listening: the capture and the microphones off (%llu frames; %llu skipped, %llu reads "
			    "short, %llu reads pulled)\n", drain_frames, skipped, dry, drain_pulls - pulls_at);
			continue;
		}
		delay_for_interval(5, NSEC_PER_MSEC);
	}
	thread_terminate(current_thread());
}

/* the capture's part of the loader's memory, its blocks; the thread that serves /dev/hakios-mic */
static void
mic_begin(uint64_t dma_bytes)
{
	struct block *all[] = { &spi2, &usi_peric0, &gpio_peric0 };
	thread_t thread;

	if (dma_bytes < RING_BYTES + CAP_BYTES) {
		say("s10 mic: the loader's memory is %#llx bytes, too small for the capture's ring too: no microphone\n", dma_bytes);
		return;
	}
	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		all[i]->va = ml_io_map(all[i]->pa, all[i]->size);
		if (all[i]->va == 0) {
			say("s10 mic: %s at %#x could not be mapped\n", all[i]->name, all[i]->pa);
			return;
		}
	}
	cap_pa = ring_pa + RING_BYTES;
	cap = ml_io_map_unmappable((vm_offset_t)cap_pa, CAP_BYTES, VM_WIMG_WCOMB);
	if (cap == 0) {
		return;
	}
	if (kernel_thread_start_priority(mic_thread, NULL, 90, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}


/*
 * Calliope, ABOX's DSP (b1v148): the call's voice runs on it, between the modem (VSS, over shared memory) and the codec;
 * abox_vss_notify_call is nothing on the 9820, so all the AP does is boot it (Samsung's abox.c abox_enable(), from the
 * 9820 kernel). The loader read its firmware from the ESP (install-twrp.sh copies it there from Android's vendor
 * partition) into memory below 4 GB: /chosen hakios-calliope = { DRAM (28 MB), its bytes, the SRAM image, its bytes,
 * private (8 MB), its bytes, the SysMMU table (16 KB), the DRAM firmware's bytes }. Its addresses are IOVAs through
 * ABOX's SysMMU (0x18E00000), which the boot leaves passing addresses through: the table maps them in 1 MB sections
 * ((pa >> 4) | 2, exynos-iommu.h) -- DRAM 0x80000000, VSS 0xA0000000 (the CP's 0xF7800000), its parameters
 * 0xA1000000 (0xFB700000), private 0xE0000000, 0x10000000 to itself -- and, to themselves, the speakers' and the
 * microphones' rings, which RDMA0 and WDMA1 go on reading. Then the SRAM image to 0x18D00000, the GIC (secure: its
 * distributor through the monitor, SMC_CMD_REG), SYSPOWER on, core 0's power (PMU 0x15862d80). It says it is up by
 * a system message in its IPC queue (DRAM +0x854000) and the handshake (SRAM +0x2f2e0): both watched for 3 s.
 */
#define CAL_SRAM_PA             0x18D00000u
#define CAL_SRAM_BYTES          0x59000u
#define CAL_GICD_PA             0x18CF1000u
#define CAL_GICC_PA             0x18CF2000u
#define CAL_PMU_PA              0x15862000u     /* 0x2d80 core 0's power, 0x2da4 its standby */
#define CAL_VSS_PA              0xF7800000ull   /* the CP's VSS (radio's VSS part, CP +0x7800000), 6 MB */
#define CAL_VPARAM_PA           0xFB700000ull
#define MMU_CTRL                0x000
#define MMU_CFG                 0x004
#define MMU_PT_BASE_PPN         0x00C
#define MMU_FLUSH               0x010
#define MMU_VERSION             0x034

static bool cal_on;
static vm_offset_t cal_pmu, cal_sram, cal_dram;
static char cal_note[400];      /* what the boot came to: said again with each report (the klog ring keeps 2 minutes) */

static void
cal_report(void)
{
	if (cal_note[0] == 0) {
		return;
	}
	if (cal_on && cal_pmu != 0 && cal_sram != 0 && cal_dram != 0) {
		volatile uint32_t *h = (volatile uint32_t *)(cal_sram + 0x2f2e0), *r = (volatile uint32_t *)(cal_dram + 0x854000);

		say("s10 calliope: %s; now: handshake %08x %08x %08x %08x, IPC rx %08x %08x, standby %#x, SysMMU CTRL %#x STATUS %#x "
		    "INT_STATUS %#x (fault at %#x, %#x), RDMA0 STATUS %#x\n", cal_note, h[0], h[1], h[2], h[3], r[0], r[1],
		    *(volatile uint32_t *)(cal_pmu + 0xda4), rd(&mmu, MMU_CTRL), rd(&mmu, 0x008), rd(&mmu, 0x060), rd(&mmu, 0x070),
		    rd(&mmu, 0x078), rd(&abox, ABOX_RDMA0_STATUS));
	} else {
		say("s10 calliope: %s\n", cal_note);
	}
}

static uint64_t
cal_smc(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = a0, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2, x3 __asm__("x3") = a3;

	__asm__ volatile ("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
	    "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

/* a secure register written by the monitor (Samsung's exynos_smc(SMC_CMD_REG, SMC_REG_ID_SFR_W(pa), value, 0)) */
static uint64_t
cal_secure_write(uint32_t pa, uint32_t value)
{
	return cal_smc((uint64_t)(int64_t)-101, (1u << 30) | (pa >> 2), value, 0);
}

static void
cal_map(volatile uint32_t *table, uint32_t iova, uint64_t pa, uint32_t mb)
{
	for (uint32_t k = 0; k < mb; k++) {
		table[(iova >> 20) + k] = (uint32_t)(((pa + ((uint64_t)k << 20)) >> 4) | 2);
	}
}

static void
cal_reporter(__unused void *arg, __unused wait_result_t result)
{
	for (;;) {
		delay_for_interval(30, NSEC_PER_SEC);
		cal_report();
		/* the jack (b1v153: b1v152's plug went unseen, its bring-up lost from the klog ring) */
		say("s10 hp: now: %s; %s; %u reads, RAW_7 %#x (%s), %u changes; the codec %s; on the %s%s; %s\n",
		    hp_allowed ? "watched" : "s10_hp=0", jack_note, jack_reads, jack_raw, (jack_raw & 0x0010) ? "empty" : "plugged",
		    jack_changes, codec_broken ? "BROKEN" : codec_up ? "up" : "not up", hp_route ? "headphones" : "speakers",
		    hp_broken ? " (THE HEADPHONES FAILED)" : "", hp_note);
	}
}

static void
calliope_boot(void)
{
	thread_t reporter;

	if (kernel_thread_start_priority(cal_reporter, NULL, 80, &reporter) == KERN_SUCCESS) {
		thread_deallocate(reporter);
	}
	DTEntry chosen;
	void const *prop;
	unsigned int size;
	uint64_t c[8];
	uint32_t want = 0;
	vm_offset_t table, sram, image, dram, gicd, gicc;

	/*
	 * Off unless s10_calliope=1 (b1v151): b1v150's boot left the DSP silent (the monitor refused the GIC's writes,
	 * 0xffffffffffffffff) and the SysMMU faulting (INT_STATUS 0x2) with RDMA0 stuck: no sound at all, calls worse.
	 */
	if (!PE_parse_boot_argn("s10_calliope", &want, sizeof(want)) || want == 0) {
		return;
	}
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "hakios-calliope", &prop, &size) != kSuccess || size < sizeof(c)) {
		snprintf(cal_note, sizeof(cal_note), "no /chosen hakios-calliope (no firmware beside the loader): the DSP stays off");
		say("s10 calliope: %s\n", cal_note);
		return;
	}
	memcpy(c, prop, sizeof(c));
	say("s10 calliope: DRAM %#llx (%llu MB, firmware %#llx bytes), SRAM image %#llx, private %#llx, table %#llx\n", c[0],
	    c[1] >> 20, c[7], c[2], c[4], c[6]);
	say("s10 calliope: SysMMU before: CTRL %#x CFG %#x PT_BASE %#x VERSION %#x\n", rd(&mmu, MMU_CTRL), rd(&mmu, MMU_CFG),
	    rd(&mmu, MMU_PT_BASE_PPN), rd(&mmu, MMU_VERSION));
	table = ml_io_map_unmappable((vm_offset_t)c[6], 0x4000, VM_WIMG_WCOMB);
	image = ml_io_map_unmappable((vm_offset_t)c[2], round_page(CAL_SRAM_BYTES), VM_WIMG_WCOMB);
	dram = ml_io_map_unmappable((vm_offset_t)c[0], 0x900000, VM_WIMG_WCOMB);     /* through the IPC queues */
	sram = ml_io_map(CAL_SRAM_PA, CAL_SRAM_BYTES);
	gicd = ml_io_map(CAL_GICD_PA, 0x1000);
	gicc = ml_io_map(CAL_GICC_PA, 0x1000);
	cal_pmu = ml_io_map(CAL_PMU_PA, 0x1000);
	if (table == 0 || image == 0 || dram == 0 || sram == 0 || gicd == 0 || gicc == 0 || cal_pmu == 0) {
		snprintf(cal_note, sizeof(cal_note), "its memory could not be mapped: left off");
		say("s10 calliope: %s\n", cal_note);
		return;
	}
	volatile uint32_t *t = (volatile uint32_t *)table;

	for (uint32_t k = 0; k < 4096; k++) {
		t[k] = 0;
	}
	cal_map(t, 0x80000000u, c[0], (uint32_t)(c[1] >> 20));
	cal_map(t, 0xE0000000u, c[4], (uint32_t)(c[5] >> 20));
	cal_map(t, 0xA0000000u, CAL_VSS_PA, 6);
	cal_map(t, 0xA1000000u, CAL_VPARAM_PA, 1);
	cal_map(t, 0x10000000u, 0x10000000ull, 1);
	for (uint64_t a = ring_pa & ~0xFFFFFull; a < ring_pa + dma_bytes; a += 1ull << 20) {
		cal_map(t, (uint32_t)a, a, 1);          /* the rings, to themselves: RDMA0 and WDMA1 keep their addresses */
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	wr(&mmu, MMU_PT_BASE_PPN, (uint32_t)(c[6] >> 12));
	wr(&mmu, MMU_FLUSH, 1);
	wr(&mmu, MMU_CTRL, 5);
	__asm__ volatile ("dsb sy" ::: "memory");
	if ((rd(&mmu, MMU_CTRL) & 1) == 0 || rd(&mmu, MMU_PT_BASE_PPN) != (uint32_t)(c[6] >> 12)) {
		/* not ours to set (the secure world's): without it the DSP's 0x80000000 is the kernel's own memory */
		snprintf(cal_note, sizeof(cal_note), "the SysMMU did not take the table (CTRL %#x PT_BASE %#x): the DSP left off",
		    rd(&mmu, MMU_CTRL), rd(&mmu, MMU_PT_BASE_PPN));
		say("s10 calliope: %s\n", cal_note);
		wr(&mmu, MMU_CTRL, 0);
		return;
	}
	say("s10 calliope: SysMMU on: CTRL %#x PT_BASE %#x\n", rd(&mmu, MMU_CTRL), rd(&mmu, MMU_PT_BASE_PPN));
	/* the SRAM: its image, the rest zero */
	for (uint32_t off = 0; off < CAL_SRAM_BYTES; off += 4) {
		*(volatile uint32_t *)(sram + off) = *(volatile uint32_t *)(image + off);
	}
	wr(&sysreg, 0x0504, 1);                         /* ABOX_SYSREG_MISC_CON */
	/* the GIC: abox_gic_init_gic() */
	uint64_t r0 = cal_secure_write(CAL_GICC_PA + 0x004, 0xFF), r1 = cal_secure_write(CAL_GICD_PA + 0x000, 3);

	for (uint32_t i = 0; i < 40; i++) {
		(void)cal_secure_write(CAL_GICD_PA + 0x400 + i * 4, 0x10101010);
	}
	*(volatile uint32_t *)(gicc + 0x000) = 3;
	say("s10 calliope: GIC: the monitor said %#llx %#llx; GICD_CTLR %#x, GICC_PMR %#x\n", r0, r1,
	    *(volatile uint32_t *)(gicd + 0), *(volatile uint32_t *)(gicc + 4));
	wr(&abox, 0x0010, 1);                           /* ABOX_SYSPOWER_CTRL: the DRAM on */
	uint32_t hs[8], q[4];

	for (int k = 0; k < 8; k++) {
		hs[k] = *(volatile uint32_t *)(sram + 0x2f2e0 + 4 * k);
	}
	for (int k = 0; k < 4; k++) {
		q[k] = *(volatile uint32_t *)(dram + 0x854000 + 4 * k);
	}
	*(volatile uint32_t *)(cal_pmu + 0xd80) |= 1;   /* core 0's power */
	cal_on = true;
	cal_sram = sram;
	cal_dram = dram;
	say("s10 calliope: core 0 powered (PMU %#x, standby %#x)\n", *(volatile uint32_t *)(cal_pmu + 0xd80),
	    *(volatile uint32_t *)(cal_pmu + 0xda4));
	for (uint32_t ms = 0; ms <= 3000; ms += 10) {
		bool moved = false;

		for (int k = 0; k < 8 && !moved; k++) {
			moved = hs[k] != *(volatile uint32_t *)(sram + 0x2f2e0 + 4 * k);
		}
		for (int k = 0; k < 4 && !moved; k++) {
			moved = q[k] != *(volatile uint32_t *)(dram + 0x854000 + 4 * k);
		}
		if (moved || ms == 3000) {
			volatile uint32_t *h = (volatile uint32_t *)(sram + 0x2f2e0), *r = (volatile uint32_t *)(dram + 0x854000);

			snprintf(cal_note, sizeof(cal_note), "booted %s (%s at %u ms; SysMMU on with PT %#llx; GIC monitor %#llx %#llx)",
			    moved ? "and it moved" : "but silent", moved ? "first change" : "nothing", ms, c[6], r0, r1);
			say("s10 calliope: %s at %u ms: handshake %08x %08x %08x %08x %08x %08x %08x %08x; IPC rx %08x %08x %08x %08x; "
			    "standby %#x; SysMMU CTRL %#x\n", moved ? "it moved" : "nothing yet", ms, h[0], h[1], h[2], h[3], h[4], h[5], h[6],
			    h[7], r[0], r[1], r[2], r[3], *(volatile uint32_t *)(cal_pmu + 0xda4), rd(&mmu, MMU_CTRL));
			break;
		}
		delay_for_interval(10, NSEC_PER_MSEC);
	}
}

static void
s10_audio_thread(__unused void *arg, __unused wait_result_t result)
{
	struct block *all[] = { &pmu, &cmu, &sysreg, &abox, &gpio_aud, &mmu, &i2c, &peric1 };

	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		all[i]->va = ml_io_map(all[i]->pa, all[i]->size);
		if (all[i]->va == 0) {
			say("s10 audio: %s at %#x could not be mapped\n", all[i]->name, all[i]->pa);
			thread_terminate(current_thread());
			return;
		}
	}
	if (abox_look() && ring_find()) {
		say("s10 audio: the ring: %u bytes at %#llx (8 periods of %u frames, 4 x 32 bits)\n", RING_BYTES, ring_pa, PERIOD_FRAMES);
		if (!amps_init()) {
			say("s10 audio: no amplifier answers on hsi2c_38: the speakers stay silent\n");
		} else if (abox_stage1()) {
			calliope_boot();
			mic_begin(dma_bytes);
			feeder();
		}
	}
	thread_terminate(current_thread());
}

/*
 * On the way back to the loader (loader_return(), a panic's way out too: one processor left, no lock): the amplifiers
 * muted and off (GLOBAL_EN 0, without waiting for PDN_DONE), then UAIF1 and RDMA0 off, so that nothing reads the ring
 * (the loader's memory) or drives the speakers past the guard.
 */
void
hakios_exynos_abox_quiesce(void)
{
	quiesced = true;
	if (cal_on && cal_pmu != 0) {
		*(volatile uint32_t *)(cal_pmu + 0xd80) &= ~1u;        /* the DSP off: its memory is the loader's */
		cal_on = false;
	}
	direct = false;
	if (bus_ready && (amps[0].powered || amps[1].powered)) {
		i2c_reset();
		for (unsigned i = 0; i < 2; i++) {
			if (amps[i].powered) {
				(void)amp_write(amps[i].addr, CS_AMP_OUT_MUTE, 0x10);
				(void)amp_write(amps[i].addr, CS_PWR_CTRL1, 0);
				amps[i].powered = false;
			}
		}
	}
	if (abox.va != 0 && (rdma_on || uaif_on)) {
		wr(&abox, ABOX_UAIF1_CTRL0, rd(&abox, ABOX_UAIF1_CTRL0) & ~UAIF_SPK_ENABLE);
		if (hp_route) {
			wr(&abox, ABOX_UAIF0_CTRL0, rd(&abox, ABOX_UAIF0_CTRL0) & ~ABOX_UAIF0_SPK);  /* (the codec's reset below) */
			/*
			 * b1v164: and ABOX's route as the loader left it (b1v163 hung returning while the headphones played:
			 * RDMA0 then ran on the codec's BCLK, which the codec's reset below takes away)
			 */
			wr(&abox, ABOX_ROUTE_CTRL0, hp_route_saved);
		}
		wr(&abox, ABOX_RDMA0_CTRL0, RDMA_CTRL0_RESET);
		for (uint32_t ms = 0; ms < 40 && (rd(&abox, ABOX_RDMA0_STATUS) & RDMA_PROGRESS); ms++) {
			spin_us(1000);
		}
		say("s10 audio: at the run's end: the amplifiers off, UAIF1 and RDMA0 off (STATUS %#x)\n", rd(&abox, ABOX_RDMA0_STATUS));
		rdma_on = uaif_on = false;
	}
	draining_on = false;
	if (abox.va != 0 && cap_on) {
		wr(&abox, ABOX_UAIF0_CTRL0, rd(&abox, ABOX_UAIF0_CTRL0) & ~UAIF_MIC_ENABLE);
		wr(&abox, ABOX_WDMA1 + WDMA_CTRL, RDMA_CTRL0_RESET);
		for (uint32_t ms = 0; ms < 40 && (rd(&abox, ABOX_WDMA1 + WDMA_STATUS) & RDMA_PROGRESS); ms++) {
			spin_us(1000);
		}
		say("s10 mic: at the run's end: UAIF0's microphone side and WDMA1 off (STATUS %#x)\n", rd(&abox, ABOX_WDMA1 + WDMA_STATUS));
		cap_on = false;
	}
	if (gpio_peric0.va != 0 && codec_up) {
		wr(&gpio_peric0, GPG1 + 4, rd(&gpio_peric0, GPG1 + 4) & ~1u);    /* the codec back in reset */
	}
}

void
hakios_exynos_abox_init(void)
{
	char platform[32] = "";
	uint32_t enabled = 1;
	thread_t thread;

	if (!PE_parse_boot_argn("loader_platform", platform, sizeof(platform)) || strcmp(platform, "beyond1lte") != 0) {
		return;
	}
	if (PE_parse_boot_argn("s10_audio", &enabled, sizeof(enabled)) && enabled == 0) {
		say("s10 audio: s10_audio=0: the speakers left alone\n");
		return;
	}
	/* (above the kernel's ordinary threads: under load a late feeder is heard) */
	if (kernel_thread_start_priority(s10_audio_thread, NULL, 93, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
