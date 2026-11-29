/*
 * The Galaxy S10's modem (beyond1lte, Exynos 9820): Samsung's Shannon CP ("S5000AP" to Samsung's kernel), started as
 * Android's cbd starts it, through the kernel's own pieces. Step 1 of the SIM: the CP runs its firmware and says so.
 *
 * Samsung's GPL kernel for this phone (drivers/misc/modem_v1: modem_ctrl_s5000ap.c, link_device_shmem.c;
 * drivers/misc/mcu_ipc: mcu_ipc.c, shm_ipc.c; drivers/soc/samsung/cal-if/exynos9820/pmucal_cp_exynos9820.h) and the
 * phone's own device tree (mif_pdata, mailbox_cp, shmem, reserved-memory modem_if) are where every number comes from:
 *   - the CP's memory: modem_if, 0xF0000000 + 0xB900000; the CP sees it at 0x40000000. The firmware's table of
 *     contents (the partition "radio", read only: TOC, BOOT, MAIN, VSS, NV, OFFSET) says where each part goes
 *     (its m_offset, a CP address): TOC +0x8000, BOOT +0, MAIN +0x10000, NV +0x5600000, VSS +0x7800000. The NV is
 *     the phone's own, /nv_data.bin of the partition "efs" (ext4, read only), as cbd takes it;
 *   - the mailbox to the CP ("mcu_ipc_cp"), 0x15920000: ISSR0.. are 64 words both sides read, INTGR1 rings the CP,
 *     INTSR0's upper half is the CP ringing us. Word 0 is our message to it, 1 its to us, 2 our status (united
 *     status: PDA active, the board's revision, single SIM), 3 its status;
 *   - the PMU (0x15860000): CP_CONFIGURATION (+0x3000) bit 0 the CP's reset, CP_STATUS (+0x3004), CP_OUT (+0x3020),
 *     CP_IN (+0x3024); CP_CTRL_S (+0x3014) only through EL3 (SMC 0x82000700, READ_CTRL 3 / WRITE_CTRL 4);
 *   - AP2CP_CFG (0x15020000): written 1 once the CP is let go (s5000ap_on); it is in the CP's domain: any access before
 *     the CP's init is an external abort (b1v090 read it in step 1 and panicked), so it is touched only in step 4;
 *   - the firmware's signature is EL3's to check (CP secure boot: SMC 0x82000700, mode 0 | the memory's base, BOOT's
 *     size, MAIN's size; 0x100 = "not finished", asked again with mode 8), the security block's clock on around it
 *     (SMC 0x82001011).
 * Nothing is written to any partition. The SIM, calls and data are for the steps after this one: the CP's first
 * words (INIT_START) are answered by setting up the shared buffers (SBD) in its IPC region, the next build's.
 *
 * The CP's memory must be no one else's: the loader moves its payload and its panic log out of it on this phone
 * (platform_beyond1lte's payload_home), and this driver does nothing while the device tree's /pram is in it.
 *
 * On by itself on beyond1lte (the boot-args have no room), s10_cp=0 off, s10_cp=N steps 1 to N:
 *   1  reads   the PMU's and the mailbox's state, the board's revision (its eight pins), where /pram is
 *   2  reads   the TOC from "radio", and the NV from "efs"
 *   3  writes  the firmware into the CP's memory, and reads it back
 *   4  starts  the CP: the mailbox's words, the PMU's CP init, EL3's signature check, AP2CP_CFG, then DL_START
 *              (the IPC region's magic "BOOT", ap_status 1)
 *   5  waits   for the CP: its status word, then its messages (INIT_START) for s10_cp_wait seconds (15)
 * After step 5 the CP is put back into reset, unless s10_cp_keep=1 (then at the run's end).
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/hakios.input.h>
#include <sys/hakios.physmap.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void delay(int usec);
extern kern_return_t thread_terminate(thread_t thread);

void hakios_shannon_init(void);
void hakios_shannon_stop(void);
void hakios_shannon_quiesce(void);

#define CP_MEM_PA               0xF0000000ULL
#define CP_MEM_BYTES            0x0B900000ULL   /* modem_if */
#define CP_MAP_BYTES            0x08000000ULL   /* what the firmware is written into: up to VSS's end */
#define CP_ADDR_BASE            0x40000000U     /* the CP's own address of CP_MEM_PA */
#define CP_IPC_OFF              0x0B200000ULL   /* shmem,ipc_offset (and the firmware's own memory map, "IPC") */
#define CP_IPC_BYTES            0x00500000ULL
#define MEM_BOOT_MAGIC          0x424F4F54U     /* "BOOT": the legacy map's magic while the CP boots (shmem_start_download) */

#define PMU_PA                  0x15860000UL
#define PMU_CP_CONFIGURATION    0x3000
#define PMU_CP_STATUS           0x3004
#define PMU_CP_OUT              0x3020
#define PMU_CP_IN               0x3024

#define MBOX_PA                 0x15920000UL
#define MBOX_INTGR1             0x1c
#define MBOX_INTCR0             0x0c
#define MBOX_INTSR0             0x14
#define MBOX_ISSR(n)            (0x80 + 4 * (n))
#define MBOX_WORDS              64

#define AP2CP_CFG_PA            0x15020000UL

#define GPIO_PERIC0_PA          0x10430000UL    /* gpg1 at +0xA0 */
#define GPIO_PERIC1_PA          0x10830000UL    /* gpg3 at +0xC0 */

/* the device tree's mif_pdata */
#define MBX_AP2CP_MSG           0
#define MBX_CP2AP_MSG           1
#define MBX_AP_STATUS           2
#define MBX_CP_STATUS           3
#define INT_AP2CP_WAKEUP        1
#define SBI_EXT_BACKTRACE_POS   17              /* mask 1: the CP's RAM log on (shm_get_cplog_flag) */
#define CP_LOG_OFF              0x0B900000ULL   /* the firmware's memory map, "LOG" (cp_ram_logging) */
#define CP_LOG_BYTES            0x02000000ULL
#define CP_BOOT_REQ_CP_RAM_LOGGING 5
#define CP_BOOT_RE_INIT         2               /* cbd's "Request Security : non-secure mode", before the binaries */

/*
 * The legacy map at the IPC region's start (shmem_4mb_phys_map, no LEGACY_QOS): while the CP boots, cbd's UDL
 * commands go through its RAW queues as SIPC5 frames on channel 0xd7 (umts_boot0): header {config, channel, length},
 * then a 32-bit request; the CP's boot answers in the RAW RX queue the same way (std_udl_req_resp).
 */
#define IPC_RAW_TX_HEAD         0x18
#define IPC_RAW_TX_TAIL         0x1c
#define IPC_RAW_RX_HEAD         0x20
#define IPC_RAW_RX_TAIL         0x24
#define IPC_RAW_TX_BUFF         0x3000
#define IPC_RAW_TX_SIZE         2084864u
#define IPC_RAW_RX_BUFF         0x200000
#define IPC_RAW_RX_SIZE         0x200000u
#define UDL_CH_BOOT             0xd7
#define SIPC5_START             0xF8
#define SIPC5_PADDING           0x04            /* BOOT_ALIGNED: frames padded to 4 */
#define SIPC5_EXT               0x02
#define SIPC5_CTL               0x01
#define MASK_INT_VALID          0x0080
#define MASK_SEND_RAW           0x0001
#define INT_AP2CP_MSG           0
#define IRQ_CP2AP_MSG           0
#define SBI_DS_DET_POS          14              /* mask 3 */
#define SBI_SYS_REV_POS         6               /* mask 0xff */
#define SBI_PDA_ACTIVE_POS      5               /* mask 1 */
#define SBI_AP_STATUS_POS       1               /* mask 0xf: 1 once the AP has "downloaded" (s5000ap_modem_boot_confirm) */
#define SBI_CP_STATUS_POS       1               /* mask 0xf, in the CP's word */

#define SMC_ID                  0x82000700ULL
#define SMC_ID_CLK              0x82001011ULL
#define SMC_READ_CTRL           3
#define SMC_WRITE_CTRL          4
#define CP_CTRL_S               0
#define CP_START                (1u << 3)
#define MODE_CP_CHECK_CONTINUE  8
#define CP_CHECK_SIGN_NOT_FINISH 0x100

/* link_device_memory.h: a message is 0x80 | 0x40 | command */
#define MSG_VALID               0x0080
#define MSG_CMD                 0x0040
#define CMD_INIT_START          0x01
#define CMD_INIT_END            0x02
#define CMD_PHONE_START         0x08
#define CMD_PIF_INIT_DONE       0x0D
#define MASK_SEND_DATA          0x0001
#define MEM_IPC_MAGIC           0xAA

/*
 * SBD (shared buffer descriptors, link_device_memory_sbd.c) over the whole IPC region, as init_sbd_link lays it out:
 * the legacy map's head at 0 (magic, access, the clock table at +0x28), the ETDAC word at 0x7F8, the descriptors from
 * 0x800 (DESC_RGN_OFFSET), the data buffers from 0x10000. The channels are the DT's io devices in their order, the
 * SIPC5 ones that are not PS (init_ctrl_tables), then the two multipdp ones on QoS channels 10 and 11.
 */
#define SBD_DESC_OFF            0x800
#define SBD_BUFF_OFF            0x10000
#define SBD_MAX_CH              32
#define SBD_GDESC_BYTES         (12 + SBD_MAX_CH * 16 + SBD_MAX_CH * 2 * 20)

struct sbd_chan {
	const char *name;
	uint16_t ch, len[2], size[2];
};

static const struct sbd_chan sbd_chans[] = {
	{ "umts_cass",       0x23, { 16, 16 },    { 0x800, 0x800 } },
	{ "umts_ipc0",       0xeb, { 16, 32 },    { 0x1000, 0x1000 } },
	{ "umts_ipc1",       0xec, { 16, 32 },    { 0x1000, 0x1000 } },
	{ "umts_rfs0",       0xf5, { 16, 512 },   { 0x800, 0x800 } },
	{ "umts_csd",        0x01, { 32, 64 },    { 0x800, 0x800 } },
	{ "umts_router",     0x19, { 16, 16 },    { 0x800, 0x800 } },
	{ "umts_dm0",        0x1c, { 16, 128 },   { 0x800, 0x800 } },
	{ "ipc_loopback0",   0xf4, { 16, 32 },    { 0x800, 0x800 } },
	{ "multipdp_hiprio", 10,   { 256, 256 },  { 0x800, 0x800 } },
	{ "multipdp",        11,   { 512, 1024 }, { 0x800, 8 } },
};
#define SBD_CHANNELS            (sizeof(sbd_chans) / sizeof(sbd_chans[0]))

struct sbd_rb {
	uint32_t addr_v, size_v;        /* offsets of the vectors in the IPC region */
};
static struct sbd_rb sbd_rbs[SBD_CHANNELS][2];
static uint32_t sbd_rbps;                /* offset of the u16 pointer set: rp[UL], wp[UL], rp[DL], wp[DL] */
static uint32_t link_s = 0;            /* 0: the link served until the run's end */

struct toc_entry {
	char     name[12];
	uint32_t b_offset;      /* in the partition */
	uint32_t m_offset;      /* the CP's address */
	uint32_t size;
	uint32_t crc;
	uint32_t count;
};

enum { PART_TOC, PART_BOOT, PART_MAIN, PART_VSS, PART_NV, PARTS };
static const char *const part_names[PARTS] = { "TOC", "BOOT", "MAIN", "VSS", "NV" };

static struct toc_entry parts[PARTS];
static const uint8_t *nv_data;
static int sim_count = 1;               /* SIM slots: efs /factory.prop (step 2) */
static uint64_t nv_size;
static volatile uint8_t *pmu, *mbox, *ap2cp_cfg;
static volatile uint8_t *cp_mem, *cp_ipc;
static uint32_t steps, wait_s = 15, keep;
static bool started, stopped, cplog;

static const char *const smc_errors[] = {
	"CP_NO_ERROR", "CP_NOT_ALIGN_64KB", "CP_MEM_TOO_BIG", "CP_FLAG_OUT_RANGE", "CP_WRONG_TZASC_REGION_NUM",
	"CP_WRONG_BL_SIZE", "CP_MEM_OUT_OF_RANGE", "CP_NOT_ALIGN_16B", "CP_MEM_IN_SECURE_DRAM", "CP_ASP_ENABLE_FAIL",
	"CP_ASP_DISABLE_FAIL", "CP_NOT_WORKING", "CP_ALREADY_WORKING", "CP_ALREADY_DUMP_MODE", "CP_NOT_VALID_MAGIC",
	"CP_SHOULD_BE_DISABLE", "CP_ALREADY_ENABLE_CPMEM_ON", "CP_ALREADY_SET_WND", "CP_FAIL_TO_SET_WND",
	"CP_INVALID_CP_BASE", "CP_CORRUPTED_CP_MEM_INFO", "CP_WHILE_CHECKING_SIGN", "CP_NOT_WHILE_CHECKING_SIGN",
	"CP_IS_IN_INVALID_STATE", "CP_IS_IN_INVALID_STATE2", "CP_ERR_WHILE_CP_SIGN_CHECK",
};

static inline uint32_t
rd(volatile uint8_t *base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
wr(volatile uint8_t *base, uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* one SMC to EL3: x0 back */
static uint64_t
smc(uint64_t function, uint64_t first, uint64_t second, uint64_t third)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = first;
	register uint64_t x2 __asm__("x2") = second;
	register uint64_t x3 __asm__("x3") = third;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
            "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static uint32_t
mbox_get(uint32_t n)
{
	return rd(mbox, MBOX_ISSR(n));
}

static void
mbox_update(uint32_t n, uint32_t value, uint32_t mask, uint32_t pos)
{
	wr(mbox, MBOX_ISSR(n), (mbox_get(n) & ~(mask << pos)) | ((value & mask) << pos));
}

/* a PMU bit to wait for: true once (reg & mask) == want, within ms */
static bool
pmu_wait(uint32_t off, uint32_t mask, uint32_t want, uint32_t ms)
{
	for (uint32_t i = 0; i <= ms * 10; i++) {
		if ((rd(pmu, off) & mask) == want) {
			return true;
		}
		delay(100);
	}
	return false;
}

/* CP_CTRL_S through EL3 (pmucal_smc_read/_write): its two halves read, then written with bit 3 set */
static bool
cp_ctrl_s_set(uint32_t bits, uint32_t *was, uint32_t *now)
{
	uint64_t low = smc(SMC_ID, SMC_READ_CTRL, 0, CP_CTRL_S), high = smc(SMC_ID, SMC_READ_CTRL, 1, CP_CTRL_S);
	uint32_t value;

	if ((low & 0xffff) != 0 || (high & 0xffff) != 0) {
		printf("shannon: 4: CP_CTRL_S cannot be read through EL3 (%llx, %llx)\n", low, high);
		return false;
	}
	value = (uint32_t)((((high >> 16) & 0xffff) << 16) | ((low >> 16) & 0xffff));
	*was = value;
	if (smc(SMC_ID, SMC_WRITE_CTRL, value | bits, CP_CTRL_S) != 0) {
		printf("shannon: 4: CP_CTRL_S cannot be written through EL3\n");
		return false;
	}
	low = smc(SMC_ID, SMC_READ_CTRL, 0, CP_CTRL_S);
	high = smc(SMC_ID, SMC_READ_CTRL, 1, CP_CTRL_S);
	*now = (uint32_t)((((high >> 16) & 0xffff) << 16) | ((low >> 16) & 0xffff));
	return true;
}

static uint64_t
fnv(uint64_t h, const volatile uint8_t *p, uint64_t n)
{
	for (uint64_t i = 0; i < n; i++) {
		h = (h ^ p[i]) * 0x100000001b3ULL;
	}
	return h;
}

/* ---- step 1 ---------------------------------------------------------------------------------------------------- */

static uint32_t
board_revision(void)
{
	volatile uint8_t *p0 = (volatile uint8_t *)ml_io_map(GPIO_PERIC0_PA, 0x1000);
	volatile uint8_t *p1 = (volatile uint8_t *)ml_io_map(GPIO_PERIC1_PA, 0x1000);
	uint32_t g3, g1, rev = 0;

	if (p0 == NULL || p1 == NULL) {
		return 0;
	}
	g3 = rd(p1, 0xC4);      /* gpg3 DAT */
	g1 = rd(p0, 0xA4);      /* gpg1 DAT */
	printf("shannon: 1: the revision's pins: gpg3 CON %08x PUD %08x, gpg1 CON %08x PUD %08x\n", rd(p1, 0xC0), rd(p1, 0xC8),
	    rd(p0, 0xA0), rd(p0, 0xA8));
	/* mif_pdata's gpios, bit 0 first: gpg3-4, -3, -2, -1, gpg1-5, -4, -3, -2 (get_system_rev) */
	rev |= ((g3 >> 4) & 1) << 0 | ((g3 >> 3) & 1) << 1 | ((g3 >> 2) & 1) << 2 | ((g3 >> 1) & 1) << 3;
	rev |= ((g1 >> 5) & 1) << 4 | ((g1 >> 4) & 1) << 5 | ((g1 >> 3) & 1) << 6 | ((g1 >> 2) & 1) << 7;
	printf("shannon: 1: the board's revision %u (gpg3 %02x, gpg1 %02x)\n", rev, g3 & 0xff, g1 & 0xff);
	return rev;
}

static bool
pram_clear_of_cp(void)
{
	DTEntry node;
	void const *prop;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/pram", &node) != kSuccess || SecureDTGetProperty(node, "reg", &prop, &size) != kSuccess ||
	    size < 16) {
		printf("shannon: 1: no /pram in the device tree: taken as clear of the CP's memory\n");
		return true;
	}
	uint64_t const *reg = prop;
	if (reg[0] < CP_MEM_PA + CP_MEM_BYTES && reg[0] + reg[1] > CP_MEM_PA) {
		printf("shannon: 1: the panic log (/pram %llx + %llx) is in the CP's memory (%llx + %llx): the loader did not "
		    "move the payload out; the CP is not started\n", reg[0], reg[1], CP_MEM_PA, CP_MEM_BYTES);
		return false;
	}
	printf("shannon: 1: the panic log at %llx, clear of the CP's memory\n", reg[0]);
	return true;
}

static bool
step_look(uint32_t *rev)
{
	pmu = (volatile uint8_t *)ml_io_map(PMU_PA, 0x4000);
	mbox = (volatile uint8_t *)ml_io_map(MBOX_PA, 0x1000);
	ap2cp_cfg = (volatile uint8_t *)ml_io_map(AP2CP_CFG_PA, 0x1000);
	if (pmu == NULL || mbox == NULL || ap2cp_cfg == NULL) {
		printf("shannon: 1: the registers cannot be mapped\n");
		return false;
	}
	/* (not AP2CP_CFG: it is in the CP's domain, an external abort until the CP's init -- b1v090's panic) */
	printf("shannon: 1: PMU CP_CONFIGURATION %08x CP_STATUS %08x CP_OUT %08x CP_IN %08x\n", rd(pmu, PMU_CP_CONFIGURATION),
	    rd(pmu, PMU_CP_STATUS), rd(pmu, PMU_CP_OUT), rd(pmu, PMU_CP_IN));
	printf("shannon: 1: mailbox INTSR0 %08x, words %08x %08x %08x %08x\n", rd(mbox, MBOX_INTSR0), mbox_get(0),
	    mbox_get(1), mbox_get(2), mbox_get(3));
	if ((rd(pmu, PMU_CP_STATUS) & 1) != 0) {
		printf("shannon: 1: the CP is already out of reset (someone before this kernel started it): left alone\n");
		return false;
	}
	*rev = board_revision();
	return pram_clear_of_cp();
}

/* ---- step 2 ---------------------------------------------------------------------------------------------------- */

static bool
step_read(void)
{
	uint8_t *head = kalloc_data(4096, Z_WAITOK | Z_ZERO);
	uint64_t radio = 0;
	int error = ENXIO;

	if (head == NULL) {
		return false;
	}
	/* the storage comes up beside this thread: a minute for it */
	for (int i = 0; i < 60 && (error = hakios_ufs_read_partition("radio", 0, head, 4096, &radio)) == ENXIO; i++) {
		delay(1000000);
	}
	if (error != 0) {
		printf("shannon: 2: the partition radio cannot be read (%d)\n", error);
		kfree_data(head, 4096);
		return false;
	}
	for (int k = 0; k < PARTS; k++) {
		const struct toc_entry *e = (const struct toc_entry *)(head + 32 * k);

		if (strncmp(e->name, part_names[k], sizeof(e->name)) != 0) {
			printf("shannon: 2: radio's table of contents: entry %d is not %s: not the firmware this was written "
			    "for\n", k, part_names[k]);
			kfree_data(head, 4096);
			return false;
		}
		parts[k] = *e;
		printf("shannon: 2: %-4s from %08x, %08x bytes, to the CP's %08x (crc %08x)\n", part_names[k], e->b_offset,
		    e->size, e->m_offset, e->crc);
	}
	kfree_data(head, 4096);
	for (int k = 0; k < PARTS; k++) {
		uint64_t at = (uint64_t)parts[k].m_offset - CP_ADDR_BASE;

		if (parts[k].m_offset < CP_ADDR_BASE || at + parts[k].size > CP_MAP_BYTES ||
		    (k != PART_NV && (uint64_t)parts[k].b_offset + parts[k].size > radio)) {
			printf("shannon: 2: %s does not fit (%08x + %08x; radio %llx bytes)\n", part_names[k], parts[k].m_offset,
			    parts[k].size, radio);
			return false;
		}
	}
	error = hakios_partition_file("efs", "/efs", "/nv_data.bin", 4u << 20, &nv_data, &nv_size);
	if (error != 0 || nv_size != parts[PART_NV].size) {
		printf("shannon: 2: efs /nv_data.bin: %s (%d, %llu bytes, %u wanted)\n", error != 0 ? "cannot be read" :
		    "not the NV's size", error, nv_size, parts[PART_NV].size);
		return false;
	}
	printf("shannon: 2: efs /nv_data.bin: %llu bytes, read\n", nv_size);
	{
		/*
		 * How many SIM slots: cbd reads efs /factory.prop (the digit after its first '=') and writes it to
		 * mif_pdata/sim/ds_detect, whose value less one is the mailbox's DS_DET (SBI_DS_DET_POS). boot-arg
		 * s10_sims=N stands in for it.
		 */
		const uint8_t *prop = NULL;
		uint64_t prop_size = 0;
		int forced = 0;

		if (PE_parse_boot_argn("s10_sims", &forced, sizeof(forced)) && forced >= 1 && forced <= 2) {
			sim_count = forced;
			printf("shannon: 2: %d SIM slots (s10_sims=)\n", sim_count);
		} else if (hakios_partition_file("efs", "/efs", "/factory.prop", 4096, &prop, &prop_size) == 0 && prop != NULL) {
			uint64_t k;

			for (k = 0; k < prop_size && k < 128 && prop[k] != '='; k++) {
			}
			if (k + 1 < prop_size && prop[k + 1] >= '1' && prop[k + 1] <= '2') {
				sim_count = prop[k + 1] - '0';
			}
			printf("shannon: 2: efs /factory.prop (%llu bytes): %d SIM slots\n", prop_size, sim_count);
		} else {
			printf("shannon: 2: efs /factory.prop not read: %d SIM slot\n", sim_count);
		}
	}
	return true;
}

/* ---- step 3 ---------------------------------------------------------------------------------------------------- */

static bool
load_part(int k, uint8_t *chunk, uint32_t chunk_bytes)
{
	volatile uint8_t *dst = cp_mem + (parts[k].m_offset - CP_ADDR_BASE);
	uint64_t h_src = 0xcbf29ce484222325ULL, h_dst;
	uint32_t done = 0;

	while (done < parts[k].size) {
		uint32_t n = parts[k].size - done < chunk_bytes ? parts[k].size - done : chunk_bytes;

		if (k == PART_NV) {
			memcpy(chunk, nv_data + done, n);
		} else {
			int error = hakios_ufs_read_partition("radio", (uint64_t)parts[k].b_offset + done, chunk, n, NULL);

			if (error != 0) {
				printf("shannon: 3: %s: radio read at %x failed (%d)\n", part_names[k], parts[k].b_offset + done, error);
				return false;
			}
		}
		memcpy((void *)(uintptr_t)(dst + done), chunk, n);
		h_src = fnv(h_src, chunk, n);
		done += n;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	h_dst = fnv(0xcbf29ce484222325ULL, dst, parts[k].size);
	printf("shannon: 3: %-4s %u bytes at %llx: %s\n", part_names[k], parts[k].size,
	    CP_MEM_PA + (parts[k].m_offset - CP_ADDR_BASE), h_dst == h_src ? "read back the same" : "NOT read back the same");
	return h_dst == h_src;
}

/*
 * Before the binaries (cbd -tss310: start_shannon310_boot): the CP's RAM log asked of EL3 (modem_main.c's probe), then
 * "Request Security : non-secure mode" = CP_BOOT_RE_INIT, inside which shmem_security_request does the CP's first init
 * (cal_cp_init) -- b1v090 did neither before writing, and its CP then never said INIT_START.
 */
static bool
cp_first_init(void)
{
	uint32_t was = 0, now = 0;
	uint64_t answer;

	smc(SMC_ID_CLK, 0, 0, 0);
	answer = smc(SMC_ID, CP_BOOT_REQ_CP_RAM_LOGGING, 0, 0);
	smc(SMC_ID_CLK, 1, 0, 0);
	cplog = answer == 0;
	printf("shannon: 3: the CP's RAM log asked of EL3: %llx (%s)\n", answer, cplog ? "on" : "not on: left off");

	smc(SMC_ID_CLK, 0, 0, 0);
	if (!cp_ctrl_s_set(CP_START, &was, &now)) {
		smc(SMC_ID_CLK, 1, 0, 0);
		return false;
	}
	wr(pmu, PMU_CP_CONFIGURATION, rd(pmu, PMU_CP_CONFIGURATION) | 1);
	bool status = pmu_wait(PMU_CP_STATUS, 1, 1, 100), in = pmu_wait(PMU_CP_IN, 1u << 4, 1u << 4, 100);
	started = true;
	printf("shannon: 3: CP init: CP_CTRL_S %08x -> %08x, CP_CONFIGURATION %08x, CP_STATUS %08x%s, CP_IN %08x%s\n", was,
	    now, rd(pmu, PMU_CP_CONFIGURATION), rd(pmu, PMU_CP_STATUS), status ? "" : " (not up in 100 ms)",
	    rd(pmu, PMU_CP_IN), in ? "" : " (no bit 4 in 100 ms)");
	answer = smc(SMC_ID, CP_BOOT_RE_INIT, 0, 0);
	smc(SMC_ID_CLK, 1, 0, 0);
	printf("shannon: 3: EL3's CP_BOOT_RE_INIT: %llx (%s)\n", answer,
	    answer < sizeof(smc_errors) / sizeof(smc_errors[0]) ? smc_errors[answer] : "?");
	return true;
}

static bool
step_load(void)
{
	const uint32_t chunk_bytes = 1u << 20;
	uint8_t *chunk;
	bool good = true;
	uint64_t t0, t1;

	cp_mem = (volatile uint8_t *)hakios_physmap_wc(CP_MEM_PA, CP_MAP_BYTES);
	if (cp_mem == NULL) {
		printf("shannon: 3: the CP's memory cannot be mapped\n");
		return false;
	}
	if (!cp_first_init()) {
		return false;
	}
	chunk = kalloc_data(chunk_bytes, Z_WAITOK);
	if (chunk == NULL) {
		return false;
	}
	clock_get_uptime(&t0);
	for (int k = 0; good && k < PARTS; k++) {
		good = load_part(k, chunk, chunk_bytes);
	}
	clock_get_uptime(&t1);
	kfree_data(chunk, chunk_bytes);
	uint64_t ns;
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	printf("shannon: 3: the firmware %s in %llu ms\n", good ? "written" : "NOT written", ns / 1000000);
	return good;
}

/* ---- step 4 ---------------------------------------------------------------------------------------------------- */

static inline uint32_t
ipc_word(uint32_t off)
{
	return *(volatile uint32_t *)(cp_ipc + off);
}

static inline void
ipc_set(uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(cp_ipc + off) = value;
}

/* one UDL request into the RAW TX queue (udl_write: no doorbell; the CP's boot polls the queue) */
static bool
udl_send(uint32_t req)
{
	uint8_t frame[8] = { SIPC5_START | SIPC5_PADDING, UDL_CH_BOOT, 8, 0, (uint8_t)req, (uint8_t)(req >> 8),
		             (uint8_t)(req >> 16), (uint8_t)(req >> 24) };
	uint32_t head = ipc_word(IPC_RAW_TX_HEAD), tail = ipc_word(IPC_RAW_TX_TAIL);

	if (head >= IPC_RAW_TX_SIZE || tail >= IPC_RAW_TX_SIZE) {
		printf("shannon: 4: the RAW TX queue is not valid (head %x tail %x)\n", head, tail);
		return false;
	}
	for (uint32_t i = 0; i < sizeof(frame); i++) {
		cp_ipc[IPC_RAW_TX_BUFF + (head + i) % IPC_RAW_TX_SIZE] = frame[i];
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	ipc_set(IPC_RAW_TX_HEAD, (head + sizeof(frame)) % IPC_RAW_TX_SIZE);
	__asm__ volatile ("dsb sy" ::: "memory");
	return true;
}

/* the next frame of the RAW RX queue, if any: its first payload word in *word; false when the queue is empty */
static bool
udl_take(uint32_t *word, uint8_t *config, uint8_t *channel, uint32_t *length)
{
	uint32_t head = ipc_word(IPC_RAW_RX_HEAD), tail = ipc_word(IPC_RAW_RX_TAIL), hdr, len, used;
	uint8_t b[10];

	if (head == tail || head >= IPC_RAW_RX_SIZE || tail >= IPC_RAW_RX_SIZE) {
		return false;
	}
	for (uint32_t i = 0; i < sizeof(b); i++) {
		b[i] = cp_ipc[IPC_RAW_RX_BUFF + (tail + i) % IPC_RAW_RX_SIZE];
	}
	hdr = (b[0] & SIPC5_EXT) ? ((b[0] & SIPC5_CTL) ? 5 : 6) : 4;
	len = (hdr == 6) ? (uint32_t)b[2] | (uint32_t)b[3] << 8 | (uint32_t)b[4] << 16 | (uint32_t)b[5] << 24 :
	    (uint32_t)b[2] | (uint32_t)b[3] << 8;
	*config = b[0];
	*channel = b[1];
	*length = len;
	*word = 0;
	for (uint32_t i = 0; i < 4; i++) {
		*word |= (uint32_t)cp_ipc[IPC_RAW_RX_BUFF + (tail + hdr + i) % IPC_RAW_RX_SIZE] << (8 * i);
	}
	used = (b[0] & SIPC5_PADDING) ? (len + 3) & ~3u : len;
	if (used < hdr || used > IPC_RAW_RX_SIZE) {
		used = (head + IPC_RAW_RX_SIZE - tail) % IPC_RAW_RX_SIZE;       /* not a frame: the queue emptied */
	}
	ipc_set(IPC_RAW_RX_TAIL, (tail + used) % IPC_RAW_RX_SIZE);
	__asm__ volatile ("dsb sy" ::: "memory");
	return true;
}

/*
 * std_udl_req_resp: the request, then its answer (up to 3 s). After 1 s without one the CP is also rung the way
 * send_ipc_irq rings it for RAW data (message word 0x81, interrupt 0), in case its boot waits for a doorbell.
 */
static bool
udl_req_resp(uint32_t req, uint32_t want)
{
	uint32_t ms, word = 0, length = 0, frames = 0;
	uint8_t config = 0, channel = 0;
	bool rung = false;

	if (!udl_send(req)) {
		return false;
	}
	for (ms = 0; ms < 3000; ms += 2) {
		while (udl_take(&word, &config, &channel, &length)) {
			frames++;
			printf("shannon: 4: UDL %04x: from the CP at %u ms: frame config %02x channel %02x length %u, %08x%s\n", req,
			    ms, config, channel, length, word, word == want ? " (the answer)" : "");
			if (word == want) {
				return true;
			}
		}
		if (ms == 1000 && !rung) {
			rung = true;
			wr(mbox, MBOX_ISSR(MBX_AP2CP_MSG), MASK_INT_VALID | MASK_SEND_RAW);
			wr(mbox, MBOX_INTGR1, 1u << INT_AP2CP_MSG);
		}
		delay(2000);
	}
	printf("shannon: 4: UDL %04x: no %04x in 3 s (%u frames; TX head %x tail %x, RX head %x tail %x; the CP's word %08x, "
	    "its message word %08x)\n", req, want, frames, ipc_word(IPC_RAW_TX_HEAD), ipc_word(IPC_RAW_TX_TAIL),
	    ipc_word(IPC_RAW_RX_HEAD), ipc_word(IPC_RAW_RX_TAIL), mbox_get(MBX_CP_STATUS), mbox_get(MBX_CP2AP_MSG));
	return false;
}

static bool
step_start(uint32_t rev)
{
	uint64_t answer;
	uint32_t tries = 0, ms;

	/* init_mailbox_regs(): every word 0, then our status: no CP log backtrace, the SIM slots (ds_detect - 1), the board */
	for (uint32_t i = 0; i < MBOX_WORDS; i++) {
		wr(mbox, MBOX_ISSR(i), 0);
	}
	mbox_update(MBX_AP_STATUS, (uint32_t)(sim_count - 1), 0x3, SBI_DS_DET_POS);
	mbox_update(MBX_AP_STATUS, rev, 0xff, SBI_SYS_REV_POS);
	if (cplog) {
		mbox_update(MBX_AP_STATUS, 1, 0x1, SBI_EXT_BACKTRACE_POS);
	}

	/* "Request Security : secure mode": EL3 checks and opens the firmware */
	smc(SMC_ID_CLK, 0, 0, 0);
	answer = smc(SMC_ID, CP_MEM_PA | 0, parts[PART_BOOT].size, parts[PART_MAIN].size);
	while (answer == CP_CHECK_SIGN_NOT_FINISH && tries < 0x1000) {
		tries++;
		answer = smc(SMC_ID, MODE_CP_CHECK_CONTINUE, 0, 0);
	}
	smc(SMC_ID_CLK, 1, 0, 0);
	printf("shannon: 4: EL3's signature check (mode %llx, BOOT %x, MAIN %x): %llx (%s), asked again %u times\n",
	    CP_MEM_PA, parts[PART_BOOT].size, parts[PART_MAIN].size, answer,
	    answer < sizeof(smc_errors) / sizeof(smc_errors[0]) ? smc_errors[answer] : "?", tries);
	if (answer != 0) {
		return false;
	}

	/* s5000ap_on(): PDA active, then AP2CP_CFG */
	mbox_update(MBX_AP_STATUS, 1, 0x1, SBI_PDA_ACTIVE_POS);
	if ((rd(pmu, PMU_CP_STATUS) & 1) == 0) {
		printf("shannon: 4: the CP's domain is not up (CP_STATUS %08x): AP2CP_CFG not touched\n", rd(pmu, PMU_CP_STATUS));
		return false;
	}
	wr(ap2cp_cfg, 0, 1);
	printf("shannon: 4: our status word %08x; AP2CP_CFG %08x\n", mbox_get(MBX_AP_STATUS), rd(ap2cp_cfg, 0));
	if (rd(ap2cp_cfg, 0) != 1) {
		return false;
	}

	/* BOOT ON (s5000ap_boot_on): the CP's boot says it runs (cp_status) before the AP goes on, 100 x 10-20 ms */
	for (ms = 0; ms < 2000 && ((mbox_get(MBX_CP_STATUS) >> SBI_CP_STATUS_POS) & 0xf) == 0; ms += 10) {
		delay(10000);
	}
	printf("shannon: 4: BOOT ON: the CP's status word %08x after %u ms\n", mbox_get(MBX_CP_STATUS), ms);

	/*
	 * cbd's IOCTL_MODEM_DL_START (shmem_start_download, then s5000ap_modem_boot_confirm): the legacy map at the IPC
	 * region's start made empty (reset_ipc_map: its heads and tails 0), its magic "BOOT", and ap_status 1 in our
	 * status word: what the CP's boot waits for before its firmware says INIT_START (b1v090 without it: no word).
	 */
	cp_ipc = (volatile uint8_t *)hakios_physmap_wc(CP_MEM_PA + CP_IPC_OFF, CP_IPC_BYTES);
	if (cp_ipc == NULL) {
		printf("shannon: 4: the IPC region cannot be mapped\n");
		return false;
	}
	for (uint32_t off = 0; off < 0x100; off += 4) {
		*(volatile uint32_t *)(cp_ipc + off) = 0;
	}
	*(volatile uint32_t *)(cp_ipc + 4) = 0;                 /* access */
	*(volatile uint32_t *)(cp_ipc + 0) = MEM_BOOT_MAGIC;    /* magic */
	__asm__ volatile ("dsb sy" ::: "memory");
	mbox_update(MBX_AP_STATUS, 1, 0xf, SBI_AP_STATUS_POS);
	printf("shannon: 4: DL_START: the IPC region's magic %08x (at %llx); our status word %08x (ap_status 1)\n",
	    *(volatile uint32_t *)cp_ipc, CP_MEM_PA + CP_IPC_OFF, mbox_get(MBX_AP_STATUS));

	/* HANDSHAKE COMMAND (std_boot_finish_handshake): stage 0's DONE, then stage 15's START: "boot_done, fin" */
	if (!udl_req_resp(0x900d, 0xa00d) || !udl_req_resp(0x9f00, 0xaf00)) {
		return true;            /* (step 5 still watches and tells what the CP did) */
	}
	printf("shannon: 4: handshake done: the CP's boot has every stage\n");
	return true;
}

/* ---- step 5 ---------------------------------------------------------------------------------------------------- */

static const char *
cmd_name(uint32_t cmd)
{
	switch (cmd) {
	case 0x01: return "INIT_START";
	case 0x02: return "INIT_END";
	case 0x03: return "REQ_ACTIVE";
	case 0x05: return "REQ_TIME_SYNC";
	case 0x07: return "CRASH_RESET";
	case 0x08: return "PHONE_START";
	case 0x09: return "CRASH_EXIT";
	case 0x0B: return "NV_REBUILDING";
	case 0x0E: return "SILENT_NV_REBUILD";
	default: return "?";
	}
}

/* what of the CP's RAM log reads as text: runs of 6 or more printable bytes, up to 6 KB of them, into the log */
static void
cp_log_strings(void)
{
	volatile uint8_t *log;
	char line[200];
	uint32_t n = 0, shown = 0, nonzero = 0;

	if (!cplog || (log = (volatile uint8_t *)hakios_physmap_wc(CP_MEM_PA + CP_LOG_OFF, CP_LOG_BYTES)) == NULL) {
		return;
	}
	for (uint64_t i = 0; i < CP_LOG_BYTES && shown < 6144; i++) {
		uint8_t c = log[i];

		nonzero += c != 0;
		if (c >= 0x20 && c < 0x7f && n < sizeof(line) - 1) {
			line[n++] = (char)c;
			continue;
		}
		if (n >= 6) {
			line[n] = 0;
			printf("shannon: cplog %06llx: %s\n", i - n, line);
			shown += n;
		}
		n = 0;
		if (i >= 0x400000 && shown == 0 && nonzero == 0) {
			break;          /* 4 MB of nothing: no log */
		}
	}
	printf("shannon: 5: the CP's RAM log at %llx: %u bytes of text shown, %u nonzero bytes seen\n", CP_MEM_PA + CP_LOG_OFF,
	    shown, nonzero);
}

static bool
step_wait(void)
{
	uint32_t ms, status = 0, messages = 0;
	bool init_start = false;

	for (ms = 0; ms < 2000; ms += 10) {
		status = (mbox_get(MBX_CP_STATUS) >> SBI_CP_STATUS_POS) & 0xf;
		if (status != 0) {
			break;
		}
		delay(10000);
	}
	printf("shannon: 5: the CP's status word %08x (cp_status %u) after %u ms%s\n", mbox_get(MBX_CP_STATUS), status, ms,
	    status != 0 ? ": it runs its firmware" : ": no word from it");
	for (ms = 0; ms < wait_s * 1000 && messages < 16; ms += 5) {
		uint32_t pending = rd(mbox, MBOX_INTSR0) & (1u << (16 + IRQ_CP2AP_MSG));

		if (pending != 0) {
			uint32_t msg = mbox_get(MBX_CP2AP_MSG);

			wr(mbox, MBOX_INTCR0, pending);
			messages++;
			printf("shannon: 5: at %u ms, from the CP: %04x%s%s\n", ms, msg,
			    (msg & (MSG_VALID | MSG_CMD)) == (MSG_VALID | MSG_CMD) ? " = " : " (not a command)",
			    (msg & (MSG_VALID | MSG_CMD)) == (MSG_VALID | MSG_CMD) ? cmd_name(msg & 0x3f) : "");
			if ((msg & (MSG_VALID | MSG_CMD)) == (MSG_VALID | MSG_CMD) && (msg & 0x3f) == CMD_INIT_START) {
				init_start = true;
				break;
			}
		}
		delay(5000);
	}
	printf("shannon: 5: mailbox INTSR0 %08x INTSR1 %08x; words 0-7 %08x %08x %08x %08x %08x %08x %08x %08x, 8-15 %08x %08x "
	    "%08x %08x %08x %08x %08x %08x\n", rd(mbox, MBOX_INTSR0), rd(mbox, 0x28), mbox_get(0), mbox_get(1), mbox_get(2),
	    mbox_get(3), mbox_get(4), mbox_get(5), mbox_get(6), mbox_get(7), mbox_get(8), mbox_get(9), mbox_get(10),
	    mbox_get(11), mbox_get(12), mbox_get(13), mbox_get(14), mbox_get(15));
	if (cp_ipc != NULL) {
		const volatile uint32_t *w = (const volatile uint32_t *)cp_ipc;

		printf("shannon: 5: the IPC region's first words: %08x %08x %08x %08x %08x %08x %08x %08x\n", w[0], w[1], w[2], w[3],
		    w[4], w[5], w[6], w[7]);
	}
	if (!init_start) {
		cp_log_strings();       /* (seconds of reads: not while the CP waits for PIF_INIT_DONE) */
	}
	printf("shannon: 5: %s; the CP's status word %08x, PMU CP_STATUS %08x CP_IN %08x CP_OUT %08x\n", init_start ?
	    "INIT_START: the modem's firmware is up and asks for its shared buffers" :
	    "no INIT_START from the CP", mbox_get(MBX_CP_STATUS), rd(pmu, PMU_CP_STATUS), rd(pmu, PMU_CP_IN),
	    rd(pmu, PMU_CP_OUT));
	return init_start;
}

/* ---- step 6: the link (SBD, PIF_INIT_DONE, PHONE_START, INIT_END) ---------------------------------------------- */

static inline void
ipc_set16(uint32_t off, uint16_t value)
{
	*(volatile uint16_t *)(cp_ipc + off) = value;
}

static inline uint16_t
ipc_word16(uint32_t off)
{
	return *(volatile uint16_t *)(cp_ipc + off);
}

/* send_ipc_irq: the message word, then interrupt 0 */
static void
ap2cp_msg(uint16_t value)
{
	wr(mbox, MBOX_ISSR(MBX_AP2CP_MSG), value);
	__asm__ volatile ("dsb sy" ::: "memory");
	wr(mbox, MBOX_INTGR1, 1u << INT_AP2CP_MSG);
}

static uint32_t
sbd_rp(int dir, uint32_t id)
{
	return sbd_rbps + 2 * (SBD_CHANNELS * (2 * dir + 0) + id);
}

static uint32_t
sbd_wp(int dir, uint32_t id)
{
	return sbd_rbps + 2 * (SBD_CHANNELS * (2 * dir + 1) + id);
}

/* init_sbd_link */
static bool
sbd_init(void)
{
	uint32_t desc = SBD_DESC_OFF, buff = SBD_BUFF_OFF;

	for (uint32_t off = SBD_DESC_OFF; off < SBD_BUFF_OFF; off += 4) {
		ipc_set(off, 0);
	}
	const uint32_t g = desc;
	desc += SBD_GDESC_BYTES;
	sbd_rbps = desc;
	desc += 2 * 2 * 2 * SBD_CHANNELS;
	ipc_set(g + 0, 1);                      /* version */
	ipc_set(g + 4, SBD_CHANNELS);
	ipc_set(g + 8, sbd_rbps);
	for (uint32_t i = 0; i < SBD_CHANNELS; i++) {
		for (int dir = 0; dir < 2; dir++) {
			const struct sbd_chan *c = &sbd_chans[i];
			uint32_t rbd = g + 12 + SBD_MAX_CH * 16 + (i * 2 + dir) * 20, region = buff;

			buff += (uint32_t)c->len[dir] * c->size[dir];
			sbd_rbs[i][dir].addr_v = desc;
			desc += 4u * c->len[dir];
			sbd_rbs[i][dir].size_v = desc;
			desc += 4u * c->len[dir];
			if (desc > SBD_BUFF_OFF || buff > CP_IPC_BYTES) {
				printf("shannon: 6: SBD does not fit (descriptors to %x, buffers to %x)\n", desc, buff);
				return false;
			}
			for (uint32_t k = 0; k < c->len[dir]; k++) {
				ipc_set(sbd_rbs[i][dir].addr_v + 4 * k, region + k * c->size[dir]);
				ipc_set(sbd_rbs[i][dir].size_v + 4 * k, 0);
			}
			ipc_set16(rbd + 0, c->ch);
			ipc_set16(rbd + 2, 0);
			ipc_set16(rbd + 4, (uint16_t)dir);
			ipc_set16(rbd + 6, 1);                           /* signaling: interrupt */
			ipc_set(rbd + 8, MASK_INT_VALID | MASK_SEND_DATA);
			ipc_set16(rbd + 12, c->len[dir]);
			ipc_set16(rbd + 14, (uint16_t)i);
			ipc_set16(rbd + 16, c->size[dir]);
			ipc_set16(rbd + 18, 0);
			ipc_set(g + 12 + i * 16 + dir * 8 + 0, rbd);     /* rb_ch[i]: ul_rbd, ul_sbdv, dl_rbd, dl_sbdv */
			ipc_set(g + 12 + i * 16 + dir * 8 + 4, sbd_rbs[i][dir].addr_v);
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	printf("shannon: 6: SBD: %u channels, pointers at %x, descriptors to %x, buffers to %x of %llx\n", (uint32_t)SBD_CHANNELS,
	    sbd_rbps, desc, buff, CP_IPC_BYTES);
	return true;
}

/* write_clk_table_to_shmem: the ECT's DVFS tables of the Exynos 9820 (kHz), at the legacy map's reserved area */
static void
clock_table_write(void)
{
	static const uint32_t cl0[] = { 1950000, 1846000, 1742000, 1638000, 1534000, 1456000, 1352000, 1248000, 1144000,
		                        1053000, 949000, 832000, 728000, 650000, 520000, 442000, 312000, 208000 };
	static const uint32_t cl1[] = { 2314000, 2210000, 2184000, 2080000, 1924000, 1794000, 1690000, 1586000, 1508000,
		                        1404000, 1300000, 1170000, 1066000, 962000, 858000, 754000, 650000, 507000 };
	static const uint32_t mif[] = { 2093000, 2002000, 1794000, 1539000, 1352000, 1014000, 845000, 676000, 546000, 421000 };
	static const uint32_t intf[] = { 534000, 400000, 336000, 267000, 178000, 107000 };
	static const struct { const char *name; const uint32_t *f; uint32_t n; } t[4] = {
		{ "CL0", cl0, sizeof(cl0) / 4 }, { "CL1", cl1, sizeof(cl1) / 4 }, { "MIF", mif, sizeof(mif) / 4 },
		{ "INT", intf, sizeof(intf) / 4 } };
	uint32_t at = 0x28;

	ipc_set(at, 0x00305443);        /* "CT0" */
	ipc_set(at + 4, 4);
	for (int i = 0; i < 4; i++) {
		ipc_set(at + 8 + i * 8, (uint32_t)t[i].name[0] | (uint32_t)t[i].name[1] << 8 | (uint32_t)t[i].name[2] << 16);
		ipc_set(at + 12 + i * 8, t[i].n);
	}
	at += 8 + 4 * 8;
	for (int i = 0; i < 4; i++) {
		for (uint32_t k = 0; k < t[i].n; k++, at += 4) {
			ipc_set(at, t[i].f[k]);
		}
	}
}

/* write_cp_etdac_otp_to_shmem: two OTP words of the chip id block, at the descriptors' start - 8 */
static void
etdac_write(void)
{
	volatile uint8_t *chipid = (volatile uint8_t *)ml_io_map(0x10000000, 0x10000);
	uint32_t r0, r1, data;

	if (chipid == NULL) {
		return;
	}
	r0 = rd(chipid, 0xA038);
	r1 = rd(chipid, 0xA03C);
	data = (((r1 >> 8) & 0x0F) << 24) + (((r1 >> 0) & 0xFF) << 16) + (((r0 >> 24) & 0xFF) << 8) + ((r0 >> 16) & 0xFF);
	ipc_set(SBD_DESC_OFF - 8, 0xEDAC);
	ipc_set(SBD_DESC_OFF - 4, data);
	printf("shannon: 6: ETDAC OTP %08x %08x -> %08x\n", r1, r0, data);
}

static uint32_t frames_seen, lines_left = 400;

/*
 * What SpringBoard's status bar shows (libhakios.sb.dylib reads these, as it does hakios.mpss.c's on the Qualcomm
 * phones): sysctl kern.hakios.cellular_up, _registered, _bars, _dbm, _radio, _operator, from the modem's own
 * notifications -- IPC_NET_REGIST (0x0805: {act, domain, status}; status 2 home, 6 roaming), IPC_NET_CURRENT_PLMN
 * (0x0803: the PLMN at +3), the network's name (0x080c: at +5), IPC_DISP_ICON_INFO (0x0701: bars at +1) and
 * IPC_DISP_RSSI_INFO (0x0706: -dBm at +0), and the SIM's state (IPC_SEC_PIN_STATUS 0x0501: 0x80 no card).
 */
/*
 * Two SIMs: the modem answers each on its own FMT channel, the first's on ipc0 (0xeb), the second's on ipc1 (0xec), as
 * Android's two RIL instances have /dev/umts_ipc0 and /dev/umts_ipc1. The second SIM's are kern.hakios.cellular2_*.
 */
struct cell {
	int registered, bars, dbm, radio, sim;
	char operator_name[40], plmn[8];
	uint8_t registered_by[4];       /* per domain (1, 2 CS, 3 PS): the last status */
};

#ifndef HAKIOS_MODEM
static int cellular_up;
static struct cell cells[2] = { { .sim = -1 }, { .sim = -1 } };
static char cellular_imei[20], cellular_imei2[20];

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_up, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_up, 0,
    "the modem runs and its link is up (Shannon)");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_sims, CTLFLAG_RD | CTLFLAG_LOCKED, &sim_count, 0,
    "SIM slots the modem was told of (efs /factory.prop, as cbd reads it)");
#define CELL_SYSCTLS(prefix, c)                                                                                         \
	SYSCTL_INT(_kern_hakios, OID_AUTO, prefix##_registered, CTLFLAG_RD | CTLFLAG_LOCKED, &(c).registered, 0,       \
	    "registered with a network");                                                                              \
	SYSCTL_INT(_kern_hakios, OID_AUTO, prefix##_bars, CTLFLAG_RD | CTLFLAG_LOCKED, &(c).bars, 0, "signal, 0 to 4 bars"); \
	SYSCTL_INT(_kern_hakios, OID_AUTO, prefix##_dbm, CTLFLAG_RD | CTLFLAG_LOCKED, &(c).dbm, 0, "signal, dBm; 0: none read"); \
	SYSCTL_INT(_kern_hakios, OID_AUTO, prefix##_radio, CTLFLAG_RD | CTLFLAG_LOCKED, &(c).radio, 0,                 \
	    "the radio, as hakios.mpss.c says it: 4 GSM, 5 UMTS, 8 LTE");                                              \
	SYSCTL_INT(_kern_hakios, OID_AUTO, prefix##_sim, CTLFLAG_RD | CTLFLAG_LOCKED, &(c).sim, 0,                     \
	    "the SIM's state (IPC_SEC_PIN_STATUS): 0 ready, 0x80 no card, 0x82/0x83 loaded; -1 not said");             \
	SYSCTL_STRING(_kern_hakios, OID_AUTO, prefix##_operator, CTLFLAG_RD | CTLFLAG_LOCKED, (c).operator_name, 0,    \
	    "the serving network's name; empty when none");                                                            \
	SYSCTL_STRING(_kern_hakios, OID_AUTO, prefix##_plmn, CTLFLAG_RD | CTLFLAG_LOCKED, (c).plmn, 0, "the serving network's MCC MNC")
CELL_SYSCTLS(cellular, cells[0]);
CELL_SYSCTLS(cellular2, cells[1]);
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_imei, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_imei, 0,
    "the phone's IMEI, as the modem says it (IPC_MISC_ME_SN); never logged");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_imei2, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_imei2, 0,
    "the second SIM slot's IMEI (IPC_MISC_ME_SN on ipc1); never logged");

/*
 * Calls (Samsung IPC 4.1, as libsec-ril's IpcProtocol41Call builds them): IPC_CALL_OUTGOING 0x0201 EXEC {0x00, 0x01
 * voice, CLIR, the number's length, its prefix (0x11 international, '+' left out; 0x21 otherwise), the number (82
 * bytes), ..., 0 at byte 91}; IPC_CALL_RELEASE 0x0203 EXEC and IPC_CALL_ANSWER 0x0204 EXEC, no data. The modem says
 * IPC_CALL_INCOMING 0x0202 and IPC_CALL_STATUS 0x0205. Userland (hakios-ccd) writes kern.hakios.cellular_dial ("1:number",
 * the SIM's slot first), _hangup and _answer (the slot); the link's thread sends them. The call's state is
 * kern.hakios.cellular_call: 0 none, 1 dialing, 2 ringing (incoming), 3 active, 4 ended; _call_slot its SIM.
 */
static char call_number[48];
static volatile int call_command, call_command_slot;   /* 1 dial, 2 release, 3 answer; written by sysctl, sent by the link */
static int call_state, call_slot;

static int
sysctl_dial SYSCTL_HANDLER_ARGS
{
	char line[56] = "";
	int error = sysctl_handle_string(oidp, line, sizeof(line), req);

	(void)arg1;
	(void)arg2;
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (line[0] < '1' || line[0] > '2' || line[1] != ':' || line[2] == 0) {
		return EINVAL;
	}
	snprintf(call_number, sizeof(call_number), "%s", line + 2);
	call_command_slot = line[0] - '1';
	call_command = 1;
	return 0;
}

/*
 * SMS out (IPC_SMS_SEND_MSG 0x0401 EXEC, libsec-ril IpcTxSendSms: {type 0x02 outgoing, 0x01 single, the domain 0x02,
 * length, the SMSC address (0: the SIM's) and the TPDU}). hakios-ccd writes kern.hakios.cellular_sms "SLOT:HEX" (an
 * SMS-SUBMIT TPDU, one part each); four wait at most. Never logged but for their length.
 */
#define SMS_QUEUE 8
static uint8_t sms_tpdu[SMS_QUEUE][176];
static uint32_t sms_len[SMS_QUEUE], sms_slot[SMS_QUEUE];
static volatile uint32_t sms_in, sms_out;
static int sms_sent, sms_failed;

static int
hexval(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static int
sysctl_sms SYSCTL_HANDLER_ARGS
{
	static char line[2 + 2 * 176 + 2];
	int error;
	uint32_t k, n, slot = sms_in % SMS_QUEUE;

	(void)arg1;
	(void)arg2;
	line[0] = 0;
	error = sysctl_handle_string(oidp, line, sizeof(line), req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if ((line[0] != '1' && line[0] != '2') || line[1] != ':') {
		return EINVAL;
	}
	if (sms_in - sms_out >= SMS_QUEUE) {
		return EBUSY;
	}
	for (n = 0, k = 2; line[k] && line[k + 1] && n < sizeof(sms_tpdu[0]); k += 2) {
		int hi = hexval(line[k]), lo = hexval(line[k + 1]);

		if (hi < 0 || lo < 0) {
			return EINVAL;
		}
		sms_tpdu[slot][n++] = (uint8_t)(hi << 4 | lo);
	}
	if (n < 4) {
		return EINVAL;
	}
	sms_len[slot] = n;
	sms_slot[slot] = (uint32_t)(line[0] - '1');
	sms_in++;
	return 0;
}

static int
sysctl_call_command SYSCTL_HANDLER_ARGS
{
	int slot = 0, error = sysctl_handle_int(oidp, &slot, 0, req);

	(void)arg1;
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	call_command_slot = slot == 2 ? 1 : 0;
	call_command = arg2;
	return 0;
}

static void
cellular_from(uint32_t slot, uint8_t main_cmd, uint8_t sub_cmd, const volatile uint8_t *d, uint32_t n)
{
	struct cell *c = &cells[slot & 1];
	int was_registered = c->registered, was_bars = c->bars, was_sim = c->sim;

	if (main_cmd == 0x08 && sub_cmd == 0x05 && n >= 3 && d[1] >= 1 && d[1] <= 3) {
		c->registered_by[d[1]] = d[2];
		c->registered = 0;
		for (int k = 1; k <= 3; k++) {
			c->registered |= c->registered_by[k] == 2 || c->registered_by[k] == 6;
		}
		c->radio = d[0] >= 0x20 ? 8 : d[0] >= 0x05 ? 5 : d[0] != 0 ? 4 : 0;
	} else if (main_cmd == 0x08 && sub_cmd == 0x03 && n >= 9) {
		uint32_t k;

		for (k = 0; k < 6 && d[3 + k] >= '0' && d[3 + k] <= '9'; k++) {
			c->plmn[k] = (char)d[3 + k];
		}
		c->plmn[k] = 0;
	} else if (main_cmd == 0x08 && sub_cmd == 0x0c && n >= 6) {
		uint32_t k;

		for (k = 0; k < sizeof(c->operator_name) - 1 && 5 + k < n && d[5 + k] >= 0x20 && d[5 + k] < 0x7f; k++) {
			c->operator_name[k] = (char)d[5 + k];
		}
		if (k > 0) {
			c->operator_name[k] = 0;
		}
	} else if (main_cmd == 0x07 && sub_cmd == 0x01 && n >= 2 && (d[0] & 1)) {
		c->bars = d[1] > 4 ? 4 : d[1];
	} else if (main_cmd == 0x07 && sub_cmd == 0x06 && n >= 8 && d[0] > 0 && d[0] < 0x90) {
		c->dbm = -(int)d[0];
	} else if (main_cmd == 0x0a && sub_cmd == 0x03 && n >= 2 && d[0] == 0x01) {
		char *imei = slot ? cellular_imei2 : cellular_imei;
		uint32_t k, len = d[1] < sizeof(cellular_imei) - 1 ? d[1] : sizeof(cellular_imei) - 1;

		for (k = 0; k < len && 2 + k < n && d[2 + k] >= '0' && d[2 + k] <= '9'; k++) {
			imei[k] = (char)d[2 + k];
		}
		imei[k] = 0;
		printf("shannon: 6: SIM slot %u's IMEI read: %u digits\n", slot + 1, k);
		return;
	} else if (main_cmd == 0x04 && sub_cmd == 0x01) {
		/* IPC_SMS_SEND_MSG's answer {message reference?, result u16}: said by its result only */
		printf("shannon: 6: SIM %u: the SMS answer: %u bytes, %02x %02x %02x\n", slot + 1, n, n > 0 ? d[0] : 0,
		    n > 1 ? d[1] : 0, n > 2 ? d[2] : 0);
		return;
	} else if (main_cmd == 0x02 && (sub_cmd == 0x02 || sub_cmd == 0x05)) {
		int was = call_state;

		if (sub_cmd == 0x02) {
			call_state = 2;
		} else if (n >= 4) {
			/*
			 * IPC_CALL_STATUS {type u16, id, state, reason, end cause} (libsec-ril IpcRxCallStatus reads +9 id,
			 * +0xa state, +0xb, +0xc end cause): 1 dialing, 2 alerting, 3 connected, 4/5 released. No number in it.
			 */
			uint8_t st = d[3];

			printf("shannon: 6: SIM %u: IPC_CALL_STATUS %02x %02x %02x %02x %02x %02x\n", slot + 1, d[0], d[1], d[2], d[3],
			    n > 4 ? d[4] : 0, n > 5 ? d[5] : 0);

			call_state = st == 3 ? 3 : (st == 4 || st == 5) ? 4 : (call_state == 2 ? 2 : 1);
		}
		call_slot = (int)slot + 1;
		if (call_state != was) {
			printf("shannon: 6: SIM %u: the call: %s\n", slot + 1, call_state == 1 ? "dialing" : call_state == 2 ? "ringing" :
			    call_state == 3 ? "active" : "ended");
		}
		return;
	} else if (main_cmd == 0x05 && sub_cmd == 0x01 && n >= 1) {
		c->sim = d[0];
	} else {
		return;
	}
	{
		/* a name of zeros ("000000": SIM 2's, b1v099) is no name; the other SIM's, on the same network, stands in */
		struct cell *other = &cells[(slot & 1) ^ 1];
		bool named = false;

		for (const char *q = c->operator_name; *q; q++) {
			named |= *q < '0' || *q > '9';  /* digits only (a PLMN, "000000") are no name */
		}
		if (!named && c->plmn[0] != 0 && strcmp(other->plmn, c->plmn) == 0 && other->operator_name[0] != 0 &&
		    strcmp(other->operator_name, other->plmn) != 0) {
			snprintf(c->operator_name, sizeof(c->operator_name), "%s", other->operator_name);
		} else if (!named && c->plmn[0] != 0) {
			/* before (or without) the network's own name (0x080c, which can be a minute late): Viet Nam's by PLMN */
			static const struct { const char *plmn, *name; } known[] = {
				{ "45201", "MobiFone" }, { "45202", "Vinaphone" }, { "45204", "Viettel" }, { "45205", "Vietnamobile" },
				{ "45207", "Gmobile" }, { "45208", "Viettel" }, { "45209", "Reddi" },
			};
			const char *name = c->plmn;

			for (uint32_t k = 0; k < sizeof(known) / sizeof(known[0]); k++) {
				if (strcmp(known[k].plmn, c->plmn) == 0) {
					name = known[k].name;
				}
			}
			snprintf(c->operator_name, sizeof(c->operator_name), "%s", name);
		}
	}
	if (c->registered != was_registered || c->bars != was_bars || c->sim != was_sim) {
		printf("shannon: 6: SIM %u, the status bar's: registered %d, %d bars, %d dBm, radio %d, \"%s\" (%s), SIM state %x\n",
		    slot + 1, c->registered, c->bars, c->dbm, c->radio, c->operator_name, c->plmn, c->sim);
	}
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, cellular_dial, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_dial, "A",
    "write \"SLOT:NUMBER\" (slot 1 or 2): the modem dials it");
SYSCTL_PROC(_kern_hakios, OID_AUTO, cellular_hangup, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 2, sysctl_call_command, "I",
    "write the SIM's slot: the call released");
SYSCTL_PROC(_kern_hakios, OID_AUTO, cellular_answer, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 3, sysctl_call_command, "I",
    "write the SIM's slot: the incoming call answered");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_call, CTLFLAG_RD | CTLFLAG_LOCKED, &call_state, 0,
    "the call: 0 none, 1 dialing, 2 ringing, 3 active, 4 ended");
SYSCTL_PROC(_kern_hakios, OID_AUTO, cellular_sms, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_sms, "A",
    "write \"SLOT:HEX\" (an SMS-SUBMIT TPDU): the modem sends it");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_sms_sent, CTLFLAG_RD | CTLFLAG_LOCKED, &sms_sent, 0, "SMS the network took");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_sms_failed, CTLFLAG_RD | CTLFLAG_LOCKED, &sms_failed, 0, "SMS refused");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_call_slot, CTLFLAG_RD | CTLFLAG_LOCKED, &call_slot, 0, "the call's SIM (1, 2)");

static void
cellular_clear(void)
{
	cellular_up = 0;
	for (int k = 0; k < 2; k++) {
		cells[k].registered = cells[k].bars = cells[k].dbm = cells[k].radio = 0;
	}
}
#else

static void
cellular_from(__unused uint32_t slot, __unused uint8_t main_cmd, __unused uint8_t sub_cmd, __unused const volatile uint8_t *d,
    __unused uint32_t n)
{
}

static void
cellular_clear(void)
{
}
#endif
static uint8_t fmt_seq;

#define SBD_ID_IPC0             1
#define SBD_ID_IPC1             2
#define SBD_ID_RFS              3

/* one frame into a channel's UL ring (sbd_pio_tx), then the doorbell (send_ipc_irq(mask2int(MASK_SEND_DATA))) */
static bool
sbd_send(uint32_t id, const uint8_t *frame, uint32_t length)
{
	const struct sbd_chan *c = &sbd_chans[id];
	uint16_t wp = ipc_word16(sbd_wp(0, id)), rp = ipc_word16(sbd_rp(0, id));

	for (uint32_t waited = 0; wp < c->len[0] && rp < c->len[0] && (uint16_t)((wp + 1) % c->len[0]) == rp && waited < 200;
	    waited++) {
		delay(1000);            /* the ring full: the CP takes its slots (a big NV read is many of them) */
		rp = ipc_word16(sbd_rp(0, id));
	}
	if (wp >= c->len[0] || rp >= c->len[0] || (uint16_t)((wp + 1) % c->len[0]) == rp || length > c->size[0]) {
		printf("shannon: 6: %s: no UL slot for %u bytes (wp %u rp %u)\n", c->name, length, wp, rp);
		return false;
	}
	uint32_t off = ipc_word(sbd_rbs[id][0].addr_v + 4 * wp);
	for (uint32_t k = 0; k < length; k++) {
		cp_ipc[off + k] = frame[k];
	}
	ipc_set(sbd_rbs[id][0].size_v + 4 * wp, length);
	__asm__ volatile ("dsb sy" ::: "memory");
	ipc_set16(sbd_wp(0, id), (uint16_t)((wp + 1) % c->len[0]));
	__asm__ volatile ("dsb sy" ::: "memory");
	ap2cp_msg(MASK_INT_VALID | MASK_SEND_DATA);
	return true;
}

/* a Samsung IPC message on umts_ipc0: SIPC5 {f8, eb, length}, then {length, mseq, aseq, main, sub, type}, then data */
static void
fmt_send_to(uint32_t slot, uint8_t main_cmd, uint8_t sub_cmd, uint8_t type, const uint8_t *data, uint32_t n)
{
	uint8_t f[220];
	uint32_t ipc_len = 7 + n, len = 4 + ipc_len;

	if (len > sizeof(f)) {
		return;
	}
	f[0] = SIPC5_START;
	f[1] = slot ? 0xec : 0xeb;
	f[2] = (uint8_t)len;
	f[3] = (uint8_t)(len >> 8);
	f[4] = (uint8_t)ipc_len;
	f[5] = (uint8_t)(ipc_len >> 8);
	f[6] = ++fmt_seq;
	f[7] = 0;
	f[8] = main_cmd;
	f[9] = sub_cmd;
	f[10] = type;
	for (uint32_t k = 0; k < n; k++) {
		f[11 + k] = data[k];
	}
	if (sbd_send(slot ? SBD_ID_IPC1 : SBD_ID_IPC0, f, len)) {
		printf("shannon: 6: -> SIM %u IPC %02x%02x type %u (seq %u, %u bytes of data)\n", slot + 1, main_cmd, sub_cmd, type,
		    fmt_seq, n);
	}
}

static void
fmt_send(uint8_t main_cmd, uint8_t sub_cmd, uint8_t type, const uint8_t *data, uint32_t n)
{
	fmt_send_to(0, main_cmd, sub_cmd, type, data, n);
}

static void
hex_of(char *out, const volatile uint8_t *p, uint32_t n)
{
	for (uint32_t k = 0; k < n; k++) {
		snprintf(out + 3 * k, 4, " %02x", p[k]);
	}
	out[3 * n] = 0;
}

/* ---- RFS: libsec-ril's Nv::ProcessRfsPacket, but nothing is ever written to efs ---- */

static const char *const rfs_names[] = { "?", "NV_READ_ITEM", "NV_WRITE_ITEM", "READ_FILE", "WRITE_FILE", "LSEEK_FILE",
	"CLOSE_FILE", "PUT_FILE", "GET_FILE", "RENAME_FILE", "GET_FILE_INFO", "UNLINK_FILE", "MAKE_DIR", "REMOVE_DIR",
	"OPEN_DIR", "READ_DIR", "CLOSE_DIR", "OPEN_FILE", "FTRUNCATE_FILE", "GET_HANDLE_INFO", "CREATE_FILE",
	"NV_WRITE_ALL_ITEM", "NV_BUFFER_MESSAGE", "NV_RESTORE" };

static uint8_t rfs_head[64];            /* the first bytes of the RFS message being gathered */
static uint32_t rfs_have, rfs_total, rfs_count;

static inline uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/*
 * a reply into umts_rfs0's UL ring: its head, then a body, cut into frames of up to 0x7fc bytes each with its SIPC5
 * header (the way the CP sends its own big ones)
 */
static void
rfs_reply(const uint8_t *head, uint32_t head_n, const uint8_t *body, uint32_t body_n)
{
	static uint8_t f[0x800];
	uint32_t total = head_n + body_n, done = 0;

	while (done < total) {
		uint32_t n = total - done < 0x7fc ? total - done : 0x7fc;

		for (uint32_t k = 0; k < n; k++) {
			uint32_t at = done + k;
			f[4 + k] = at < head_n ? head[at] : body[at - head_n];
		}
		f[0] = SIPC5_START;
		f[1] = 0xf5;
		f[2] = (uint8_t)(n + 4);
		f[3] = (uint8_t)((n + 4) >> 8);
		if (!sbd_send(SBD_ID_RFS, f, n + 4)) {
			return;
		}
		done += n;
	}
}

static void
rfs_done(void)
{
	static uint8_t r[16];
	uint8_t cmd = rfs_head[4], id = rfs_head[5];
	const char *name = cmd < sizeof(rfs_names) / sizeof(rfs_names[0]) ? rfs_names[cmd] : "?";
	char path[48] = "";

	rfs_count++;
	if (cmd == 1 || cmd == 2) {
		uint32_t offset = le32(rfs_head + 6), size = le32(rfs_head + 10);
		uint32_t give = 0;

		if (cmd == 1 && nv_data != NULL && offset < nv_size) {
			give = size;
			if (give > nv_size - offset) {
				give = (uint32_t)(nv_size - offset);
			}
		}
		put32(r, 15 + (cmd == 1 ? give : 0));
		r[4] = cmd;
		r[5] = id;
		r[6] = 1;                                       /* confirm */
		put32(r + 7, offset);
		put32(r + 11, cmd == 1 ? give : size);
		rfs_reply(r, 15, cmd == 1 ? nv_data + offset : NULL, cmd == 1 ? give : 0);
		if (lines_left > 0) {
			lines_left--;
			printf("shannon: 6: RFS #%u %s offset %x size %x: %s\n", rfs_count, name, offset, size,
			    cmd == 1 ? "given from nv_data.bin" : "confirmed, NOT written (efs stays as it is)");
		}
		return;
	}
	/* file and directory requests: {u32 name length, name} for most; the answer {ret -1, errno ENOENT} */
	if (rfs_have >= 10) {
		uint32_t l = le32(rfs_head + 6), k;

		for (k = 0; k < l && k < sizeof(path) - 1 && 10 + k < rfs_have && 10 + k < sizeof(rfs_head); k++) {
			char ch = (char)rfs_head[10 + k];
			path[k] = (ch >= 0x20 && ch < 0x7f) ? ch : '.';
		}
		path[k] = 0;
	}
	put32(r, 14);
	r[4] = cmd;
	r[5] = id;
	put32(r + 6, (uint32_t)-1);
	put32(r + 10, 2);                                       /* ENOENT */
	rfs_reply(r, 14, NULL, 0);
	if (lines_left > 0) {
		lines_left--;
		printf("shannon: 6: RFS #%u %s (%u bytes) \"%s\": answered ENOENT\n", rfs_count, name, rfs_total, path);
	}
}

/* the bytes of RFS messages, frame by frame: the first frame's RFS header says the message's length */
static void
rfs_bytes(const volatile uint8_t *p, uint32_t n)
{
	while (n > 0) {
		if (rfs_total == 0) {
			if (n < 6) {
				return;
			}
			rfs_total = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
			rfs_have = 0;
			if (rfs_total < 6 || rfs_total > (8u << 20)) {
				rfs_total = 0;
				return;
			}
		}
		uint32_t take = rfs_total - rfs_have < n ? rfs_total - rfs_have : n;
		for (uint32_t k = 0; k < take; k++) {
			if (rfs_have + k < sizeof(rfs_head)) {
				rfs_head[rfs_have + k] = p[k];
			}
		}
		rfs_have += take;
		p += take;
		n -= take;
		if (rfs_have == rfs_total) {
			rfs_done();
			rfs_total = 0;
		}
	}
}

/* one SIPC5 frame from a DL slot */
static void
frame_in(uint32_t i, const volatile uint8_t *f, uint32_t len, uint32_t ms)
{
	const struct sbd_chan *c = &sbd_chans[i];
	char hex[3 * 40 + 1];

	frames_seen++;
	if (i == SBD_ID_RFS) {
		rfs_bytes(f + 4, len - 4);
		return;
	}
	if ((c->ch == 0xeb || c->ch == 0xec) && len >= 11) {
		cellular_from(c->ch == 0xec ? 1 : 0, f[8], f[9], f + 11, len - 11);
		if (f[8] == 0x0b && f[9] == 0x0d && len > 13) {
			/* the CP's own call-failure report (JSON text, "JVER":"SSB2" ...): said whole, numbers in it are cells' */
			char text[300];
			uint32_t k, n = len - 13 < sizeof(text) - 1 ? len - 13 : sizeof(text) - 1;

			for (k = 0; k < n; k++) {
				uint8_t ch = f[13 + k];

				text[k] = ch >= 0x20 && ch < 0x7f ? (char)ch : '.';
			}
			text[k] = 0;
			printf("shannon: 6: %sthe CP's call report: %s\n", c->ch == 0xec ? "SIM 2 " : "", text);
		}
	}
	if (lines_left == 0) {
		return;
	}
	lines_left--;
	if ((c->ch == 0xeb || c->ch == 0xec) && len >= 11) {
		uint32_t n = len - 11 < 40 ? len - 11 : 40;

		if ((f[8] == 0x0a && (f[9] == 0x02 || f[9] == 0x03)) || f[8] == 0x02 || f[8] == 0x04) {	/* + calls, SMS: numbers */
			n = 0;          /* the IMSI, the IMEI and the like: their bytes never go to the log */
			if (f[8] == 0x04 && f[9] == 0x01 && f[10] == 0x02) {
				n = len - 11 < 4 ? len - 11 : 4;        /* IPC_SMS_SEND_MSG's answer: its result, no number */
			}
		}
		char text[41];

		hex_of(hex, f + 11, n);
		for (uint32_t k = 0; k < n; k++) {
			text[k] = (f[11 + k] >= 0x20 && f[11 + k] < 0x7f) ? (char)f[11 + k] : '.';
		}
		text[n] = 0;
		printf("shannon: 6: <- %sIPC %02x%02x type %u seq %u ack %u, at %u ms, %u bytes:%s |%s|\n", c->ch == 0xec ? "SIM 2 " : "",
		    f[8], f[9], f[10], f[6],
		    f[7], ms, len - 11, hex, text);
		if (f[8] == 0x0d && len - 11 > n) {
			/* the data bearers (IPC_GPRS_*): every byte, for their layout (addresses, no subscriber identity) */
			for (uint32_t at = n; at < len - 11; at += 32) {
				uint32_t m = len - 11 - at < 32 ? len - 11 - at : 32;

				hex_of(hex, f + 11 + at, m);
				printf("shannon: 6:    IPC %02x%02x +%u:%s\n", f[8], f[9], at, hex);
			}
		}
		return;
	}
	uint32_t n = len < 40 ? len : 40;
	hex_of(hex, f, n);
	printf("shannon: 6: <- %s (ch %02x) at %u ms, %u bytes:%s\n", c->name, c->ch, ms, len, hex);
}

/* every DL ring the CP wrote: each slot holds one or more SIPC5 frames (size_v's low 16 bits: the slot's bytes) */
static void
sbd_drain(uint32_t ms)
{
	for (uint32_t i = 0; i < SBD_CHANNELS - 1; i++) {          /* (not multipdp: its DL is zerocopy, the AP's to fill) */
		const struct sbd_chan *c = &sbd_chans[i];
		uint16_t rp = ipc_word16(sbd_rp(1, i)), wp = ipc_word16(sbd_wp(1, i));

		while (rp != wp && rp < c->len[1] && wp < c->len[1]) {
			uint32_t off = ipc_word(sbd_rbs[i][1].addr_v + 4 * rp);
			uint32_t bytes = ipc_word(sbd_rbs[i][1].size_v + 4 * rp) & 0xffff, at = 0;

			if (bytes > c->size[1]) {
				bytes = c->size[1];
			}
			while (at + 4 <= bytes && off + at + 4 <= CP_IPC_BYTES) {
				const volatile uint8_t *f = cp_ipc + off + at;
				uint32_t len = (uint32_t)f[2] | (uint32_t)f[3] << 8;

				if ((f[0] & 0xf8) != SIPC5_START || len < 4 || at + len > bytes) {
					break;
				}
				frame_in(i, f, len, ms);
				at += (f[0] & SIPC5_PADDING) ? (len + 3) & ~3u : len;
			}
			rp = (uint16_t)((rp + 1) % c->len[1]);
		}
		ipc_set16(sbd_rp(1, i), rp);
	}
}

/* what RIL asks first: the modem's version, the SIM's state, the network, the signal (not the IMSI: not for the log) */
/* a call command userland asked for (kern.hakios.cellular_dial, _hangup, _answer), from the link's thread */
static void
call_send(void)
{
#ifndef HAKIOS_MODEM
	int command = call_command;

	if (sms_out != sms_in) {
		uint32_t q = sms_out % SMS_QUEUE, n = sms_len[q];
		uint8_t data[5 + 176];

		data[0] = 0x02;                 /* outgoing */
		data[1] = 0x01;                 /* single */
		data[2] = 0x02;                 /* the domain (ConvertDomainToIPC 0) */
		data[3] = (uint8_t)(1 + n);     /* the SMSC's length byte and the TPDU */
		data[4] = 0x00;                 /* the SMSC: the SIM's own */
		memcpy(data + 5, sms_tpdu[q], n);
		fmt_send_to(sms_slot[q], 0x04, 0x01, 0x01, data, 5 + n);
		printf("shannon: 6: SIM %u: an SMS out (%u bytes)\n", sms_slot[q] + 1, n);
		sms_out++;
		return;                         /* (one a turn of the link's loop) */
	}
	if (command == 0) {
		return;
	}
	call_command = 0;
	if (command == 1) {
		uint8_t data[92];
		const char *number = call_number;
		uint32_t len;

		memset(data, 0, sizeof(data));
		data[0] = 0x00;
		data[1] = 0x01;                 /* voice */
		data[2] = 0x00;                 /* CLIR: the network's default */
		data[4] = number[0] == '+' ? 0x11 : 0x21;
		if (number[0] == '+') {
			number++;
		}
		for (len = 0; number[len] && len < 82; len++) {
			data[5 + len] = (uint8_t)number[len];
		}
		data[3] = (uint8_t)len;
		fmt_send_to((uint32_t)call_command_slot, 0x02, 0x01, 0x01, data, sizeof(data));
		call_state = 1;
		call_slot = call_command_slot + 1;
		printf("shannon: 6: SIM %d: dialing (%u digits)\n", call_command_slot + 1, len);
	} else if (command == 2) {
		fmt_send_to((uint32_t)call_command_slot, 0x02, 0x03, 0x01, NULL, 0);
		call_state = 4;
		printf("shannon: 6: SIM %d: the call released\n", call_command_slot + 1);
	} else if (command == 3) {
		fmt_send_to((uint32_t)call_command_slot, 0x02, 0x04, 0x01, NULL, 0);
		printf("shannon: 6: SIM %d: the call answered\n", call_command_slot + 1);
	}
#endif
}

static void
fmt_questions(void)
{
	static const uint8_t imei_type[1] = { 0x01 };
	static const uint8_t ff[1] = { 0xff }, regist_cs[2] = { 0xff, 0x02 }, regist_ps[2] = { 0xff, 0x03 };

	fmt_send(0x0a, 0x01, 0x02, ff, 1);              /* IPC_MISC_ME_VERSION GET */
	fmt_send(0x0a, 0x03, 0x02, imei_type, 1);       /* IPC_MISC_ME_SN GET, the IMEI (the answer is not logged) */
	fmt_send(0x0d, 0x04, 0x02, NULL, 0);            /* IPC_GPRS_PDP_CONTEXT GET: the data bearers LTE's attach made (mobile data, VoLTE's base) */
	if (sim_count >= 2) {
		fmt_send_to(1, 0x0a, 0x03, 0x02, imei_type, 1);         /* the second slot's own */
	}
	for (uint32_t slot = 0; slot < (uint32_t)sim_count && slot < 2; slot++) {
		fmt_send_to(slot, 0x05, 0x01, 0x02, NULL, 0);            /* IPC_SEC_PIN_STATUS GET */
		fmt_send_to(slot, 0x08, 0x05, 0x02, regist_cs, 2);       /* IPC_NET_REGIST GET (CS) */
		fmt_send_to(slot, 0x08, 0x05, 0x02, regist_ps, 2);       /* IPC_NET_REGIST GET (PS) */
		fmt_send_to(slot, 0x08, 0x03, 0x02, NULL, 0);            /* IPC_NET_CURRENT_PLMN GET */
		fmt_send_to(slot, 0x07, 0x06, 0x02, NULL, 0);            /* IPC_DISP_RSSI_INFO GET */
	}
}

static bool
step_link(void)
{
	uint32_t ms, phone_starts = 0, messages = 0;
	bool init_end = false;

	if (!sbd_init()) {
		return false;
	}
	ap2cp_msg(MSG_VALID | MSG_CMD | CMD_PIF_INIT_DONE);
	printf("shannon: 6: PIF_INIT_DONE -> the CP\n");
	uint32_t asked_at = 0;

	for (ms = 0; !stopped && (link_s == 0 || ms < link_s * 1000); ms += 5) {
		uint32_t pending = rd(mbox, MBOX_INTSR0) & (1u << (16 + IRQ_CP2AP_MSG));

		if (pending != 0) {
			uint32_t msg = mbox_get(MBX_CP2AP_MSG);
			bool cmd = (msg & (MSG_VALID | MSG_CMD)) == (MSG_VALID | MSG_CMD);

			wr(mbox, MBOX_INTCR0, pending);
			if (messages++ < 40) {
				printf("shannon: 6: at %u ms, from the CP: %04x%s%s\n", ms, msg, cmd ? " = " : "",
				    cmd ? cmd_name(msg & 0x3f) : (msg & MSG_VALID ? " (data)" : ""));
			}
			if (cmd && (msg & 0x3f) == CMD_PHONE_START) {
				phone_starts++;
				if (!init_end) {
					/* cmd_phone_start_handler: shmem_reset_ipc_link, then (RIL "ready") INIT_END */
					ipc_set(4, 0);
					ipc_set(0, 0);
					for (uint32_t off = 8; off < 0x28; off += 4) {
						ipc_set(off, 0);
					}
					ipc_set(0, MEM_IPC_MAGIC);
					ipc_set(4, 1);
					clock_table_write();
					etdac_write();
					__asm__ volatile ("dsb sy" ::: "memory");
					ap2cp_msg(MSG_VALID | MSG_CMD | CMD_INIT_END);
					init_end = true;
#ifndef HAKIOS_MODEM
					cellular_up = 1;
#endif
					printf("shannon: 6: at %u ms: PHONE_START; the IPC link up (magic %x access %x), INIT_END -> the CP\n",
					    ms, ipc_word(0), ipc_word(4));
				}
			}
			if (cmd && ((msg & 0x3f) == 0x09 || (msg & 0x3f) == 0x07)) {
				printf("shannon: 6: at %u ms: the CP crashed (%s)\n", ms, cmd_name(msg & 0x3f));
				break;
			}
		}
		if (init_end) {
			sbd_drain(ms);
			if (asked_at == 0 && ms >= 3000) {
				asked_at = ms;
				fmt_questions();
			} else if (asked_at != 0 && ms - asked_at == 20000) {
				fmt_questions();        /* once more, after the SIM has had its time */
			}
			call_send();
		}
		delay(5000);
	}
	printf("shannon: 6: after %u ms: %u messages, %u PHONE_START, %s, %u frames and %u RFS requests from the CP; its "
	    "status word %08x, "
	    "words 5-7 %08x %08x %08x\n", ms, messages, phone_starts, init_end ? "INIT_END sent" : "no INIT_END",
	    frames_seen, rfs_count, mbox_get(MBX_CP_STATUS), mbox_get(5), mbox_get(6), mbox_get(7));
	return init_end;
}

/* ---- the CP back into reset (s5000ap_off) -------------------------------------------------------------------------- */

static void
cp_off(const char *why, bool may_sleep)
{
	if (!started || stopped || pmu == NULL || mbox == NULL) {
		return;
	}
	stopped = true;
	cellular_clear();
	wr(mbox, MBOX_INTGR1, 1u << INT_AP2CP_WAKEUP);
	if (may_sleep) {
		delay(10000);
	}
	wr(pmu, PMU_CP_OUT, rd(pmu, PMU_CP_OUT) | (1u << 16));       /* cal_cp_enable_dump_pc_no_pg */
	wr(pmu, PMU_CP_CONFIGURATION, rd(pmu, PMU_CP_CONFIGURATION) & ~1u);
	bool down = pmu_wait(PMU_CP_STATUS, 1, 0, 100);
	if (may_sleep) {        /* (not from the loader's way back: interrupts off there, and printf panics -- b1v093) */
		printf("shannon: the CP back into reset (%s): CP_STATUS %08x%s\n", why, rd(pmu, PMU_CP_STATUS),
		    down ? "" : " (still up after 100 ms)");
	}
}

static void
shannon_thread(__unused void *arg, __unused wait_result_t wr_)
{
	uint32_t rev = 0;

	if (steps >= 1 && step_look(&rev) && steps >= 2 && step_read() && steps >= 3 && step_load() && steps >= 4 &&
	    step_start(rev) && steps >= 5 && step_wait() && steps >= 6) {
		step_link();
	}
	if (!keep) {
		cp_off("the steps are over", true);
	}
	printf("shannon: done (s10_cp=%u)\n", steps);
	thread_terminate(current_thread());
}

void
hakios_shannon_init(void)
{
	char platform[32] = "";
	uint32_t on = 6;
	thread_t thread;

	if (!PE_parse_boot_arg_str("loader_platform", platform, sizeof(platform)) || strcmp(platform, "beyond1lte") != 0) {
		return;
	}
	PE_parse_boot_argn("s10_cp", &on, sizeof(on));
	if (on == 0) {
		return;
	}
	steps = on > 6 ? 6 : on;
	PE_parse_boot_argn("s10_cp_link", &link_s, sizeof(link_s));
	PE_parse_boot_argn("s10_cp_wait", &wait_s, sizeof(wait_s));
	PE_parse_boot_argn("s10_cp_keep", &keep, sizeof(keep));
	if (kernel_thread_start(shannon_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

void
hakios_shannon_stop(void)
{
	cp_off("the run's end", true);
}

void
hakios_shannon_quiesce(void)
{
	cp_off("on the way back to the loader", false);
}
