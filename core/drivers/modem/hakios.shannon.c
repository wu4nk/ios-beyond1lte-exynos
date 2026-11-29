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
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/ioccom.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/systm.h>
#include <sys/hakios.input.h>
#include <sys/hakios.physmap.h>
#include <kern/locks.h>
#include <net/bpf.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <sys/kpi_mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>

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
/*
 * ZMC, the zerocopy pool: Samsung's device tree reserved-memory modem_spare, 0xD0000000 + 0x1600000 (the loader keeps
 * it from XNU), the CP's 0x50000000 on. The S10's kernel has CONFIG_CP_PKTPROC and CONFIG_CP_LINEAR_WA: pktproc's
 * descriptors (1 MB) and data (16 MB) first, then the SBD zerocopy buffers, ZMB, 5 MB at 0xD1100000 (the CP's
 * 0x51100000). The multipdp ring's DL slots each hold a u64 offset that the CP adds to the IPC region's own address
 * (its 0x4B200000): data - ZMB + 0x5F00000 (sl->shmem_size: IPC 0x500000 + the linear gap 0x4900000 + pktproc 0x1100000).
 * b1v130-b1v132 gave offsets past 0x500000 and the CP wrote the packets into the VSS parameters at 0xFB700000.
 */
#define ZMC_PA                  0xD0000000ULL
#define ZMC_MAP_BYTES           0x01600000ULL
#define ZMB_IN_ZMC              0x01100000ULL   /* past pktproc's descriptors and data */
#define ZMB_BYTES               0x00500000ULL
#define ZMB_OFFSET_BASE         0x05F00000ULL   /* the offset of ZMB's first byte, as the CP counts */
#define ZMC_CELL                2560u           /* MIF_BUFF_DEFAULT_CELL_SIZE */
#define ZMC_HEADROOM            128u            /* NET_HEADROOM: the data from there in each cell */
#define PDP_CH_FIRST            10              /* SIPC_CH_ID_PDP_0 */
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
#define SBD_ID_MPDP_HI          8               /* multipdp_hiprio: DL in its own buffers */
#define SBD_ID_MPDP             9               /* multipdp: DL zerocopy (ZMC) */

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

static volatile uint8_t *zmc;

/*
 * pktproc (b1v167), link_rx_pktproc.c: the CP's packet processor, a bus master of its own ("CP_ PktProc", itmon),
 * writes the bearers' DL packets into a descriptor ring the AP lays out at the start of ZMC (setup_pktproc, at
 * INIT_START, before init_sbd_link): a global descriptor {desc_base, num_of_desc, data_base, fore_ptr, rear_ptr}, the
 * 24-byte descriptors from +0x100, the data from +0x100000 (16 MB), all in the CP's 0x50000000 view. The CP moves
 * fore_ptr, the AP rear_ptr; ipc_rx_func drains it before SBD on every interrupt. b1v133-b1v166 never set it up: in
 * all their runs ICMP alone ever came down (proto 1, by SBD), not one UDP or TCP packet -- no DNS answer, no SYN-ACK
 * or RST, no SIP -- while Samsung's Android registered at the very P-CSCF (10.196.172.1) b1v141 sent to.
 */
#define PKTPROC_CP_MASK         0x50000000U
#define PKTPROC_DESC_OFF        0x00000100U
#define PKTPROC_DATA_OFF        0x00100000U
#define PKTPROC_DATA_BYTES      0x01000000U
#define PKTPROC_DESCS           8192u
#define PKTPROC_DESC_BYTES      24u
static bool pktproc_on;
static uint32_t pktproc_seen, pktproc_bad;

/*
 * The AKA challenge (b1v167): any SIP answer stops the REGISTER resends; a 401's nonce (base64 RAND || AUTN, RFC 3310)
 * goes to the ISIM by IPC_SEC 0509 GET {auth type, 16, RAND, 16, AUTN} (libsec-ril IpcTxDoUiccAuth; auth type 0 =
 * "IMS", UiccAuth::UpdateAuthTypeByAid). Only lengths are said: RES, CK and IK are the subscriber's keys.
 */
static bool ims_challenged, ims_have_chal, ims_auth_sent;

/*
 * Stage 4 (b1v173): b1v172's first REGISTER with the ISIM's own IMPI and domain got "401 Unauthorized - Challenging
 * the UE" with Security-Server (ESP transport, hmac-sha-1-96, ealg=null) and the ISIM answered the AKA (0509: 00 00 08).
 * The second REGISTER: Digest AKAv1-MD5 (RFC 3310: the RES as the password), sent inside the IPsec SA the 401 set up
 * (TS 33.203: from our port-c to the P-CSCF's port-s, SPI its spi-s; the integrity key IK with 32 zero bits). MD5 and
 * SHA-1 are our own: libkern's go through corecrypto's registration.
 */
#define IMS_SPI_C       0x48610001u
#define IMS_SPI_S       0x48610002u
#define IMS_PORT_C      5062u
#define IMS_PORT_S      5064u
#define IMS_RTP_PORT    50010u
static uint32_t ims_rtp_in, ims_rtp_out, ims_rtp_in_bytes;
/*
 * b1v185: per call, the far end's RTP sequence's gaps (lost before the phone: the network) and, with s10_vdump=N
 * (the self test: 400), the first N payloads each way in the log, to be decoded on the host: what the far end hears
 */
static uint32_t ims_rtp_gaps, ims_rtp_seq, vdump_max = ~0u, vdump_down, vdump_up;
static bool ims_rtp_seq_have;

static uint32_t
vdump_limit(void)
{
	if (vdump_max == ~0u) {
		char t[24];

		vdump_max = PE_parse_boot_arg_str("s10_vt", t, sizeof(t)) ? 400 : 0;
		PE_parse_boot_argn("s10_vdump", &vdump_max, sizeof(vdump_max));
	}
	return vdump_max;
}

static void
vdump(const char *way, uint32_t n, uint32_t pt, uint32_t seq, const volatile uint8_t *p, uint32_t len)
{
	char hx[2 * 64 + 1];
	uint32_t k = 0;

	for (uint32_t i = 0; i < len && k + 2 < sizeof(hx); i++, k += 2) {
		snprintf(hx + k, 3, "%02x", p[i]);
	}
	hx[k] = 0;
	printf("shannon: 6: ims: voice %s %u pt %u seq %u %s\n", way, n, pt, seq, hx);
}      /* a VoLTE call's media (b1v178) */

/*
 * /dev/hakios-voice (b1v181): a VoLTE call's voice, for the audio plug-in (userland/src/voice_call.h), which decodes and
 * encodes it. ioctl HAKIOS_VOICE_GET_CALL: the call; read(): the far end's RTP payloads as records {u16 length, u16
 * sequence, payload}, as many whole ones as fit, never waiting; write(): one payload of ours (20 ms), sent in its turn
 * by ims_rtp_tick (NO_DATA when there is none). One reader, one writer: the rings need no lock.
 */
struct hakios_voice_call {
	uint32_t active, wide, octet, mode, generation, pt;
};
#define HAKIOS_VOICE_GET_CALL   _IOR('v', 1, struct hakios_voice_call)
struct hakios_voice_log {
	char text[160];
};
#define HAKIOS_VOICE_LOG        _IOW('v', 2, struct hakios_voice_log)     /* b1v183: the plug-in's lines, said here */
#define VOICE_DOWN_RING         2048    /* bytes, about 1 s of AMR-WB; a power of two */
#define VOICE_UP_SLOTS          8
#define VOICE_UP_MOST           4       /* 80 ms of ours waiting at most: more and what comes is dropped */

static struct hakios_voice_call voice_call;
static uint8_t *voice_down;
static volatile uint32_t voice_down_w, voice_down_r;
static uint8_t voice_up[VOICE_UP_SLOTS][64], voice_up_len[VOICE_UP_SLOTS];
static volatile uint32_t voice_up_w, voice_up_r;
static uint32_t voice_down_lost, voice_up_lost, voice_up_got, voice_opened;

/* the far end's payload (from pdp_packet): kept if the reader has room for it */
static void
voice_down_put(const volatile uint8_t *payload, uint32_t len, uint32_t seq)
{
	uint32_t w = voice_down_w, r = __atomic_load_n(&voice_down_r, __ATOMIC_ACQUIRE);

	if (voice_down == NULL || !voice_call.active || len > 1024) {
		return;
	}
	if (VOICE_DOWN_RING - (w - r) < len + 4) {
		voice_down_lost++;
		return;
	}
	uint8_t head[4] = { (uint8_t)len, (uint8_t)(len >> 8), (uint8_t)seq, (uint8_t)(seq >> 8) };

	for (uint32_t i = 0; i < 4; i++) {
		voice_down[(w + i) % VOICE_DOWN_RING] = head[i];
	}
	for (uint32_t i = 0; i < len; i++) {
		voice_down[(w + 4 + i) % VOICE_DOWN_RING] = payload[i];
	}
	__atomic_store_n(&voice_down_w, w + 4 + len, __ATOMIC_RELEASE);
}

/* ours, for ims_rtp_tick: its length, 0 if none waits */
static uint32_t
voice_up_take(uint8_t *out)
{
	uint32_t r = voice_up_r, w = __atomic_load_n(&voice_up_w, __ATOMIC_ACQUIRE), n;

	if (r == w) {
		return 0;
	}
	n = voice_up_len[r % VOICE_UP_SLOTS];
	memcpy(out, voice_up[r % VOICE_UP_SLOTS], n);
	__atomic_store_n(&voice_up_r, r + 1, __ATOMIC_RELEASE);
	return n;
}

static int
voice_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint8_t buf[2048];
	uint32_t r = voice_down_r, w = __atomic_load_n(&voice_down_w, __ATOMIC_ACQUIRE), k = 0;
	user_ssize_t room = uio_resid(uio);

	if (voice_down == NULL) {
		return 0;
	}
	while (w - r >= 4) {
		uint32_t len = voice_down[r % VOICE_DOWN_RING] | (uint32_t)voice_down[(r + 1) % VOICE_DOWN_RING] << 8;

		if (k + 4 + len > sizeof(buf) || (user_ssize_t)(k + 4 + len) > room) {
			break;
		}
		for (uint32_t i = 0; i < 4 + len; i++) {
			buf[k + i] = voice_down[(r + i) % VOICE_DOWN_RING];
		}
		k += 4 + len;
		r += 4 + len;
	}
	__atomic_store_n(&voice_down_r, r, __ATOMIC_RELEASE);
	return k > 0 ? uiomove((caddr_t)buf, (int)k, uio) : 0;
}

static int
voice_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t w = voice_up_w, r = __atomic_load_n(&voice_up_r, __ATOMIC_ACQUIRE);
	user_ssize_t n = uio_resid(uio);
	int error;

	if (n <= 0 || n > 64) {
		return EINVAL;
	}
	if (w - r >= VOICE_UP_MOST) {
		uint8_t sink[64];

		voice_up_lost++;
		return uiomove((caddr_t)sink, (int)n, uio);
	}
	error = uiomove((caddr_t)voice_up[w % VOICE_UP_SLOTS], (int)n, uio);
	if (error == 0) {
		voice_up_len[w % VOICE_UP_SLOTS] = (uint8_t)n;
		voice_up_got++;
		__atomic_store_n(&voice_up_w, w + 1, __ATOMIC_RELEASE);
	}
	return error;
}

static int
voice_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	if (cmd == HAKIOS_VOICE_LOG) {
		struct hakios_voice_log *l = (struct hakios_voice_log *)(void *)data;

		l->text[sizeof(l->text) - 1] = 0;
		printf("%s\n", l->text);
		return 0;
	}
	if (cmd != HAKIOS_VOICE_GET_CALL) {
		return ENOTTY;
	}
	memcpy(data, &voice_call, sizeof(voice_call));
	return 0;
}

static int
voice_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (voice_opened++ == 0) {
		printf("shannon: 6: ims: /dev/hakios-voice opened (the audio plug-in has the call's voice)\n");
	}
	return 0;
}

static int
voice_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw voice_cdevsw = {
	.d_open = voice_open, .d_close = voice_close, .d_read = voice_read, .d_write = voice_write,
	.d_ioctl = voice_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
voice_make(void)
{
	int major;

	voice_down = kalloc_data(VOICE_DOWN_RING, Z_WAITOK | Z_ZERO);
	major = cdevsw_add(-1, &voice_cdevsw);
	if (voice_down == NULL || major < 0 ||
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-voice") == NULL) {
		printf("shannon: /dev/hakios-voice cannot be made\n");
	}
}

/* a call's voice begins, changes its codec, or ends: the plug-in sees a new generation */
static void
voice_set(bool active, bool wide, bool octet, uint32_t mode, uint32_t pt)
{
	voice_call.active = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	/* (what waits from before is the reader's to drop: it reads it under the old generation) */
	voice_up_r = voice_up_w;
	voice_call.wide = wide;
	voice_call.octet = octet;
	voice_call.mode = mode;
	voice_call.pt = pt;
	voice_call.generation++;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	voice_call.active = active;
}
static char ims_realm[96], ims_nonce_s[160], ims_opaque[96], ims_qop[24], ims_secsrv[320];
static uint32_t ims_srv_spic, ims_srv_spis, ims_srv_portc, ims_srv_ports, ims_res_len, ims_esp_seq, ims_esp_in, ims_esp_bad;
static uint8_t ims_chal_ip[4], ims_res[16], ims_ck[16], ims_ik[16];
static bool ims_aka_ok, ims_registered;
static uint32_t ims_auth_regs, ims_auth_at, ims_reg_cseq, ims_restarts;
static char ims_reg_callid[80], ims_reg_ftag[40];      /* the challenged REGISTER's (b1v175: its Call-ID again) */

struct md5c { uint32_t h[4]; uint64_t n; uint8_t b[64]; };
static uint32_t rol32(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }

static void
md5_block(struct md5c *c, const uint8_t *p)
{
	static const uint32_t K[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
		0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
		0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
		0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
		0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
		0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
	static const uint8_t R[64] = { 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20,
		5, 9, 14, 20, 5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15,
		21, 6, 10, 15, 21, 6, 10, 15, 21 };
	uint32_t m[16], a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];

	for (int i = 0; i < 16; i++) {
		m[i] = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 | (uint32_t)p[4 * i + 2] << 16 | (uint32_t)p[4 * i + 3] << 24;
	}
	for (int i = 0; i < 64; i++) {
		uint32_t f, g;

		if (i < 16) {
			f = (b & cc) | (~b & d);
			g = (uint32_t)i;
		} else if (i < 32) {
			f = (d & b) | (~d & cc);
			g = (uint32_t)(5 * i + 1) % 16;
		} else if (i < 48) {
			f = b ^ cc ^ d;
			g = (uint32_t)(3 * i + 5) % 16;
		} else {
			f = cc ^ (b | ~d);
			g = (uint32_t)(7 * i) % 16;
		}
		uint32_t t = d;

		d = cc;
		cc = b;
		b = b + rol32(a + f + K[i] + m[g], R[i]);
		a = t;
	}
	c->h[0] += a;
	c->h[1] += b;
	c->h[2] += cc;
	c->h[3] += d;
}

static void
md5_init(struct md5c *c)
{
	c->h[0] = 0x67452301;
	c->h[1] = 0xefcdab89;
	c->h[2] = 0x98badcfe;
	c->h[3] = 0x10325476;
	c->n = 0;
}

static void
md5_add(struct md5c *c, const void *v, size_t len)
{
	const uint8_t *p = v;

	for (size_t i = 0; i < len; i++) {
		c->b[c->n % 64] = p[i];
		c->n++;
		if (c->n % 64 == 0) {
			md5_block(c, c->b);
		}
	}
}

static void
md5_end(struct md5c *c, uint8_t out[16])
{
	uint64_t bits = c->n * 8;
	uint8_t one = 0x80, zero = 0;

	md5_add(c, &one, 1);
	while (c->n % 64 != 56) {
		md5_add(c, &zero, 1);
	}
	for (int i = 0; i < 8; i++) {
		uint8_t x = (uint8_t)(bits >> (8 * i));

		md5_add(c, &x, 1);
	}
	for (int i = 0; i < 16; i++) {
		out[i] = (uint8_t)(c->h[i / 4] >> (8 * (i % 4)));
	}
}

static void
md5_hex(const struct md5c *c0, char out[33])
{
	struct md5c c = *c0;
	uint8_t h[16];
	static const char x[] = "0123456789abcdef";

	md5_end(&c, h);
	for (int i = 0; i < 16; i++) {
		out[2 * i] = x[h[i] >> 4];
		out[2 * i + 1] = x[h[i] & 15];
	}
	out[32] = 0;
}

struct sha1c { uint32_t h[5]; uint64_t n; uint8_t b[64]; };

static void
sha1_block(struct sha1c *c, const uint8_t *p)
{
	uint32_t w[80], a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];

	for (int i = 0; i < 16; i++) {
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	}
	for (int i = 16; i < 80; i++) {
		w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
	}
	for (int i = 0; i < 80; i++) {
		uint32_t f, k;

		if (i < 20) {
			f = (b & cc) | (~b & d);
			k = 0x5a827999;
		} else if (i < 40) {
			f = b ^ cc ^ d;
			k = 0x6ed9eba1;
		} else if (i < 60) {
			f = (b & cc) | (b & d) | (cc & d);
			k = 0x8f1bbcdc;
		} else {
			f = b ^ cc ^ d;
			k = 0xca62c1d6;
		}
		uint32_t t = rol32(a, 5) + f + e + k + w[i];

		e = d;
		d = cc;
		cc = rol32(b, 30);
		b = a;
		a = t;
	}
	c->h[0] += a;
	c->h[1] += b;
	c->h[2] += cc;
	c->h[3] += d;
	c->h[4] += e;
}

static void
sha1_init(struct sha1c *c)
{
	c->h[0] = 0x67452301;
	c->h[1] = 0xefcdab89;
	c->h[2] = 0x98badcfe;
	c->h[3] = 0x10325476;
	c->h[4] = 0xc3d2e1f0;
	c->n = 0;
}

static void
sha1_add(struct sha1c *c, const void *v, size_t len)
{
	const uint8_t *p = v;

	for (size_t i = 0; i < len; i++) {
		c->b[c->n % 64] = p[i];
		c->n++;
		if (c->n % 64 == 0) {
			sha1_block(c, c->b);
		}
	}
}

static void
sha1_end(struct sha1c *c, uint8_t out[20])
{
	uint64_t bits = c->n * 8;
	uint8_t one = 0x80, zero = 0;

	sha1_add(c, &one, 1);
	while (c->n % 64 != 56) {
		sha1_add(c, &zero, 1);
	}
	for (int i = 7; i >= 0; i--) {
		uint8_t x = (uint8_t)(bits >> (8 * i));

		sha1_add(c, &x, 1);
	}
	for (int i = 0; i < 20; i++) {
		out[i] = (uint8_t)(c->h[i / 4] >> (24 - 8 * (i % 4)));
	}
}

/* HMAC-SHA-1 with the ESP integrity key: IK || 32 zero bits (TS 33.203 annex I) */
static void
esp_icv(const uint8_t *data, uint32_t n, uint8_t out[12])
{
	uint8_t key[64], h[20];
	struct sha1c c;

	memset(key, 0, sizeof(key));
	memcpy(key, ims_ik, 16);
	for (int i = 0; i < 64; i++) {
		key[i] ^= 0x36;
	}
	sha1_init(&c);
	sha1_add(&c, key, 64);
	sha1_add(&c, data, n);
	sha1_end(&c, h);
	for (int i = 0; i < 64; i++) {
		key[i] ^= 0x36 ^ 0x5c;
	}
	sha1_init(&c);
	sha1_add(&c, key, 64);
	sha1_add(&c, h, 20);
	sha1_end(&c, h);
	memcpy(out, h, 12);
}

static uint32_t
dec_of(const char *v)
{
	uint32_t x = 0;

	while (*v >= '0' && *v <= '9') {
		x = x * 10 + (uint32_t)(*v++ - '0');
	}
	return x;
}

/* a header's parameter (quoted or a token), from the raw SIP message */
static void
sip_param(const volatile uint8_t *m, uint32_t n, const char *hdr, const char *name, char *out, size_t on)
{
	size_t hl = strlen(hdr), nl = strlen(name);

	out[0] = 0;
	for (uint32_t i = 0; i + hl < n; i++) {
		if ((i == 0 || m[i - 1] == '\n') && memcmp((const void *)(m + i), hdr, hl) == 0 && m[i + hl] == ':') {
			uint32_t e = i + hl;

			while (e < n && m[e] != '\r' && m[e] != '\n') {
				e++;
			}
			for (uint32_t j = i + hl + 1; j + nl + 1 < e; j++) {
				char pre = (char)m[j - 1];

				if ((pre == ' ' || pre == ',' || pre == ';' || pre == ':') && memcmp((const void *)(m + j), name, nl) == 0 &&
				    m[j + nl] == '=') {
					uint32_t v = j + nl + 1, k = 0;
					bool q = v < e && m[v] == '"';

					if (q) {
						v++;
					}
					while (v < e && k + 1 < on && (q ? m[v] != '"' : (m[v] != ',' && m[v] != ';' && m[v] != ' '))) {
						out[k++] = (char)m[v++];
					}
					out[k] = 0;
					return;
				}
			}
			return;
		}
	}
}

/* the 401's challenge: Digest parameters, Security-Server (its first offer, whole, for Security-Verify) */
static void
ims_401_from(const volatile uint8_t *ip, const volatile uint8_t *m, uint32_t n)
{
	char v[24];

	if (ims_have_chal) {
		return;
	}
	sip_param(m, n, "WWW-Authenticate", "realm", ims_realm, sizeof(ims_realm));
	sip_param(m, n, "WWW-Authenticate", "nonce", ims_nonce_s, sizeof(ims_nonce_s));
	sip_param(m, n, "WWW-Authenticate", "opaque", ims_opaque, sizeof(ims_opaque));
	sip_param(m, n, "WWW-Authenticate", "qop", ims_qop, sizeof(ims_qop));
	sip_param(m, n, "Security-Server", "spi-c", v, sizeof(v));
	ims_srv_spic = dec_of(v);
	sip_param(m, n, "Security-Server", "spi-s", v, sizeof(v));
	ims_srv_spis = dec_of(v);
	sip_param(m, n, "Security-Server", "port-c", v, sizeof(v));
	ims_srv_portc = dec_of(v);
	sip_param(m, n, "Security-Server", "port-s", v, sizeof(v));
	ims_srv_ports = dec_of(v);
	ims_secsrv[0] = 0;
	for (uint32_t i = 0; i + 16 < n; i++) {
		if ((i == 0 || m[i - 1] == '\n') && memcmp((const void *)(m + i), "Security-Server:", 16) == 0) {
			uint32_t j = i + 16, k = 0;

			while (j < n && m[j] == ' ') {
				j++;
			}
			while (j < n && m[j] != '\r' && m[j] != '\n' && m[j] != ',' && k + 1 < sizeof(ims_secsrv)) {
				ims_secsrv[k++] = (char)m[j++];
			}
			ims_secsrv[k] = 0;
			break;
		}
	}
	memcpy(ims_chal_ip, (const void *)(ip + 12), 4);
	/* the challenged REGISTER's Call-ID, From tag and CSeq: the protected one repeats them (TS 24.229 5.1.1.5.1) */
	{
		char cs[24];

		sip_param(m, n, "From", "tag", ims_reg_ftag, sizeof(ims_reg_ftag));
		ims_reg_callid[0] = 0;
		for (uint32_t i = 0; i + 8 < n; i++) {
			if ((i == 0 || m[i - 1] == '\n') && memcmp((const void *)(m + i), "Call-ID:", 8) == 0) {
				uint32_t j = i + 8, k = 0;

				while (j < n && m[j] == ' ') {
					j++;
				}
				while (j < n && m[j] != '\r' && m[j] != '\n' && k + 1 < sizeof(ims_reg_callid)) {
					ims_reg_callid[k++] = (char)m[j++];
				}
				ims_reg_callid[k] = 0;
			}
			if ((i == 0 || m[i - 1] == '\n') && memcmp((const void *)(m + i), "CSeq:", 5) == 0) {
				uint32_t j = i + 5, k = 0;

				while (j < n && m[j] == ' ') {
					j++;
				}
				while (j < n && m[j] >= '0' && m[j] <= '9' && k + 1 < sizeof(cs)) {
					cs[k++] = (char)m[j++];
				}
				cs[k] = 0;
				ims_reg_cseq = dec_of(cs);
			}
		}
	}
	printf("shannon: 6: ims: the challenge (to REGISTER %u): realm %s, qop \"%s\", opaque %s, nonce %u characters; Security-Server spi-c %u spi-s %u port-c %u port-s %u, from %u.%u.%u.%u\n",
	    ims_reg_cseq, ims_realm, ims_qop, ims_opaque[0] ? "given" : "none", (uint32_t)strlen(ims_nonce_s), ims_srv_spic, ims_srv_spis,
	    ims_srv_portc, ims_srv_ports, ims_chal_ip[0], ims_chal_ip[1], ims_chal_ip[2], ims_chal_ip[3]);
}

/* the ISIM's answer to 0509: {auth type, result, RES length, RES, CK length, CK, IK length, IK, ...} */
static void
ims_aka_from(const volatile uint8_t *d, uint32_t n)
{
	uint32_t at = 2;

	if (n < 3 || d[1] != 0) {
		printf("shannon: 6: ims: 0509 answer, %u bytes: result %02x (not a success; %02x %02x)\n", n, n > 1 ? d[1] : 0,
		    n > 2 ? d[2] : 0, n > 3 ? d[3] : 0);
		return;
	}
	ims_res_len = d[at];
	if (ims_res_len > 16 || at + 1 + ims_res_len + 1 + 16 + 1 + 16 > n || d[at + 1 + ims_res_len] != 16 ||
	    d[at + 1 + ims_res_len + 17] != 16) {
		printf("shannon: 6: ims: 0509 answer, %u bytes: a layout not known (RES length %u)\n", n, ims_res_len);
		return;
	}
	for (uint32_t k = 0; k < ims_res_len; k++) {
		ims_res[k] = d[at + 1 + k];
	}
	for (uint32_t k = 0; k < 16; k++) {
		ims_ck[k] = d[at + 2 + ims_res_len + k];
		ims_ik[k] = d[at + 19 + ims_res_len + k];
	}
	ims_aka_ok = true;
	printf("shannon: 6: ims: AKA: the ISIM took the challenge: RES %u bytes, CK and IK 16 each (not said)\n", ims_res_len);
}
static uint32_t ims_reg_code;
static uint8_t ims_rand[16], ims_autn[16];

static int
b64_val(uint8_t c)
{
	return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 :
	       c == '+' ? 62 : c == '/' ? 63 : -1;
}

/* the nonce="..." of a 401, decoded into RAND and AUTN */
static void
ims_nonce_from(const volatile uint8_t *d, uint32_t n)
{
	uint8_t out[48];
	uint32_t o = 0, bits = 0, acc = 0;

	for (uint32_t i = 0; i + 7 <= n; i++) {
		if (d[i] == 'n' && d[i + 1] == 'o' && d[i + 2] == 'n' && d[i + 3] == 'c' && d[i + 4] == 'e' && d[i + 5] == '=' &&
		    d[i + 6] == '"') {
			for (uint32_t j = i + 7; j < n && d[j] != '"' && o < sizeof(out); j++) {
				int v = b64_val(d[j]);

				if (v < 0) {
					continue;       /* '=' padding */
				}
				acc = acc << 6 | (uint32_t)v;
				bits += 6;
				if (bits >= 8) {
					bits -= 8;
					out[o++] = (uint8_t)(acc >> bits);
				}
			}
			break;
		}
	}
	printf("shannon: 6: ims: 401 nonce: %u bytes decoded%s\n", o, o >= 32 ? " (RAND and AUTN)" : " -- too short for AKA");
	if (o >= 32 && !ims_have_chal) {
		memcpy(ims_rand, out, 16);
		memcpy(ims_autn, out + 16, 16);
		ims_have_chal = true;
	}
}

static void
pktproc_set32(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(zmc + off) = v;
}

static uint32_t
pktproc_get32(uint32_t off)
{
	return *(volatile uint32_t *)(zmc + off);
}

static void
pktproc_setup(void)
{
	for (uint32_t off = 0; off < PKTPROC_DESC_OFF + PKTPROC_DESCS * PKTPROC_DESC_BYTES; off += 4) {
		pktproc_set32(off, 0);
	}
	pktproc_set32(0, PKTPROC_CP_MASK | PKTPROC_DESC_OFF);   /* desc_base_addr */
	pktproc_set32(4, PKTPROC_DESCS);                        /* num_of_desc */
	pktproc_set32(8, PKTPROC_CP_MASK | PKTPROC_DATA_OFF);   /* data_base_addr */
	pktproc_set32(12, 0);                                   /* fore_ptr (the CP's) */
	pktproc_set32(16, 0);                                   /* rear_ptr (ours) */
	__asm__ volatile ("dsb sy" ::: "memory");
	pktproc_on = true;
	printf("shannon: 6: pktproc: global descriptor at %llx: %u descriptors at CP %08x, data at CP %08x (%u MB)\n", ZMC_PA,
	    PKTPROC_DESCS, PKTPROC_CP_MASK | PKTPROC_DESC_OFF, PKTPROC_CP_MASK | PKTPROC_DATA_OFF, PKTPROC_DATA_BYTES >> 20);
}

static void pdp_packet(const char *ring, uint32_t ch, const volatile uint8_t *d, uint32_t n, uint32_t ms);
/* mobile data (b1v187): the internet context and pdp_ip0, after pdp_send */
static uint32_t ims_ch __unused = 12;   /* cid 3's PDP channel: the echo's answer came on 12 (b1v131) */
#define DATA_CID                1               /* Android's: its default data profile's context */
static bool data_take(const char *ring, uint32_t ch, const volatile uint8_t *d, uint32_t n);
static void data_ipconfig(const volatile uint8_t *d, uint32_t n);
static void data_state_noti(const volatile uint8_t *d, uint32_t n);
static void data_step(uint32_t ms);
/* b1v188: whether the internet context is up or on its way (an SMS waits for it to go down: sms_pause_data) */
static bool data_busy(void);
/* the multipdp UL ring: the link's thread and pdp_ip0's output (any thread) both put packets in it */
static LCK_GRP_DECLARE(pdp_tx_grp, "hakios-shannon-tx");
static LCK_MTX_DECLARE(pdp_tx_lock, &pdp_tx_grp);
static void ims_sip_in(const volatile uint8_t *m, uint32_t n, uint32_t ms);

/* pktproc_pio_rx: from rear_ptr up to the CP's fore_ptr */
static void
pktproc_drain(uint32_t ms)
{
	if (!pktproc_on) {
		return;
	}
	uint32_t fore = pktproc_get32(12), rear = pktproc_get32(16);

	if (fore >= PKTPROC_DESCS || rear >= PKTPROC_DESCS) {
		if (pktproc_bad++ < 4) {
			printf("shannon: 6: pktproc: pointers out of range: fore %u rear %u\n", fore, rear);
		}
		return;
	}
	while (rear != fore) {
		const uint32_t d = PKTPROC_DESC_OFF + rear * PKTPROC_DESC_BYTES;
		uint32_t addr = pktproc_get32(d), w4 = pktproc_get32(d + 16);
		uint32_t len = w4 & 0xffff, ch = (w4 >> 16) & 0xff;
		uint32_t off = addr & ~PKTPROC_CP_MASK;

		pktproc_seen++;
		if (len > 2048 || ch == 0xff || off < PKTPROC_DATA_OFF || off + len > PKTPROC_DATA_OFF + PKTPROC_DATA_BYTES) {
			if (pktproc_bad++ < 8) {
				printf("shannon: 6: pktproc: descriptor %u skipped: addr %08x len %u ch %u\n", rear, addr, len, ch);
			}
		} else {
			pdp_packet("pktproc", ch, zmc + off, len, ms);
		}
		rear = (rear + 1) % PKTPROC_DESCS;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	pktproc_set32(16, rear);
}

/*
 * The IMPU (b1v169): b1v168's eight REGISTERs, From/To sip:<IMSI>@ims.mnc004.mcc452.3gppnetwork.org, all got
 * "503 ... sbrs domain not allow" from Viettel's SBC. Samsung's IMS registers as the ISIM's IMPU, sip:+<MSISDN>@ the
 * same domain (its SimManager log: impu=sip:+<11 digits>@ims.mnc...). Read from the SIM by IPC_SEC_RSIM_ACCESS 0505
 * GET (libsec-ril IpcTxGetRsimWithAid: {command, app type, AID length, AID[16], file id u16, path words, path[12],
 * P1, P2, P3, data}; the answer {sw1, sw2, ., ., length, data}), the AIDs from IPC_SEC_SIM_APP_INFO 050F ({count,
 * {type 2 USIM / 5 ISIM, AID length, AID...}}): EF_IMPU 6F04 of the ISIM, else EF_MSISDN 6F40 of the USIM. Kept
 * in ims_impu, never said: only its length and its domain.
 */
static char ims_impu[96], ims_impi[96], ims_home[64];
static char ims_imsi[16];
static void hex_of(char *out, const volatile uint8_t *p, uint32_t n);
static uint8_t sim_isim_aid[16], sim_usim_aid[16], sim_isim_len, sim_usim_len, sim_isim_type = 5, sim_usim_type = 2;
static uint32_t simio_step, simio_rec_len, simio_recs, simio_rec;
static void fmt_send(uint8_t main_cmd, uint8_t sub_cmd, uint8_t type, const uint8_t *data, uint32_t n);

static void
simio_send(uint8_t cmd, bool isim, uint16_t file, uint8_t p1, uint8_t p2, uint8_t p3)
{
	uint8_t f[37];

	memset(f, 0, sizeof(f));
	f[0] = cmd;
	f[1] = isim ? sim_isim_type : sim_usim_type;
	f[2] = isim ? sim_isim_len : sim_usim_len;
	memcpy(f + 3, isim ? sim_isim_aid : sim_usim_aid, 16);
	f[19] = (uint8_t)file;                  /* (a u16, little-endian: strh) */
	f[20] = (uint8_t)(file >> 8);
	f[21] = 2;                              /* the path: 3F00 7FFF, the application's ADF */
	f[22] = 0x3f;
	f[23] = 0x00;
	f[24] = 0x7f;
	f[25] = 0xff;
	f[34] = p1;
	f[35] = p2;
	f[36] = p3;
	fmt_send(0x05, 0x05, 0x02, f, sizeof(f));
	printf("shannon: 6: sim: RSIM %02x of %s EF %04x (P1 %u P2 %u P3 %u)\n", cmd, isim ? "the ISIM's" : "the USIM's", file, p1,
	    p2, p3);
}

/* the AIDs, from 050F's answer */
static void
sim_apps_from(const volatile uint8_t *d, uint32_t n)
{
	char hex[3 * 48 + 1];

	hex_of(hex, d, n < 48 ? n : 48);
	printf("shannon: 6: sim: applications (050F, %u bytes):%s\n", n, hex);
	for (uint32_t i = 2; i + 7 <= n; i++) {
		if (d[i] == 0xa0 && d[i + 1] == 0 && d[i + 2] == 0 && d[i + 3] == 0 && d[i + 4] == 0x87 && d[i + 5] == 0x10) {
			uint8_t len = d[i - 1] <= 16 ? d[i - 1] : 16;
			bool isim = d[i + 6] == 0x04;

			if (i + len > n || len < 7 || (d[i + 6] != 0x02 && !isim)) {
				continue;
			}
			for (uint32_t k = 0; k < len; k++) {
				(isim ? sim_isim_aid : sim_usim_aid)[k] = d[i + k];
			}
			if (isim) {
				sim_isim_len = len;
				sim_isim_type = d[i - 2];
			} else {
				sim_usim_len = len;
				sim_usim_type = d[i - 2];
			}
			printf("shannon: 6: sim: %s AID of %u bytes at +%u, app type %u\n", isim ? "ISIM" : "USIM", len, i, d[i - 2]);
		}
	}
	if (simio_step == 1) {
		simio_step = 2;
		simio_send(0xc0, true, 0x6f04, 0, 0, 15);    /* GET RESPONSE: the record length */
	}
}

/* E.164 digits of EF_MSISDN's record (TS 31.102 4.2.26: ..., length, TON/NPI, BCD[10], ...) */
static bool
msisdn_from(const volatile uint8_t *r, uint32_t n, char *out, size_t on)
{
	if (n < 14) {
		return false;
	}
	const volatile uint8_t *x = r + n - 14;
	uint32_t blen = x[0], k = 0;
	char dig[24];

	if (blen < 2 || blen > 11) {
		return false;
	}
	for (uint32_t i = 2; i < 1 + blen && k < 22; i++) {
		uint8_t lo = x[i] & 15, hi = x[i] >> 4;

		if (lo > 9) {
			break;
		}
		dig[k++] = (char)('0' + lo);
		if (hi > 9) {
			break;
		}
		dig[k++] = (char)('0' + hi);
	}
	dig[k] = 0;
	if (k < 8) {
		return false;
	}
	if (dig[0] == '0') {
		snprintf(out, on, "+84%s", dig + 1);    /* national: Viettel's */
	} else if ((x[1] & 0x70) == 0x10 || (dig[0] == '8' && dig[1] == '4')) {
		snprintf(out, on, "+%s", dig);
	} else {
		snprintf(out, on, "+84%s", dig);
	}
	return true;
}

/* 0505's answers, in the order simio_step asked */
static void
simio_from(const volatile uint8_t *d, uint32_t n, const char *domain)
{
	/* b1v170: {sw1, sw2, length, data} (b1v169: "90 00 24 62 22 ..": 36 bytes, the FCP's 62 at +3) */
	uint32_t len = n >= 3 ? d[2] : 0;
	const volatile uint8_t *data = d + 3;

	printf("shannon: 6: sim: RSIM answer (step %u): sw %02x %02x, %u bytes of data, tag %02x\n", simio_step, n > 0 ? d[0] : 0,
	    n > 1 ? d[1] : 0, len, n > 3 ? d[3] : 0);
	if (len + 3 > n) {
		len = n > 3 ? n - 3 : 0;
	}
	bool ok = n >= 2 && (d[0] == 0x90 || d[0] == 0x91);

	if (simio_step == 2 || simio_step == 4) {
		/* FCP: 82 descriptor (.., .., record length u16, records) */
		simio_rec_len = 0;
		simio_recs = 1;
		for (uint32_t i = 0; ok && i + 6 < len; i++) {
			if (data[i] == 0x82 && data[i + 1] >= 5) {
				simio_rec_len = (uint32_t)data[i + 4] << 8 | data[i + 5];
				simio_recs = data[i + 6] ? data[i + 6] : 1;
				break;
			}
		}
		printf("shannon: 6: sim: %u records of %u bytes\n", simio_recs, simio_rec_len);
		simio_rec = 1;
		simio_step++;
		simio_send(0xb2, simio_step == 3, simio_step == 3 ? 0x6f04 : 0x6f40, 1, 4,
		    (uint8_t)(simio_rec_len ? simio_rec_len : (simio_step == 3 ? 64 : 28)));
		return;
	}
	if (simio_step == 3) {
		/*
		 * EF_IMPU: tag 80, a URI, one a record. b1v170's record 1 (53 characters) was the IMSI's (sip:<15 digits>@..);
		 * Samsung registers as sip:+<MSISDN>@..: every record read, the first with a '+' taken (b1v171)
		 */
		char uri[96] = "";

		if (ok && len >= 2 && data[0] == 0x80 && data[1] > 4 && 2u + data[1] <= len && data[1] < sizeof(uri)) {
			uint32_t k;

			for (k = 0; k < data[1]; k++) {
				uri[k] = (char)data[2 + k];
			}
			uri[k] = 0;
		}
		const char *at = strchr(uri, '@'), *colon = strchr(uri, ':');
		bool plus = colon != NULL && colon[1] == '+';

		printf("shannon: 6: sim: IMPU record %u: %u characters, %.4s%s, user part %u characters%s\n", simio_rec,
		    (uint32_t)strlen(uri), uri, plus ? "+.." : "..", at && colon ? (uint32_t)(at - colon - 1) : 0, at ? at : "");
		if (uri[0] != 0 && (ims_impu[0] == 0 || (plus && strchr(ims_impu, '+') == NULL))) {
			memcpy(ims_impu, uri, sizeof(uri) < sizeof(ims_impu) ? sizeof(uri) : sizeof(ims_impu));
			ims_impu[sizeof(ims_impu) - 1] = 0;
		}
		if (!plus && simio_rec < simio_recs && simio_rec < 6) {
			simio_rec++;
			simio_send(0xb2, true, 0x6f04, (uint8_t)simio_rec, 4, (uint8_t)(simio_rec_len ? simio_rec_len : 64));
			return;
		}
		if (ims_impu[0] != 0) {
			printf("shannon: 6: sim: the IMPU used: %s (%u characters)\n", strchr(ims_impu, '+') ? "the MSISDN's" : "the IMSI's",
			    (uint32_t)strlen(ims_impu));
			/* b1v172: the IMPI (6F02) and the home domain (6F03) from the ISIM too, not made from the IMSI */
			simio_step = 10;
			simio_send(0xc0, true, 0x6f02, 0, 0, 15);
			return;
		}
		simio_step = 4;
		simio_send(0xc0, false, 0x6f40, 0, 0, 15);
		return;
	}
	if (simio_step == 10 || simio_step == 12) {
		/* FCP 80: the file's size (transparent EF) */
		uint32_t size = 0;

		for (uint32_t i = 0; ok && i + 3 < len; i++) {
			if (data[i] == 0x80 && data[i + 1] == 2) {
				size = (uint32_t)data[i + 2] << 8 | data[i + 3];
				break;
			}
		}
		printf("shannon: 6: sim: EF %s: %u bytes\n", simio_step == 10 ? "IMPI" : "DOMAIN", size);
		simio_step++;
		simio_send(0xb0, true, simio_step == 11 ? 0x6f02 : 0x6f03, 0, 0, (uint8_t)(size && size < 250 ? size : 64));
		return;
	}
	if (simio_step == 11 || simio_step == 13) {
		char *dst = simio_step == 11 ? ims_impi : ims_home;
		size_t cap = simio_step == 11 ? sizeof(ims_impi) : sizeof(ims_home);

		if (ok && len >= 2 && data[0] == 0x80 && data[1] > 2 && 2u + data[1] <= len && data[1] < cap) {
			uint32_t k;

			for (k = 0; k < data[1]; k++) {
				dst[k] = (char)data[2 + k];
			}
			dst[k] = 0;
		}
		if (simio_step == 11) {
			const char *at = strchr(ims_impi, '@');
			size_t ul = at ? (size_t)(at - ims_impi) : 0;
			bool same = ul == strlen(ims_imsi) && strncmp(ims_impi, ims_imsi, ul) == 0;

			printf("shannon: 6: sim: the ISIM's IMPI: %u characters, user part %s the IMSI read (0a03), domain %s\n",
			    (uint32_t)strlen(ims_impi), ims_impi[0] == 0 ? "--" : same ? "==" : "!=", at ? at + 1 : "(none)");
			simio_step = 12;
			simio_send(0xc0, true, 0x6f03, 0, 0, 15);
			return;
		}
		printf("shannon: 6: sim: the ISIM's home domain: %s (%s the one made from the IMSI)\n", ims_home[0] ? ims_home : "(none)",
		    strcmp(ims_home, domain) == 0 ? "==" : "!=");
		simio_step = 99;
		return;
	}
	if (simio_step == 5) {
		char num[24];

		if (ok && msisdn_from(data, len, num, sizeof(num))) {
			snprintf(ims_impu, sizeof(ims_impu), "sip:%s@%s", num, domain);
			printf("shannon: 6: sim: the IMPU from EF_MSISDN: %u digits, sip:+..@%s (the number not said)\n",
			    (uint32_t)strlen(num) - 1, domain);
		} else {
			printf("shannon: 6: sim: no MSISDN on the SIM: the IMPU stays the IMSI's\n");
		}
		simio_step = 9;
	}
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
	/* the multipdp DL ring (zerocopy): every slot but one given a ZMC cell, DL rp past them (rp and wp swap roles) */
	if (zmc == NULL) {
		zmc = (volatile uint8_t *)hakios_physmap_wc(ZMC_PA, ZMC_MAP_BYTES);
	}
	if (zmc != NULL) {
		pktproc_setup();
	}
	if (zmc != NULL) {
		const struct sbd_chan *c = &sbd_chans[SBD_ID_MPDP];
		uint16_t n = c->len[1] - 1;

		for (uint16_t k = 0; k < n; k++) {
			uint64_t off = ZMB_OFFSET_BASE + (uint64_t)k * ZMC_CELL + ZMC_HEADROOM;
			uint32_t cell = ipc_word(sbd_rbs[SBD_ID_MPDP][1].addr_v + 4 * k);

			ipc_set(cell, (uint32_t)off);
			ipc_set(cell + 4, (uint32_t)(off >> 32));
		}
		ipc_set16(sbd_rp(1, SBD_ID_MPDP), n);
		printf("shannon: 6: ZMC at %llx mapped: %u multipdp DL cells of %u bytes given in ZMB (%llx)\n", ZMC_PA, n, ZMC_CELL,
		    ZMC_PA + ZMB_IN_ZMC);
	} else {
		printf("shannon: 6: ZMC at %llx not mapped: no packet from the IP bearers can come in\n", ZMC_PA);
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
 * b1v184: the keypad in a call (DTMF). The user: an operator's menu took no key. hakios-ccd writes the keys pressed
 * to kern.hakios.cellular_dtmf ("1", "*", "123#"); a VoLTE call sends each as RFC 4733 telephone-events in its RTP
 * (ims_rtp_tick): 100 ms of the tone, its end three times, 60 ms before the next. 32 wait at most.
 */
#define DTMF_QUEUE 32
static char dtmf_q[DTMF_QUEUE];
static volatile uint32_t dtmf_put, dtmf_took, dtmf_sent;

static int
dtmf_event(char k)
{
	return k >= '0' && k <= '9' ? k - '0' : k == '*' ? 10 : k == '#' ? 11 : k >= 'A' && k <= 'D' ? 12 + k - 'A' :
	    k >= 'a' && k <= 'd' ? 12 + k - 'a' : -1;
}

static int
sysctl_dtmf SYSCTL_HANDLER_ARGS
{
	char line[DTMF_QUEUE + 1] = "";
	int error = sysctl_handle_string(oidp, line, sizeof(line), req);

	(void)arg1;
	(void)arg2;
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	for (const char *k = line; *k; k++) {
		if (dtmf_event(*k) < 0) {
			return EINVAL;
		}
	}
	for (const char *k = line; *k && dtmf_put - dtmf_took < DTMF_QUEUE; k++) {
		dtmf_q[dtmf_put % DTMF_QUEUE] = *k;
		__atomic_store_n(&dtmf_put, dtmf_put + 1, __ATOMIC_RELEASE);
	}
	return 0;
}

/*
 * SMS out (IPC_SMS_SEND_MSG 0x0401 EXEC, libsec-ril IpcTxSendSms: {type 0x02 outgoing, 0x01 single, the domain 0x02,
 * length, the SMSC address (0: the SIM's) and the TPDU}). hakios-ccd writes kern.hakios.cellular_sms "SLOT:HEX" (an
 * SMS-SUBMIT TPDU, one part each); four wait at most. Never logged but for their length.
 */
#define SMS_QUEUE 8
static uint8_t sms_tpdu[SMS_QUEUE][176];
static uint32_t sms_len[SMS_QUEUE], sms_slot[SMS_QUEUE], sms_more[SMS_QUEUE];
static uint32_t sms_last_q = ~0u, sms_retry;     /* the last sent; once refused with a borrowed SMSC, again with none */
/*
 * b1v188: an SMS while the internet context (cid 1) was up was refused at once, in 5 ms, by the CP itself: send result
 * 0x802f (RP cause 47, "resources unavailable"), the CP's call report ENDR "2f"; the same SMS with the data switched
 * off went (run v188b, 2026-11-29: refused at 124 s with cid 1 up since 107 s, sent at 217 s with it down since 153 s).
 * Refused so, it goes again in the other domains libsec-ril knows (ConvertDomainToIPC: RIL 0..3 -> 0x02 0x03 0x00
 * 0x01; Samsung's GetDomain gives 2 -> 0x00 here): 0x03, then 0x01. Refused in all of them while cid 1 is up, the
 * context is taken down for it (sms_pause_data: data_step deactivates as if switched off), the SMS sent with it down,
 * and the context brought up again once the queue is empty (at most 30 s later).
 */
static const uint8_t sms_domains[3] = { 0x00, 0x03, 0x01 };
static uint32_t sms_domain_try, sms_domain_ok;
static volatile bool sms_pause_data, sms_pending;   /* (sms_pending: sent, its result not yet come) */
static uint32_t sms_pause_at;
static uint32_t link_ms;        /* the link loop's clock, for what runs without its ms (call_send, cellular_from) */
static uint8_t smsc[2][16];     /* each SIM's SMS service centre, as IPC_SMS_SVC_CENTER_ADDR (0x040a) gives it */
static uint32_t smsc_len[2];
/* SMS in: IPC_SMS_INCOMING_MSG (0x0402 NOTI {msg type, type, SIM index u16, TPID, length, SCA + TPDU}); each one
 * acknowledged (IPC_SMS_DELIVER_REPORT 0x0406 EXEC {type 0x02, error 0, TPID, 0}) and kept for hakios-ccd
 * (kern.hakios.cellular_sms_in, read "SLOT:HEX" once). Never logged but for its length. */
#define SMS_IN 8
static uint8_t sms_in_pdu[SMS_IN][200];
static uint32_t sms_in_len[SMS_IN], sms_in_slot[SMS_IN];
static volatile uint32_t sms_in_put, sms_in_get;
static int sms_received;
static volatile uint32_t sms_ack_due[2], sms_ack_tpid[2], sms_ready_due[2];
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
	uint32_t more = 0, at = 2;

	if (line[0] != '1' && line[0] != '2') {
		return EINVAL;
	}
	if (line[1] == '+' && line[2] == ':') {         /* "SLOT+:HEX": more parts follow this one */
		more = 1;
		at = 3;
	} else if (line[1] != ':') {
		return EINVAL;
	}
	if (sms_in - sms_out >= SMS_QUEUE) {
		return EBUSY;
	}
	for (n = 0, k = at; line[k] && line[k + 1] && n < sizeof(sms_tpdu[0]); k += 2) {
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
	sms_more[slot] = more;
	sms_in++;
	return 0;
}

static int
sysctl_sms_in SYSCTL_HANDLER_ARGS
{
	static char line[2 + 2 * 200 + 2];
	static const char digits[] = "0123456789abcdef";

	(void)arg1;
	(void)arg2;
	line[0] = 0;
	if (sms_in_get != sms_in_put) {
		uint32_t q = sms_in_get % SMS_IN, k = 0;

		line[k++] = (char)('1' + (sms_in_slot[q] & 1));
		line[k++] = ':';
		for (uint32_t i = 0; i < sms_in_len[q]; i++) {
			line[k++] = digits[sms_in_pdu[q][i] >> 4];
			line[k++] = digits[sms_in_pdu[q][i] & 15];
		}
		line[k] = 0;
		if (req->oldptr != USER_ADDR_NULL) {
			sms_in_get++;            /* (read once: handed over) */
		}
	}
	return sysctl_handle_string(oidp, line, sizeof(line), req);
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

static void hex_of(char *out, const volatile uint8_t *p, uint32_t n);
static void ip6_str(char *o, size_t n, const uint8_t a[16]);
static void ims_ipconfig(const volatile uint8_t *d, uint32_t n);
static void ims_imsi_from(const volatile uint8_t *d, uint32_t n);
static volatile uint32_t ims_refused, ims_deactivating;
static bool ims_up __unused;
static void ims_v6_in(const volatile uint8_t *d, uint32_t n);

static void
cellular_from(uint32_t slot, uint8_t main_cmd, uint8_t sub_cmd, const volatile uint8_t *d, uint32_t n)
{
	struct cell *c = &cells[slot & 1];
	int was_registered = c->registered, was_bars = c->bars, was_sim = c->sim;

	if (slot == 0 && main_cmd == 0x0d && sub_cmd == 0x09) {
		ims_ipconfig(d, n);
	}
	if (slot == 0 && main_cmd == 0x0d && sub_cmd == 0x10 && n >= 2 && d[0] == DATA_CID) {
		data_state_noti(d, n);
	}
	if (slot == 0 && main_cmd == 0x0d && sub_cmd == 0x10 && n >= 2 && d[0] == 3 && d[1] == 3) {
		/*
		 * cid 3 "03 03": deactivated (b1v145: the answer to our own deactivation; "03 01" is activated). A refusal only
		 * when it comes while we wait for the activation and none came (b1v137's IPv4v6 was type 3, no such type).
		 */
		if (ims_deactivating) {
			/* ours: the CP says it twice (b1v146: at the deactivation and at the next activation); cleared when
			 * the context's address comes again (ims_ipconfig) */
		} else if (!ims_up) {
			ims_refused = 1;
		}
	}
	if (slot == 0 && main_cmd == 0x0a && sub_cmd == 0x03) {
		ims_imsi_from(d, n);    /* kept for the IMS identity only; never logged */
	}
	if (slot == 0 && main_cmd == 0x05 && sub_cmd == 0x0f) {
		sim_apps_from(d, n);
	}
	if (slot == 0 && main_cmd == 0x05 && sub_cmd == 0x05 && simio_step >= 2 && simio_step != 9 && simio_step != 99) {
		char dom[64];

		snprintf(dom, sizeof(dom), "ims.mnc0%c%c.mcc%c%c%c.3gppnetwork.org", ims_imsi[3], ims_imsi[4], ims_imsi[0], ims_imsi[1],
		    ims_imsi[2]);
		simio_from(d, n, dom);
	}
	if (slot == 0 && main_cmd == 0x05 && sub_cmd == 0x09) {
		ims_aka_from(d, n);
	}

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
	} else if (main_cmd == 0x04 && sub_cmd == 0x0a) {
		/* IPC_SMS_SVC_CENTER_ADDR: the carrier's SMS centre (a public number), kept for IPC_SMS_SEND_MSG */
		uint32_t k = n < sizeof(smsc[0]) ? n : sizeof(smsc[0]);
		char hex[3 * 16 + 1];

		for (uint32_t i = 0; i < k; i++) {
			smsc[slot & 1][i] = d[i];
		}
		smsc_len[slot & 1] = k;
		hex_of(hex, smsc[slot & 1], k);
		printf("shannon: 6: SIM %u: the SMS centre: %u bytes: %s\n", slot + 1, n, hex);
		return;
	} else if (main_cmd == 0x04 && (sub_cmd == 0x07 || sub_cmd == 0x0c)) {
		static uint32_t told[2];

		if (told[slot & 1] < 4) {       /* (a few times at most: an answer of the same command never loops) */
			told[slot & 1]++;
			sms_ready_due[slot & 1] = 1;
		}
		return;
	} else if (main_cmd == 0x04 && sub_cmd == 0x02 && n >= 6) {
		uint32_t len = d[5], q = sms_in_put % SMS_IN;

		if (len > n - 6) {
			len = n - 6;
		}
		if (len > sizeof(sms_in_pdu[0])) {
			len = sizeof(sms_in_pdu[0]);
		}
		sms_ack_tpid[slot & 1] = d[4];
		sms_ack_due[slot & 1] = 1;
		if (sms_in_put - sms_in_get < SMS_IN) {
			for (uint32_t i = 0; i < len; i++) {
				sms_in_pdu[q][i] = d[6 + i];
			}
			sms_in_len[q] = len;
			sms_in_slot[q] = slot & 1;
			sms_in_put++;
		}
		sms_received++;
		printf("shannon: 6: SIM %u: an SMS in (type %02x %02x, %u bytes)\n", slot + 1, d[0], d[1], len);
		return;
	} else if (main_cmd == 0x04 && sub_cmd == 0x01) {
		/* IPC_SMS_SEND_MSG's result (NOTI {type, error u16, TPID, ..}; 0: the network took it). No number in it. */
		uint32_t error = n >= 3 ? (uint32_t)(d[1] | d[2] << 8) : 0xffff;

		sms_pending = false;

		if (error == 0) {
			sms_sent++;
			sms_retry = 0;
			if (sms_domain_try != 0 || sms_pause_data) {
				printf("shannon: 6: SMS: went in domain %02x%s\n", sms_domains[sms_domain_try % 3],
				    sms_pause_data ? " with mobile data down" : "");
				sms_domain_ok++;
			}
			sms_domain_try = 0;
		} else if (error == 0x802f && sms_last_q != ~0u && sms_out - sms_last_q == 1 && sms_out == sms_in &&
		    (sms_domain_try < 2 || (!sms_pause_data && data_busy()))) {
			if (sms_domain_try < 2) {
				sms_domain_try++;
				printf("shannon: 6: SMS: refused 0x802f (resources unavailable): again in domain %02x\n",
				    sms_domains[sms_domain_try]);
			} else {
				sms_domain_try = 0;
				sms_pause_data = true;
				sms_pause_at = link_ms;
				printf("shannon: 6: SMS: refused 0x802f in every domain with mobile data up: mobile data down for it\n");
			}
			sms_out = sms_last_q;
		} else if (sms_retry == 0 && (error & 0x8000) && sms_last_q != ~0u && sms_out - sms_last_q == 1 && sms_out == sms_in) {
			/* (only an RP cause, 0x80xx, the SMSC's word: a retry after the CP's own 0x000b never got an answer, b1v118) */
			/* refused: once more, the same TPDU with no SMSC (the CP's choice), before it counts as failed */
			sms_retry = 1;
			sms_out = sms_last_q;
		} else {
			sms_failed++;
			sms_retry = 0;
			sms_domain_try = 0;
		}
		printf("shannon: 6: SIM %u: the SMS send result: %u bytes, %02x %02x %02x %02x %02x (%s)\n", slot + 1, n,
		    n > 0 ? d[0] : 0, n > 1 ? d[1] : 0, n > 2 ? d[2] : 0, n > 3 ? d[3] : 0, n > 4 ? d[4] : 0,
		    error == 0 ? "sent" : "refused");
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
SYSCTL_PROC(_kern_hakios, OID_AUTO, cellular_dtmf, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_dtmf, "A",
    "write the keys pressed in a call (0-9 * # A-D): sent as DTMF");
SYSCTL_PROC(_kern_hakios, OID_AUTO, cellular_answer, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 3, sysctl_call_command, "I",
    "write the SIM's slot: the incoming call answered");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_call, CTLFLAG_RD | CTLFLAG_LOCKED, &call_state, 0,
    "the call: 0 none, 1 dialing, 2 ringing, 3 active, 4 ended");
SYSCTL_PROC(_kern_hakios, OID_AUTO, cellular_sms, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_sms, "A",
    "write \"SLOT:HEX\" (an SMS-SUBMIT TPDU): the modem sends it");
SYSCTL_PROC(_kern_hakios, OID_AUTO, cellular_sms_in, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_sms_in, "A",
    "the oldest SMS in, \"SLOT:HEX\" (the SCA and the TPDU), handed over when read");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_sms_received, CTLFLAG_RD | CTLFLAG_LOCKED, &sms_received, 0, "SMS in");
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
	uint8_t f[300];         /* (IPC_GPRS_PDP_CONTEXT SET is 248 bytes) */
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

/* SIM 1's serving LTE cell from the CP's report (b1v177: the INVITE's P-Access-Network-Info): PLMN, TAC, ECI, EARFCN */
static char lte_plmn[8], lte_tac[8], lte_eci[12];
static uint32_t lte_earfcn;

static void
report_field(const char *t, const char *key, char *out, size_t cap)
{
	const char *p = t;
	size_t kl = strlen(key), k = 0;

	out[0] = 0;
	for (; *p; p++) {
		if (strncmp(p, key, kl) == 0) {
			p += kl;
			while (*p && *p != '"' && *p != '#' && k + 1 < cap) {
				out[k++] = *p++;
			}
			out[k] = 0;
			return;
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
			if (c->ch == 0xeb) {
				char act[4], dl[12];

				report_field(text, "\"ACT_\":\"", act, sizeof(act));
				if (strcmp(act, "4") == 0) {
					report_field(text, "\"PLMN\":\"", lte_plmn, sizeof(lte_plmn));
					report_field(text, "\"TAC_\":\"", lte_tac, sizeof(lte_tac));
					report_field(text, "\"C_ID\":\"", lte_eci, sizeof(lte_eci));
					report_field(text, "\"DLCh\":\"", dl, sizeof(dl));
					lte_earfcn = dec_of(dl);
				}
			}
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
/*
 * VoLTE, stage 2a (b1v130): the packets of the IP bearers, as they come from the CP -- each a bare IP packet, its PDP
 * channel (10 + n; which bearer is which is what this is to show) in the slot's size word's high half. Counted per
 * channel; the first ones and every SIP one (UDP or TCP port 5060) said, with their addresses. Nothing is passed on to
 * an interface yet (stage 2b).
 */
static uint32_t pdp_packets[16], pdp_bytes[16], pdp_said;

static void
pdp_packet(const char *ring, uint32_t ch, const volatile uint8_t *d, uint32_t n, uint32_t ms)
{
	char hex[3 * 48 + 1];
	uint32_t k = ch - PDP_CH_FIRST < 16 ? ch - PDP_CH_FIRST : 15;
	bool sip = false;
	char what[96] = "";

	pdp_packets[k]++;
	pdp_bytes[k] += n;
	if (data_take(ring, ch, d, n)) {
		return;         /* the internet context's: to pdp_ip0 */
	}
	if (n >= 28 && (d[0] >> 4) == 4 && d[9] == 17 && ((uint32_t)d[(d[0] & 15) * 4 + 2] << 8 | d[(d[0] & 15) * 4 + 3]) == IMS_RTP_PORT) {
		/* b1v178: the far end's RTP (or RTCP) to our media port: counted, not said */
		if (ims_rtp_in++ == 0) {
			uint32_t ihl = (d[0] & 15) * 4u;

			printf("shannon: 6: ims: call: the first RTP from the far end: %u bytes, payload type %u\n", n,
			    n > ihl + 9 ? d[ihl + 9] & 0x7f : 0);
		}
		ims_rtp_in_bytes += n;
		{
			/* b1v181: the payload of the call's codec to the plug-in (not telephone-events, not RTCP) */
			uint32_t ihl = (d[0] & 15) * 4u, ul = (uint32_t)d[ihl + 4] << 8 | d[ihl + 5];
			const volatile uint8_t *r = d + ihl + 8;

			if (ul > n - ihl) {
				ul = n - ihl;
			}
			if (ul >= 8 + 12 && (r[0] >> 6) == 2 && (r[1] & 0x7f) == voice_call.pt) {
				uint32_t h = 12 + (r[0] & 15) * 4u, pl = ul - 8;

				if ((r[0] & 0x10) && h + 4 <= pl) {
					h += 4 + ((uint32_t)r[h + 2] << 8 | r[h + 3]) * 4;
				}
				if ((r[0] & 0x20) && pl > h && r[pl - 1] <= pl - h) {
					pl -= r[pl - 1];
				}
				if (pl > h) {
					uint32_t sq = (uint32_t)r[2] << 8 | r[3];

					if (ims_rtp_seq_have && ((sq - ims_rtp_seq) & 0xffff) >= 2 && ((sq - ims_rtp_seq) & 0xffff) < 1000) {
						ims_rtp_gaps += ((sq - ims_rtp_seq) & 0xffff) - 1;
					}
					if (!ims_rtp_seq_have || ((sq - ims_rtp_seq) & 0xffff) < 0x8000) {
						ims_rtp_seq = sq;
						ims_rtp_seq_have = true;
					}

					/*
					 * b1v184: the record's "sequence" is the frame's index by its RTP timestamp (160 or 320 a
					 * frame), not the packet's: the far end's silence (DTX: a SID every 160 ms) then shows as
					 * frames with nothing, not as a buffer run dry
					 */
					uint32_t ts = (uint32_t)r[4] << 24 | (uint32_t)r[5] << 16 | (uint32_t)r[6] << 8 | r[7];

					voice_down_put(r + h, pl - h, ts / (voice_call.wide ? 320u : 160u));
					if (vdump_down < vdump_limit()) {
						vdump("dump", ++vdump_down, r[1] & 0x7fu, sq, r + h, pl - h);
					}
				}
			}
		}
		return;
	}
	if (n >= 20 && (d[0] >> 4) == 4 && (d[0] & 15) == 5 && ((d[6] & 0x20) != 0 || ((d[6] & 0x1f) | d[7]) != 0)) {
		/* b1v174: an IPv4 fragment (a big SIP message in ESP): put together, one datagram at a time, then handled */
		static uint8_t rs[4200], rs_map[4200 / 8];
		static uint32_t rs_id = ~0u, rs_src, rs_total, rs_head;
		uint32_t id = (uint32_t)d[4] << 8 | d[5], src = (uint32_t)d[12] << 24 | (uint32_t)d[13] << 16 | (uint32_t)d[14] << 8 | d[15];
		uint32_t off = (((uint32_t)d[6] & 0x1f) << 8 | d[7]) * 8, tl = (uint32_t)d[2] << 8 | d[3];
		uint32_t plen = (tl <= n ? tl : n) - 20;
		bool more = (d[6] & 0x20) != 0;

		if (id != rs_id || src != rs_src) {
			rs_id = id;
			rs_src = src;
			rs_total = 0;
			rs_head = 0;
			memset(rs_map, 0, sizeof(rs_map));
		}
		if (20 + off + plen > sizeof(rs)) {
			printf("shannon: 6: pdp: an IPv4 fragment past 4 KB (offset %u): dropped\n", off);
			return;
		}
		for (uint32_t i = 0; i < plen; i++) {
			rs[20 + off + i] = d[20 + i];
		}
		for (uint32_t b = off / 8; b < (off + plen + 7) / 8; b++) {
			rs_map[b] = 1;
		}
		if (off == 0) {
			for (uint32_t i = 0; i < 20; i++) {
				rs[i] = d[i];
			}
			rs_head = 1;
		}
		if (!more) {
			rs_total = off + plen;
		}
		if (rs_total != 0 && rs_head) {
			bool all = true;

			for (uint32_t b = 0; b < (rs_total + 7) / 8; b++) {
				all = all && rs_map[b];
			}
			if (all) {
				uint32_t t = 20 + rs_total;

				rs[2] = (uint8_t)(t >> 8);
				rs[3] = (uint8_t)t;
				rs[6] = rs[7] = 0;
				rs_id = ~0u;
				printf("shannon: 6: pdp: IPv4 fragments put together: %u bytes (proto %u)\n", t, rs[9]);
				pdp_packet(ring, ch, rs, t, ms);
			}
		}
		return;
	}
	if (n >= 20 && (d[0] >> 4) == 4 && d[9] == 50 && n >= (d[0] & 15) * 4u + 8 + 2 + 12) {
		/* ESP (b1v173): ours (SPI our spi-s) checked and opened, its UDP given to this function again */
		static uint8_t inner[4200];
		uint32_t ihl = (d[0] & 15) * 4u, spi = (uint32_t)d[ihl] << 24 | (uint32_t)d[ihl + 1] << 16 |
		    (uint32_t)d[ihl + 2] << 8 | d[ihl + 3];
		uint32_t body = n - ihl - 12;           /* the ESP header to the next header byte */
		uint8_t icv[12];

		if ((spi == IMS_SPI_S || spi == IMS_SPI_C) && ims_aka_ok && n <= sizeof(inner)) {
			for (uint32_t i = 0; i < body; i++) {
				inner[i] = d[ihl + i];
			}
			esp_icv(inner, body, icv);
			bool good = true;

			for (int i = 0; i < 12; i++) {
				good = good && icv[i] == d[ihl + body + i];
			}
			uint32_t pad = d[ihl + body - 2], nh = d[ihl + body - 1];

			ims_esp_in++;
			if (!good) {
				ims_esp_bad++;
			}
			if (nh == 17 && 8 + pad + 2 <= body) {
				uint32_t ul = body - 8 - pad - 2;

				for (uint32_t i = 0; i < ihl; i++) {
					inner[i] = d[i];
				}
				for (uint32_t i = 0; i < ul; i++) {
					inner[ihl + i] = d[ihl + 8 + i];
				}
				inner[9] = 17;
				printf("shannon: 6: pdp: ESP in, SPI %u, seq %u, %u bytes of UDP, integrity %s\n", spi,
				    (uint32_t)d[ihl + 4] << 24 | (uint32_t)d[ihl + 5] << 16 | (uint32_t)d[ihl + 6] << 8 | d[ihl + 7], ul,
				    good ? "good" : "BAD");
				pdp_packet("esp", ch, inner, ihl + ul, ms);
				return;
			}
		}
		printf("shannon: 6: pdp: ESP in, SPI %u (%s), %u bytes: not opened\n", spi, spi == IMS_SPI_S || spi == IMS_SPI_C ? "ours" : "not ours", n);
		return;
	}
	if (n >= 20 && (d[0] >> 4) == 4) {
		uint32_t ihl = (d[0] & 15) * 4u, proto = d[9];
		uint32_t sport = n >= ihl + 4 ? (uint32_t)d[ihl] << 8 | d[ihl + 1] : 0, dport = n >= ihl + 4 ? (uint32_t)d[ihl + 2] << 8 | d[ihl + 3] : 0;

		sip = (proto == 17 || (proto == 6 && n > ihl + 20)) && (sport == 5060 || dport == 5060 || dport == IMS_PORT_S ||
		    dport == IMS_PORT_C);     /* (a bare TCP SYN-ACK or RST: in hex) */
		snprintf(what, sizeof(what), "IPv4 %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u proto %u", d[12], d[13], d[14], d[15], sport, d[16],
		    d[17], d[18], d[19], dport, proto);
	} else if (n >= 40 && (d[0] >> 4) == 6) {
		uint32_t sport = n >= 44 ? (uint32_t)d[40] << 8 | d[41] : 0, dport = n >= 44 ? (uint32_t)d[42] << 8 | d[43] : 0;

		sip = (d[6] == 17 || (d[6] == 6 && n > 60)) && (sport == 5060 || dport == 5060);
		snprintf(what, sizeof(what), "IPv6 next %u, from %02x%02x:%02x%02x:..:%u to %02x%02x:%02x%02x:..:%u", d[6], d[8], d[9],
		    d[10], d[11], sport, d[24], d[25], d[26], d[27], dport);
		ims_v6_in(d, n);        /* a router advertisement: the IMS prefix (b1v144) */
	}
	if (sip) {
		/* SIP: its first line whole, then its header names only (the rest names the subscriber) */
		uint32_t at = (d[0] >> 4) == 6 ? 40u + (d[6] == 17 ? 8u : 20u) : (d[0] & 15) * 4u + (d[9] == 17 ? 8u : 20u), k = 0,
		    lines = 0;
		char line[900];
		bool keep = true, nonce = false;
		uint32_t lstart = 0, code = 0;
		bool cseq_reg = false;
		bool response = at + 4 <= n && d[at] == 'S' && d[at + 1] == 'I' && d[at + 2] == 'P' && d[at + 3] == '/';

		for (uint32_t i = at; i < n && k < sizeof(line) - 2; i++) {
			char c = (char)d[i];

			if (i + 6 <= n && d[i] == 'n' && d[i + 1] == 'o' && d[i + 2] == 'n' && d[i + 3] == 'c' && d[i + 4] == 'e' &&
			    d[i + 5] == '=') {
				nonce = true;
			}
			if (c == '\r') {
				continue;
			}
			if (c == '\n') {
				if (i + 1 < n && (d[i + 1] == '\r' || d[i + 1] == '\n')) {
					break;          /* the end of the headers */
				}
				line[k++] = '|';
				lines++;
				keep = true;
				lstart = k;
				continue;
			}
			if (lines > 0 && c == ':' && keep) {
				/*
				 * b1v168: the values of the headers that name no one (b1v167's 503 said only its names); From, To,
				 * Path, Service-Route, Contact, P-Associated-URI stay names only
				 */
				static const char *const said[] = { "Retry-After", "Warning", "Reason", "Server", "Security-Server",
					"WWW-Authenticate", "CSeq", "Require", "Unsupported", "Error-Info", "Content-Length", "Supported",
					"Expires", "Min-Expires", "P-Charging-Function-Addresses", "User-Agent", "Content-Type", "RSeq",
					"Session-Expires", "Allow", "Reason" };
				bool val = false;

				line[k] = 0;
				for (uint32_t w = 0; w < sizeof(said) / sizeof(said[0]); w++) {
					if (strcmp(line + lstart, said[w]) == 0) {
						val = true;
					}
				}
				if (strcmp(line + lstart, "CSeq") == 0) {
					for (uint32_t j = i; j + 8 <= n && d[j] != '\r' && d[j] != '\n'; j++) {
						if (memcmp((const void *)(d + j), "REGISTER", 8) == 0) {
							cseq_reg = true;
						}
					}
				}
				if (!val) {
					keep = false;
				}
			} else if (lines == 0 && c == ' ' && !response) {
				keep = false;   /* a request's method (its URI names the subscriber) */
			}
			if (keep) {
				line[k++] = (c >= 0x20 && c < 0x7f) ? c : '.';
			}
		}
		line[k] = 0;
		printf("shannon: 6: pdp: SIP from ch %u, %u bytes at %u ms: %s%s\n", ch, n, ms, line,
		    nonce ? " [a nonce in it: the AKA challenge]" : "");
		if (response && at + 12 <= n) {
			code = (uint32_t)(d[at + 8] - '0') * 100 + (uint32_t)(d[at + 9] - '0') * 10 + (uint32_t)(d[at + 10] - '0');
		}
		if (response && cseq_reg) {
			ims_reg_code = code;
		}
		if (response && cseq_reg && (code == 401 || code == 200)) {
			ims_challenged = true;      /* the REGISTER's answer: no more resends (a 503 gets the next variant) */
			if (nonce && code == 401) {
				ims_401_from(d, d + at, n - at);
				ims_nonce_from(d + at, n - at);
			}
			if (code == 200) {
				ims_registered = true;
				printf("shannon: 6: ims: REGISTERED: 200 OK to the REGISTER (VoLTE's IMS registration done)\n");
			}
		}
		if (strcmp(ring, "esp") == 0 && at < n) {
			ims_sip_in(d + at, n - at, ms);        /* b1v174: calls */
		}
	} else if (pdp_said++ < 60) {
		uint32_t m = n < 48 ? n : 48;

		hex_of(hex, d, m);
		printf("shannon: 6: pdp: %s ch %u, %u bytes at %u ms: %s;%s\n", ring, ch, n, ms, what, hex);
	}
}

/* the zerocopy multipdp DL: from our read point up to the CP's wp, each cell then given back at DL rp */
static void
mpdp_drain(uint32_t ms)
{
	static uint16_t pre_rp;
	const struct sbd_chan *c = &sbd_chans[SBD_ID_MPDP];
	uint16_t wp = ipc_word16(sbd_wp(1, SBD_ID_MPDP)), rp = ipc_word16(sbd_rp(1, SBD_ID_MPDP));

	if (zmc == NULL) {
		return;
	}
	while (pre_rp != wp && wp < c->len[1] && rp < c->len[1]) {
		uint32_t size = ipc_word(sbd_rbs[SBD_ID_MPDP][1].size_v + 4 * pre_rp);
		uint32_t cell = ipc_word(sbd_rbs[SBD_ID_MPDP][1].addr_v + 4 * pre_rp);
		uint64_t off = (uint64_t)ipc_word(cell) | (uint64_t)ipc_word(cell + 4) << 32;
		uint32_t n = size & 0xffff;

		if (off >= ZMB_OFFSET_BASE && off - ZMB_OFFSET_BASE + n <= ZMB_BYTES) {
			pdp_packet("multipdp", size >> 16, zmc + ZMB_IN_ZMC + (off - ZMB_OFFSET_BASE), n, ms);
		} else {
			printf("shannon: 6: pdp: multipdp slot %u: offset %llx outside the cells (%u bytes)\n", pre_rp, off, n);
		}
		/* the cell back to the CP, at the free end */
		uint32_t free_cell = ipc_word(sbd_rbs[SBD_ID_MPDP][1].addr_v + 4 * rp);

		ipc_set(free_cell, (uint32_t)off);
		ipc_set(free_cell + 4, (uint32_t)(off >> 32));
		rp = (uint16_t)((rp + 1) % c->len[1]);
		pre_rp = (uint16_t)((pre_rp + 1) % c->len[1]);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	ipc_set16(sbd_rp(1, SBD_ID_MPDP), rp);
}

/* one IP packet up a bearer's channel (multipdp's UL ring: size word = length | channel << 16, sbd_pio_tx) */
static bool
pdp_send_locked(uint32_t ch, const uint8_t *pkt, uint32_t length)
{
	const struct sbd_chan *c = &sbd_chans[SBD_ID_MPDP];
	uint16_t wp = ipc_word16(sbd_wp(0, SBD_ID_MPDP)), rp = ipc_word16(sbd_rp(0, SBD_ID_MPDP));

	if (wp >= c->len[0] || rp >= c->len[0] || (uint16_t)((wp + 1) % c->len[0]) == rp || length > c->size[0]) {
		static uint32_t said;

		if (said++ < 20) {
			printf("shannon: 6: pdp: no multipdp UL slot for %u bytes (wp %u rp %u)\n", length, wp, rp);
		}
		return false;
	}
	uint32_t off = ipc_word(sbd_rbs[SBD_ID_MPDP][0].addr_v + 4 * wp);

	for (uint32_t k = 0; k < length; k++) {
		cp_ipc[off + k] = pkt[k];
	}
	ipc_set(sbd_rbs[SBD_ID_MPDP][0].size_v + 4 * wp, (length & 0xffff) | ch << 16);
	__asm__ volatile ("dsb sy" ::: "memory");
	ipc_set16(sbd_wp(0, SBD_ID_MPDP), (uint16_t)((wp + 1) % c->len[0]));
	__asm__ volatile ("dsb sy" ::: "memory");
	ap2cp_msg(MASK_INT_VALID | MASK_SEND_DATA);
	return true;
}

static bool
pdp_send(uint32_t ch, const uint8_t *pkt, uint32_t length)
{
	bool ok;

	if (zmc == NULL || cp_ipc == NULL) {
		return false;
	}
	lck_mtx_lock(&pdp_tx_lock);
	ok = pdp_send_locked(ch, pkt, length);
	lck_mtx_unlock(&pdp_tx_lock);
	return ok;
}

/*
 * ---- mobile data (b1v187): the internet context and pdp_ip0 ----------------------------------------------------------
 *
 * What an iPhone's baseband stack gives Darwin: a cellular interface, pdp_ip0 (family IFNET_FAMILY_CELLULAR, type
 * IFT_CELLULAR, point to point, bare IP packets), whose address CommCenter sets and whose IPv4/DNS it tells configd; the
 * network stack and configd then route through it when there is no Wi-Fi (src/commcenter.m: data_watch()). Here:
 *  - the context, as Samsung's RIL makes the default data call (IpcTxDefinePdpContext / IpcTxSetPdpContext, as the IMS
 *    one, ims_step): cid 1, IPv4, the operator's internet APN (by the serving PLMN; empty -- the network's default --
 *    every other try), DEFINE then ACTIVATE 1 s later, sixteen seconds after SIM 1 has registered (after the IMS
 *    context's); its 0d09 gives the address, the DNS and the MTU; 0d10 {cid, 03} says it went down;
 *  - the packets: up the multipdp UL ring on the context's channel (PDP_CH_FIRST + cid - 1, the one the IMS context's
 *    numbering gives: cid 3 on 12; corrected by the first packet that comes down to our address), and what comes down to
 *    our address (any ring, any channel but the IMS one) into the stack through pdp_ip0;
 *  - kern.hakios.cellular_data_enable (RW, default 1): the user's switch (Settings, Control Center: the CommCenter
 *    stand-in writes it); 0 takes the context down. kern.hakios.cellular_data_session (RD): "UP ADDRESS DNS1 DNS2 MTU
 *    GENERATION", what the stand-in configures pdp_ip0 by.
 */
#ifndef HAKIOS_MODEM
static ifnet_t data_ifp;
static volatile bool data_up;
static uint8_t data_ip[4], data_dns[2][4];
static uint32_t data_mtu = 1500, data_ch = PDP_CH_FIRST + DATA_CID - 1, data_gen, data_state, data_at, data_tries;
static int data_enable = 1;
static char data_session[96] = "0 0.0.0.0 0.0.0.0 0.0.0.0 0 0";
static uint64_t data_in, data_out, data_in_bytes, data_out_bytes, data_dropped_out, data_dropped_in;
static bool data_ch_seen;
/*
 * b1v188: what comes down, by size (<=576, <=1280, <=1400, <=1460, <=1500, more), and TCP segments carrying data each
 * way. Run user187 (2026-11-29): every TCP connection on pdp_ip0 had its SYN answered and then nothing, the first
 * data segment (a TLS ClientHello, 517 bytes) sent again and again: 85 connections, 0 bytes in.
 */
static uint64_t data_in_size[6], data_tcp_data_in, data_tcp_data_out, data_syn_clamped;
/*
 * The MSS our SYNs offer, at most this (0: as the stack has it, MTU - 40). A path whose real MTU is under the 1500 the
 * network says drops the far end's full-size segments, and with them the ACK they carry (b1v188).
 */
static int data_mss = 1360;

SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_data_mss, CTLFLAG_RW | CTLFLAG_LOCKED, &data_mss, 0,
    "mobile data: the largest TCP MSS pdp_ip0's SYNs offer (0: unchanged)");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_data_enable, CTLFLAG_RW | CTLFLAG_LOCKED, &data_enable, 0,
    "mobile data: the user's switch (1 on, 0 off)");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_data_session, CTLFLAG_RD | CTLFLAG_LOCKED, data_session, 0,
    "mobile data: UP ADDRESS DNS1 DNS2 MTU GENERATION (pdp_ip0's)");

static void
data_publish(void)
{
	data_gen++;
	snprintf(data_session, sizeof(data_session), "%d %u.%u.%u.%u %u.%u.%u.%u %u.%u.%u.%u %u %u", data_up ? 1 : 0,
	    data_ip[0], data_ip[1], data_ip[2], data_ip[3], data_dns[0][0], data_dns[0][1], data_dns[0][2], data_dns[0][3],
	    data_dns[1][0], data_dns[1][1], data_dns[1][2], data_dns[1][3], data_mtu, data_gen);
}

/* -- pdp_ip0 -- */

/*
 * A TCP segment of ours or the far end's: counted when it carries data; a SYN of ours has its MSS option lowered to
 * data_mss (the checksum mended, RFC 1624).
 */
static void
data_tcp_seen(uint8_t *p, uint32_t len, bool out)
{
	uint32_t ihl = (p[0] & 15) * 4u, tot = (uint32_t)p[2] << 8 | p[3];

	if (p[9] != 6 || ihl < 20 || tot > len || ihl + 20 > tot || ((p[6] & 0x1f) | p[7]) != 0) {
		return;
	}
	uint8_t *t = p + ihl;
	uint32_t thl = (t[12] >> 4) * 4u;

	if (thl < 20 || ihl + thl > tot) {
		return;
	}
	if (tot > ihl + thl) {
		if (out) {
			data_tcp_data_out++;
		} else {
			data_tcp_data_in++;
		}
	}
	if (!out || !(t[13] & 0x02) || data_mss <= 0) {
		return;
	}
	for (uint32_t o = 20; o + 4 <= thl; ) {
		uint8_t kind = t[o];

		if (kind == 0) {
			break;
		}
		if (kind == 1) {
			o++;
			continue;
		}
		if (t[o + 1] < 2 || o + t[o + 1] > thl) {
			break;
		}
		if (kind == 2 && t[o + 1] == 4) {
			uint32_t was = (uint32_t)t[o + 2] << 8 | t[o + 3], want = (uint32_t)data_mss;

			if (was > want) {
				uint32_t sum = (uint32_t)(~((uint32_t)t[16] << 8 | t[17]) & 0xffff) + (~was & 0xffff) + want;

				sum = (sum & 0xffff) + (sum >> 16);
				sum = (sum & 0xffff) + (sum >> 16);
				sum = ~sum & 0xffff;
				t[o + 2] = (uint8_t)(want >> 8);
				t[o + 3] = (uint8_t)want;
				t[16] = (uint8_t)(sum >> 8);
				t[17] = (uint8_t)sum;
				data_syn_clamped++;
			}
			break;
		}
		o += t[o + 1];
	}
}

static errno_t
data_if_output(ifnet_t ifp, mbuf_t m)
{
	uint8_t buf[1600];
	size_t len = mbuf_pkthdr_len(m);
	bool ok = false;

	if (data_up && !stopped && len >= 20 && len <= sizeof(buf) && mbuf_copydata(m, 0, len, buf) == 0 && (buf[0] >> 4) == 4) {
		uint32_t af = AF_INET;

		data_tcp_seen(buf, (uint32_t)len, true);
		bpf_tap_out(ifp, DLT_NULL, m, &af, sizeof(af));
		ok = pdp_send(data_ch, buf, (uint32_t)len);
	}
	if (ok) {
		data_out++;
		data_out_bytes += len;
		ifnet_stat_increment_out(ifp, 1, (uint32_t)len, 0);
	} else {
		data_dropped_out++;     /* (IPv6 too: the context is IPv4) */
		ifnet_stat_increment_out(ifp, 0, 0, 1);
	}
	mbuf_freem(m);
	return 0;
}

static errno_t
data_if_demux(__unused ifnet_t ifp, mbuf_t m, __unused char *frame_header, protocol_family_t *protocol)
{
	while (m != NULL && mbuf_len(m) < 1) {
		m = mbuf_next(m);
	}
	if (m == NULL) {
		return ENOENT;
	}
	switch (*(const uint8_t *)mbuf_data(m) >> 4) {
	case 4:
		*protocol = PF_INET;
		return 0;
	case 6:
		*protocol = PF_INET6;
		return 0;
	default:
		*protocol = PF_UNSPEC;
		return ENOENT;
	}
}

static errno_t
data_if_add_proto(__unused ifnet_t ifp, protocol_family_t protocol, __unused const struct ifnet_demux_desc *demux,
    __unused u_int32_t count)
{
	return protocol == PF_INET || protocol == PF_INET6 ? 0 : ENOPROTOOPT;
}

static errno_t
data_if_del_proto(__unused ifnet_t ifp, __unused protocol_family_t protocol)
{
	return 0;
}

static errno_t
data_if_ioctl(ifnet_t ifp, u_long command, void *data)
{
	switch (command) {
	case SIOCSIFADDR:
	case SIOCAIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		return 0;
	case SIOCSIFFLAGS:
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	case SIOCSIFMTU:
		ifnet_set_mtu(ifp, ((struct ifreq *)data)->ifr_mtu);
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

static errno_t
data_proto_input(ifnet_t ifp, protocol_family_t protocol, mbuf_t m, __unused char *frame_header)
{
	mbuf_pkthdr_setrcvif(m, ifp);
	if (proto_input(protocol, m) != 0) {
		mbuf_freem(m);
	}
	return 0;
}

static errno_t
data_proto_pre_output(__unused ifnet_t ifp, protocol_family_t protocol, __unused mbuf_t *m, __unused const struct sockaddr *dest,
    __unused void *route, char *frame_type, __unused char *link_layer_dest)
{
	*(protocol_family_t *)(void *)frame_type = protocol;
	return 0;
}

static errno_t
data_plumb(ifnet_t ifp, protocol_family_t protocol)
{
	struct ifnet_attach_proto_param proto;
	errno_t error;

	bzero(&proto, sizeof(proto));
	proto.input = data_proto_input;
	proto.pre_output = data_proto_pre_output;
	error = ifnet_attach_protocol(ifp, protocol, &proto);
	return error == EEXIST ? 0 : error;
}

static void
data_unplumb(ifnet_t ifp, protocol_family_t protocol)
{
	(void)ifnet_detach_protocol(ifp, protocol);
}

static void
data_if_make(void)
{
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.uniqueid = "hakios-pdp0",
		.uniqueid_len = 11,
		.name = "pdp_ip",
		.unit = 0,
		.family = IFNET_FAMILY_CELLULAR,
		.type = IFT_CELLULAR,
		.output = data_if_output,
		.demux = data_if_demux,
		.add_proto = data_if_add_proto,
		.del_proto = data_if_del_proto,
		.ioctl = data_if_ioctl,
	};
	ifnet_t ifp;
	errno_t error;

	if (data_ifp != NULL) {
		return;
	}
	(void)proto_register_plumber(PF_INET, IFNET_FAMILY_CELLULAR, data_plumb, data_unplumb);
	(void)proto_register_plumber(PF_INET6, IFNET_FAMILY_CELLULAR, data_plumb, data_unplumb);
	error = ifnet_allocate_extended(&init, &ifp);
	if (error != 0) {
		printf("shannon: 6: data: pdp_ip0 not made (ifnet_allocate_extended %d)\n", error);
		return;
	}
	ifnet_set_mtu(ifp, data_mtu);
	ifnet_set_flags(ifp, IFF_MULTICAST | IFF_POINTOPOINT, 0xffff);
	error = ifnet_attach(ifp, NULL);
	if (error != 0) {
		printf("shannon: 6: data: pdp_ip0 not attached (%d)\n", error);
		ifnet_release(ifp);
		return;
	}
	bpfattach(ifp, DLT_NULL, 0);
	ifnet_set_flags(ifp, IFF_RUNNING, IFF_RUNNING);
	data_ifp = ifp;
	printf("shannon: 6: data: pdp_ip0 attached (cellular, point to point, MTU %u)\n", data_mtu);
}

/* a packet the CP has given us: the internet context's if it is to its address (not on the IMS context's channel) */
static bool
data_take(const char *ring, uint32_t ch, const volatile uint8_t *d, uint32_t n)
{
	uint8_t buf[1600];
	mbuf_t m = NULL;
	unsigned int chunks = 1;

	if (data_ifp == NULL || !data_up || n < 20 || (d[0] >> 4) != 4 || ch == ims_ch || strcmp(ring, "esp") == 0 ||
	    d[16] != data_ip[0] || d[17] != data_ip[1] || d[18] != data_ip[2] || d[19] != data_ip[3]) {
		return false;
	}
	if (ch != data_ch || !data_ch_seen) {
		printf("shannon: 6: data: the context's packets come down channel %u (%s; sent up %u until now)\n", ch, ring,
		    data_ch);
		data_ch = ch;
		data_ch_seen = true;
	}
	if (n > sizeof(buf) || mbuf_allocpacket(MBUF_DONTWAIT, n, &chunks, &m) != 0) {
		data_dropped_in++;
		return true;
	}
	for (uint32_t k = 0; k < n; k++) {
		buf[k] = d[k];
	}
	data_in_size[n <= 576 ? 0 : n <= 1280 ? 1 : n <= 1400 ? 2 : n <= 1460 ? 3 : n <= 1500 ? 4 : 5]++;
	data_tcp_seen(buf, n, false);
	if (mbuf_copyback(m, 0, n, buf, MBUF_DONTWAIT) != 0) {
		mbuf_freem(m);
		data_dropped_in++;
		return true;
	}
	mbuf_pkthdr_setrcvif(m, data_ifp);
	mbuf_pkthdr_setheader(m, mbuf_data(m));
	{
		uint32_t af = AF_INET;
		struct ifnet_stat_increment_param stats = { .packets_in = 1, .bytes_in = n };

		bpf_tap_in(data_ifp, DLT_NULL, m, &af, sizeof(af));
		data_in++;
		data_in_bytes += n;
		ifnet_input(data_ifp, m, &stats);
	}
	return true;
}

/* 0d09 for cid 1: {cid, flags, ?, IPv4 at +3, DNS at +7 and +11, ..., MTU u16 at +152} */
static void
data_ipconfig(const volatile uint8_t *d, uint32_t n)
{
	uint32_t mtu = n >= 154 ? (uint32_t)d[152] | (uint32_t)d[153] << 8 : 0;

	for (int k = 0; k < 4; k++) {
		data_ip[k] = d[3 + k];
		data_dns[0][k] = d[7 + k];
		data_dns[1][k] = d[11 + k];
	}
	data_mtu = mtu >= 576 && mtu <= 1500 ? mtu : 1500;
	data_up = data_ip[0] != 0 && data_state >= 1 && data_state <= 3;
	printf("shannon: 6: data: cid %u up: address %u.%u.%u.%u, DNS %u.%u.%u.%u and %u.%u.%u.%u, MTU %u (flags %02x)%s\n", d[0],
	    data_ip[0], data_ip[1], data_ip[2], data_ip[3], data_dns[0][0], data_dns[0][1], data_dns[0][2], data_dns[0][3],
	    data_dns[1][0], data_dns[1][1], data_dns[1][2], data_dns[1][3], data_mtu, d[1], data_up ? "" : " (not asked for: kept down)");
	if (data_up) {
		data_ch_seen = false;
		data_if_make();
		if (data_ifp != NULL) {
			ifnet_set_mtu(data_ifp, data_mtu);
		}
	}
	data_publish();
}

/* 0d10 for cid 1: {cid, state (01 activated, 03 deactivated), cause} */
static void
data_state_noti(const volatile uint8_t *d, uint32_t n)
{
	printf("shannon: 6: data: cid %u %s (cause %02x)\n", d[0], d[1] == 1 ? "activated" : d[1] == 3 ? "deactivated" : "?",
	    n >= 3 ? d[2] : 0);
	if (d[1] == 3 && data_up) {
		data_up = false;
		data_publish();
	}
}

static const char *
data_apn(void)
{
	/* the operators' internet APNs (Samsung's apns-conf); others: empty, the network's default */
	static const struct { const char *plmn, *apn; } apns[] = {
		{ "45204", "v-internet" }, { "45201", "m-wap" }, { "45202", "m3-world" }, { "45205", "internet" },
	};

	for (unsigned k = 0; k < sizeof(apns) / sizeof(apns[0]); k++) {
		if (strcmp(cells[0].plmn, apns[k].plmn) == 0) {
			return apns[k].apn;
		}
	}
	return "";
}

static void
data_step(uint32_t ms)
{
	static uint32_t since, said_at;
	static uint64_t said_in, said_out;
	uint8_t act[241] = { 1, DATA_CID };

	if (!cells[0].registered || (cells[0].radio != 8 && cells[0].radio != 5)) {
		since = 0;
		return;
	}
	if (since == 0) {
		since = ms ? ms : 1;
	}
	if (ms - since < 16000) {
		return;
	}
	if (data_up && ms - said_at >= 60000 && (data_in != said_in || data_out != said_out)) {
		said_at = ms;
		said_in = data_in;
		said_out = data_out;
		printf("shannon: 6: data: pdp_ip0 so far: %llu packets in (%llu bytes), %llu out (%llu bytes); dropped %llu out, "
		    "%llu in; channel %u\n", data_in, data_in_bytes, data_out, data_out_bytes, data_dropped_out, data_dropped_in,
		    data_ch);
		printf("shannon: 6: data: down by size: %llu <=576, %llu <=1280, %llu <=1400, %llu <=1460, %llu <=1500, %llu more; "
		    "TCP segments with data: %llu in, %llu out; SYNs' MSS lowered to %d: %llu\n", data_in_size[0], data_in_size[1],
		    data_in_size[2], data_in_size[3], data_in_size[4], data_in_size[5], data_tcp_data_in, data_tcp_data_out,
		    data_mss, data_syn_clamped);
	}
	switch (data_state) {
	case 0: {
		uint32_t wait = data_tries == 0 ? 0 : data_tries < 6 ? 10000 * data_tries : 60000;

		if (!data_enable || sms_pause_data || ms - data_at < wait) {
			return;
		}
		const char *apn = (data_tries & 1) ? "" : data_apn();
		uint8_t d[142] = { 1, DATA_CID, 2 };

		memcpy(d + 3, apn, strlen(apn));
		d[0x94 - 7] = 1;        /* "add nw_apn", as the RIL sets for all but the emergency APN */
		printf("shannon: 6: data: DEFINE_PDP_CONTEXT cid %u, APN \"%s\", IPv4 (try %u)\n", DATA_CID, apn, data_tries + 1);
		fmt_send(0x0d, 0x01, 0x03, d, sizeof(d));
		data_tries++;
		data_at = ms;
		data_state = 1;
		break;
	}
	case 1:
		if (ms - data_at >= 1000) {
			printf("shannon: 6: data: PDP_CONTEXT SET: activate cid %u\n", DATA_CID);
			fmt_send(0x0d, 0x04, 0x03, act, sizeof(act));
			data_at = ms;
			data_state = 2;
		}
		break;
	case 2:
		if (data_up) {
			data_tries = 0;
			data_state = 3;
		} else if (ms - data_at >= 15000) {
			printf("shannon: 6: data: cid %u gave no address in 15 s: again later\n", DATA_CID);
			data_at = ms;
			data_state = 0;
		}
		break;
	case 3:
		if (!data_enable || sms_pause_data) {
			act[0] = 0;
			printf("shannon: 6: data: %s: deactivate cid %u\n", sms_pause_data ? "an SMS to send" : "switched off", DATA_CID);
			fmt_send(0x0d, 0x04, 0x03, act, sizeof(act));
			data_up = false;
			data_publish();
			data_at = ms;
			data_state = 4;
		} else if (!data_up) {
			printf("shannon: 6: data: cid %u went down: up again\n", DATA_CID);
			data_tries = 1;
			data_at = ms;
			data_state = 0;
		}
		break;
	case 4:
		if (data_enable && !sms_pause_data && ms - data_at >= 3000) {
			data_tries = 0;
			data_state = 0;
		}
		break;
	}
}
static bool
data_busy(void)
{
	return data_up || data_state == 1 || data_state == 2;
}
#else
static bool
data_busy(void)
{
	return false;
}

static bool
data_take(__unused const char *ring, __unused uint32_t ch, __unused const volatile uint8_t *d, __unused uint32_t n)
{
	return false;
}

static __unused void
data_ipconfig(__unused const volatile uint8_t *d, __unused uint32_t n)
{
}

static __unused void
data_state_noti(__unused const volatile uint8_t *d, __unused uint32_t n)
{
}

static void
data_step(__unused uint32_t ms)
{
}
#endif

static void
sbd_drain(uint32_t ms)
{
	pktproc_drain(ms);      /* first, as ipc_rx_func */
	mpdp_drain(ms);
	for (uint32_t i = 0; i < SBD_CHANNELS - 1; i++) {          /* (multipdp: mpdp_drain, its DL is zerocopy) */
		const struct sbd_chan *c = &sbd_chans[i];
		uint16_t rp = ipc_word16(sbd_rp(1, i)), wp = ipc_word16(sbd_wp(1, i));

		if (i == SBD_ID_MPDP_HI) {
			/* bare IP packets, not SIPC5 frames: one a slot */
			while (rp != wp && rp < c->len[1] && wp < c->len[1]) {
				uint32_t off = ipc_word(sbd_rbs[i][1].addr_v + 4 * rp), size = ipc_word(sbd_rbs[i][1].size_v + 4 * rp);
				uint32_t n = size & 0xffff;

				if (n <= c->size[1] && off + n <= CP_IPC_BYTES) {
					pdp_packet("hiprio", size >> 16, cp_ipc + off, n, ms);
				}
				rp = (uint16_t)((rp + 1) % c->len[1]);
			}
			ipc_set16(sbd_rp(1, i), rp);
			continue;
		}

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
/*
 * VoLTE, stage 1 (b1v128): the IMS PDN. An LTE phone has VoLTE only over a second data bearer of its own, to the APN
 * "ims", whose network answer names the P-CSCF that SIP registers with (stage 3). Samsung's RIL makes it with two
 * IPC_GPRS messages (libsec-ril.so, IpcProtocol41Data::IpcTxDefinePdpContext and ::IpcTxSetPdpContext, read from
 * their code):
 *   0d01 DEFINE_PDP_CONTEXT, SET, 149 bytes: {1 enable, cid, PDP type (2 IPv4; the RIL's table gives 4, 5, 6 for its
 *        other protocols), the APN (at most 101 bytes, NUL-padded), the rest 0}
 *   0d04 PDP_CONTEXT, SET, 248 bytes: {1 activate, cid, a u32 of flags (bit 0 user name at +6, bit 1 password at +106,
 *        bit 4 the authentication byte at +238: none here), the rest 0}
 * Ten seconds after SIM 1 is registered on LTE: DEFINE, ACTIVATE one second
 * later, PDP_CONTEXT GET five seconds after that. Every IPC 0d answer is logged in full (sbd_frame), which is where its
 * address, DNS and P-CSCF are to be read. Boot-args: s10_ims=0 never; s10_ims_cid=N (default 3); s10_ims_type=N (2).
 */
#ifndef HAKIOS_MODEM
/*
 * IPC_GPRS_IP_CONFIGURATION (0d09), as b1v129-b1v130 read it: {cid, flags (0x01 the address, 0x20 the P-CSCFs), ?,
 * the IPv4 address at +3, 16 bytes at +7 (DNS: none on "ims"), the P-CSCFs' IPv4 addresses at +23 and +27, ...,
 * the MTU (u16) at +152}. b1v130, Viettel: 30.54.42.207, P-CSCF 10.196.64.86 and 10.196.64.85, MTU 1500.
 */
static uint8_t ims_cid = 3, ims_ip[4], ims_pcscf[2][4];
/*
 * IPv6: libsec-ril's IpcRxIpConfiguration (b1v167, from its code): the flags a u16 at +1 (bit 6 the IPv6 address,
 * bit 13 the MTU); the IPv6 address at +35 (DataLink +32), the IPv6 DNS at +99/+115 (DataLink +48/+64, what
 * ResetIpv6DnsAddresses clears), the P-CSCFs: IPv4 at +23/+27/+31 (DataLink +96..), IPv6 at +51/+67/+83 (DataLink
 * +128.., ResetPcscfv6Addresses). b1v143-b1v166 took the DNS (2402:800:20ff:2056::1, :9999::1 -- the very DNS
 * Android's v-internet context lists) for P-CSCFs: their REGISTERs went to DNS servers.
 */
static uint8_t ims_pcscf6[2][16], ims_dns6[2][16], ims_ip6[16], ims_ll6[16], ims_ra[128];
static uint32_t ims_ra_n, ims_reg6_sent, ims_cfg_n;
static uint8_t ims_cfg[192];
static bool ims_have6;
static bool ims_up;

static uint8_t inet_cid, inet_ip[4], inet_dns[2][4], ims_dns[2][4];

static void
ims_ipconfig(const volatile uint8_t *d, uint32_t n)
{
	if (n >= 15 && d[0] == DATA_CID) {
		data_ipconfig(d, n);
		return;
	}
	if (n >= 31 && d[0] != ims_cid) {
		/* another context's (b1v140: the attach's, cid 0x14, asked for): its address and DNS, for the UDP test */
		inet_cid = d[0];
		for (int k = 0; k < 4; k++) {
			inet_ip[k] = d[3 + k];
			inet_dns[0][k] = d[7 + k];
			inet_dns[1][k] = d[11 + k];
		}
		printf("shannon: 6: pdp: cid %u: address %u.%u.%u.%u, DNS %u.%u.%u.%u and %u.%u.%u.%u (flags %02x)\n", d[0],
		    inet_ip[0], inet_ip[1], inet_ip[2], inet_ip[3], inet_dns[0][0], inet_dns[0][1], inet_dns[0][2], inet_dns[0][3],
		    inet_dns[1][0], inet_dns[1][1], inet_dns[1][2], inet_dns[1][3], d[1]);
		return;
	}
	if (n < 31 || d[0] != ims_cid) {
		return;
	}
	for (int k = 0; k < 4; k++) {
		ims_ip[k] = d[3 + k];
		ims_dns[0][k] = d[7 + k];       /* flags 0x02/0x04: the DNS (b1v140: 203.113.131.6 and .5) */
		ims_dns[1][k] = d[11 + k];
		ims_pcscf[0][k] = d[23 + k];
		ims_pcscf[1][k] = d[27 + k];
	}
	ims_up = (d[1] & 0x01) != 0 || (d[2] & 0x01) != 0;      /* (d[2] bit 0: an IPv6 part, b1v149 0x23) */
	ims_deactivating = 0;
	if (d[2] & 0x01) {
		/* b1v154: the whole IP configuration kept, to find the IPv6 interface id or address in it (said each 30 s) */
		ims_cfg_n = n < sizeof(ims_cfg) ? n : sizeof(ims_cfg);
		for (uint32_t k = 0; k < ims_cfg_n; k++) {
			ims_cfg[k] = d[k];
		}
	}
	if (n >= 51 && (d[1] & 0x40) && (d[35] & 0xe0) == 0x20) {
		/*
		 * b1v154 (PDP type 5): our own global IPv6 address is in it, at +35 (2401:d800:..., Viettel's), the P-CSCFs at
		 * +99/+115 -- no router advertisement needed; the link-local address from its interface id
		 */
		char a6[48];

		for (int k = 0; k < 16; k++) {
			ims_ip6[k] = d[35 + k];
		}
		memset(ims_ll6, 0, 16);
		ims_ll6[0] = 0xfe;
		ims_ll6[1] = 0x80;
		for (int k = 8; k < 16; k++) {
			ims_ll6[k] = ims_ip6[k];
		}
		ims_have6 = true;
		ip6_str(a6, sizeof(a6), ims_ip6);
		printf("shannon: 6: ims: cid %u IPv6 address %s (from 0d09)\n", d[0], a6);
	}
	if (n >= 131) {
		char a[48], b[48];

		for (int k = 0; k < 16; k++) {
			ims_pcscf6[0][k] = d[51 + k];
			ims_pcscf6[1][k] = d[67 + k];
			ims_dns6[0][k] = d[99 + k];
			ims_dns6[1][k] = d[115 + k];
		}
		if (ims_pcscf6[0][0] != 0) {
			ip6_str(a, sizeof(a), ims_pcscf6[0]);
			ip6_str(b, sizeof(b), ims_pcscf6[1]);
			printf("shannon: 6: ims: cid %u IPv6 P-CSCF %s and %s (0d09 +51/+67)\n", d[0], a, b);
		}
		if (ims_dns6[0][0] != 0) {
			ip6_str(a, sizeof(a), ims_dns6[0]);
			ip6_str(b, sizeof(b), ims_dns6[1]);
			printf("shannon: 6: ims: cid %u IPv6 DNS %s and %s (0d09 +99/+115; flags %02x%02x)\n", d[0], a, b, d[2], d[1]);
		}
	}
	printf("shannon: 6: ims: cid %u up: address %u.%u.%u.%u, P-CSCF %u.%u.%u.%u and %u.%u.%u.%u (flags %02x), MTU %u\n", d[0],
	    ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], ims_pcscf[0][0], ims_pcscf[0][1], ims_pcscf[0][2], ims_pcscf[0][3],
	    ims_pcscf[1][0], ims_pcscf[1][1], ims_pcscf[1][2], ims_pcscf[1][3], d[1], n >= 154 ? (uint32_t)d[152] | (uint32_t)d[153] << 8 : 0);
}

static uint16_t
ip_sum(const uint8_t *p, uint32_t n)
{
	uint32_t sum = 0;

	for (uint32_t k = 0; k + 1 < n; k += 2) {
		sum += (uint32_t)p[k] << 8 | p[k + 1];
	}
	if (n & 1) {
		sum += (uint32_t)p[n - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

/* an IPv4 header for `payload` bytes of `proto` from the IMS address to `to` */
static uint32_t
ip4_head(uint8_t *p, uint8_t proto, const uint8_t to[4], uint32_t payload)
{
	static uint16_t id = 0x4b00;
	uint32_t total = 20 + payload;
	uint16_t sum;

	memset(p, 0, 20);
	p[0] = 0x45;
	p[2] = (uint8_t)(total >> 8);
	p[3] = (uint8_t)total;
	p[4] = (uint8_t)(++id >> 8);
	p[5] = (uint8_t)id;
	p[6] = 0x40;                    /* don't fragment */
	p[8] = 64;
	p[9] = proto;
	memcpy(p + 12, ims_ip, 4);
	memcpy(p + 16, to, 4);
	sum = ip_sum(p, 20);
	p[10] = (uint8_t)(sum >> 8);
	p[11] = (uint8_t)sum;
	return 20;
}

/*
 * A UDP or TCP checksum, over the pseudo header and the segment, for a packet ip4_head() began. b1v131-b1v133 sent
 * UDP with none (0, which IPv4 allows) and nothing came back from the P-CSCF; a network's firewalls may drop those.
 */
static void
l4_sum(uint8_t *pkt)
{
	uint32_t total = (uint32_t)pkt[2] << 8 | pkt[3], n = total - 20, sum = 0;
	uint8_t *seg = pkt + 20;
	uint32_t at = pkt[9] == 17 ? 6 : 16;     /* where its checksum goes: UDP 6, TCP 16 */

	seg[at] = seg[at + 1] = 0;
	for (uint32_t k = 12; k < 20; k += 2) {
		sum += (uint32_t)pkt[k] << 8 | pkt[k + 1];
	}
	sum += pkt[9];
	sum += n;
	for (uint32_t k = 0; k + 1 < n; k += 2) {
		sum += (uint32_t)seg[k] << 8 | seg[k + 1];
	}
	if (n & 1) {
		sum += (uint32_t)seg[n - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	sum = ~sum & 0xffff;
	if (sum == 0 && pkt[9] == 17) {
		sum = 0xffff;
	}
	seg[at] = (uint8_t)(sum >> 8);
	seg[at + 1] = (uint8_t)sum;
}

/*
 * VoLTE over IPv6 (b1v144). Viettel's IMS context, IPv4v6 at last (b1v143: PDP type 6, not 3), gives IPv6 P-CSCFs and
 * no IPv6 address: the address is the router advertisement's /64 prefix and our own interface id (SLAAC, 3GPP 29.061),
 * so a router solicitation from fe80::<id> first. Then UDP SIP to [P-CSCF]:5060.
 */
static void
l6_sum(uint8_t *pkt)
{
	uint32_t n = (uint32_t)pkt[4] << 8 | pkt[5], sum = 0;
	uint8_t *seg = pkt + 40;
	uint32_t at = pkt[6] == 17 ? 6 : pkt[6] == 58 ? 2 : 16;

	seg[at] = seg[at + 1] = 0;
	for (uint32_t k = 8; k < 40; k += 2) {
		sum += (uint32_t)pkt[k] << 8 | pkt[k + 1];
	}
	sum += pkt[6];
	sum += n;
	for (uint32_t k = 0; k + 1 < n; k += 2) {
		sum += (uint32_t)seg[k] << 8 | seg[k + 1];
	}
	if (n & 1) {
		sum += (uint32_t)seg[n - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	sum = ~sum & 0xffff;
	if (sum == 0 && pkt[6] == 17) {
		sum = 0xffff;
	}
	seg[at] = (uint8_t)(sum >> 8);
	seg[at + 1] = (uint8_t)sum;
}

static void
ip6_head(uint8_t *p, uint8_t next, const uint8_t from[16], const uint8_t to[16], uint32_t payload, uint8_t hops)
{
	memset(p, 0, 40);
	p[0] = 0x60;
	p[4] = (uint8_t)(payload >> 8);
	p[5] = (uint8_t)payload;
	p[6] = next;
	p[7] = hops;
	memcpy(p + 8, from, 16);
	memcpy(p + 24, to, 16);
}

static void
ip6_str(char *o, size_t n, const uint8_t a[16])
{
	snprintf(o, n, "%x:%x:%x:%x:%x:%x:%x:%x", a[0] << 8 | a[1], a[2] << 8 | a[3], a[4] << 8 | a[5], a[6] << 8 | a[7],
	    a[8] << 8 | a[9], a[10] << 8 | a[11], a[12] << 8 | a[13], a[14] << 8 | a[15]);
}

/* our link-local address: fe80::<IPv4 address as the id> (the network gave no id in 0d09) */
static void
ims_ll6_make(void)
{
	memset(ims_ll6, 0, 16);
	ims_ll6[0] = 0xfe;
	ims_ll6[1] = 0x80;
	ims_ll6[8] = 0x02;      /* not all zero: some routers drop the ::/64 id */
	memcpy(ims_ll6 + 12, ims_ip, 4);
	if (ims_ip[0] == 0) {
		ims_ll6[15] = 1;        /* (IPv6 only, b1v154: no IPv4 address for the id) */
	}
}

static void
ims_rs(void)
{
	static const uint8_t routers[16] = { 0xff, 0x02, [15] = 2 };
	uint8_t pkt[48];

	ims_ll6_make();
	memset(pkt, 0, sizeof(pkt));
	ip6_head(pkt, 58, ims_ll6, routers, 8, 255);
	pkt[40] = 133;                                  /* router solicitation */
	l6_sum(pkt);
	pdp_send(ims_ch, pkt, 48);
	static bool shown;
	char hex[3 * 48 + 1];

	hex_of(hex, pkt, shown ? 0 : 48);
	shown = true;
	printf("shannon: 6: ims: IPv6 router solicitation up ch %u%s%s\n", ims_ch, hex[0] ? ":" : "", hex);
}

static void
ims_echo6(const uint8_t to[16])
{
	uint8_t pkt[56];

	memset(pkt, 0, sizeof(pkt));
	ip6_head(pkt, 58, ims_ip6, to, 16, 64);
	pkt[40] = 128;
	pkt[44] = 0x48;
	pkt[45] = 0x36;
	pkt[47] = 1;
	memcpy(pkt + 48, "hakios!!", 8);
	l6_sum(pkt);
	pdp_send(ims_ch, pkt, 56);
}

/* from pdp_packet: an IPv6 packet down the IMS channel */
static void
ims_v6_in(const volatile uint8_t *d, uint32_t n)
{
	if (n < 48 || d[6] != 58) {
		return;
	}
	if (d[40] == 134) {
		/* b1v149 read "/0": the whole advertisement kept, said with each 30 s summary (ims_ra_say) */
		ims_ra_n = n < sizeof(ims_ra) ? n : sizeof(ims_ra);
		for (uint32_t k = 0; k < ims_ra_n; k++) {
			ims_ra[k] = d[k];
		}
		/* b1v166: all of it at once, 32 bytes a line (b1v149's "/0" was never seen whole) */
		for (uint32_t at = 0; at < ims_ra_n; at += 32) {
			char hex[3 * 32 + 1];

			hex_of(hex, ims_ra + at, ims_ra_n - at < 32 ? ims_ra_n - at : 32);
			printf("shannon: 6: ims: IPv6 router advertisement (%u bytes) +%u:%s\n", n, at, hex);
		}
		/* router advertisement: the prefix information option (3, 4 x 8 bytes) */
		for (uint32_t at = 56; at + 8 <= n && d[at + 1] != 0; at += d[at + 1] * 8u) {
			printf("shannon: 6: ims: RA option %u, %u x 8 bytes, at +%u\n", d[at], d[at + 1], at);
			if (d[at] == 3 && d[at + 1] == 4 && at + 32 <= n && (d[at + 2] == 0 || (d[at + 16] | d[at + 17]) == 0)) {
				printf("shannon: 6: ims: RA prefix /%u starting %02x%02x: not a prefix to make an address from\n", d[at + 2],
				    d[at + 16], d[at + 17]);
				continue;
			}
			if (d[at] == 3 && d[at + 1] == 4 && at + 32 <= n) {
				char a[48];

				if (ims_ll6[0] == 0) {
					ims_ll6_make();
				}
				for (int k = 0; k < 8; k++) {
					ims_ip6[k] = d[at + 16 + k];
					ims_ip6[8 + k] = ims_ll6[8 + k];
				}
				ims_have6 = true;
				ip6_str(a, sizeof(a), ims_ip6);
				printf("shannon: 6: ims: IPv6 router advertisement: prefix /%u, our address %s\n", d[at + 2], a);
			}
		}
	} else if (d[40] == 135 && n >= 64) {
		/* neighbour solicitation for us: the advertisement back (solicited, override) */
		uint8_t pkt[72], from[16], target[16];

		for (int k = 0; k < 16; k++) {
			from[k] = d[8 + k];
			target[k] = d[48 + k];
		}
		if (memcmp(target, ims_ip6, 16) != 0 && memcmp(target, ims_ll6, 16) != 0) {
			return;
		}
		memset(pkt, 0, sizeof(pkt));
		ip6_head(pkt, 58, target, from, 24, 255);
		pkt[40] = 136;
		pkt[44] = 0x60;
		memcpy(pkt + 48, target, 16);
		l6_sum(pkt);
		pdp_send(ims_ch, pkt, 64);
		printf("shannon: 6: ims: IPv6 neighbour solicitation answered\n");
	} else if (d[40] == 128 && n >= 48) {
		/* echo request: the reply */
		uint8_t pkt[128], from[16], self[16];
		uint32_t len = n < sizeof(pkt) ? n : sizeof(pkt);

		for (uint32_t k = 0; k < len; k++) {
			pkt[k] = d[k];
		}
		memcpy(from, pkt + 8, 16);
		memcpy(self, pkt + 24, 16);
		memcpy(pkt + 8, self, 16);
		memcpy(pkt + 24, from, 16);
		pkt[40] = 129;
		pkt[4] = (uint8_t)((len - 40) >> 8);
		pkt[5] = (uint8_t)(len - 40);
		l6_sum(pkt);
		pdp_send(ims_ch, pkt, len);
	}
}

/*
 * VoLTE, stage 3b (b1v134): is SIP over TCP open on the P-CSCF? A SYN to its 5060 from 5060: a SYN-ACK or a RST in
 * the packet log says (pdp_packet logs both), no answer says a firewall.
 */
static void
ims_tcp_syn(uint32_t ch, uint16_t port)
{
	static uint32_t isn = 0x48616b00;
	uint8_t pkt[44];
	uint8_t *tcp = pkt + 20;

	memset(pkt, 0, sizeof(pkt));
	tcp[0] = 40000 >> 8;            /* from 40000 (b1v139), not 5060 */
	tcp[1] = 40000 & 0xff;
	tcp[2] = (uint8_t)(port >> 8);
	tcp[3] = (uint8_t)port;
	isn += 0x10000;
	tcp[4] = (uint8_t)(isn >> 24);
	tcp[5] = (uint8_t)(isn >> 16);
	tcp[6] = (uint8_t)(isn >> 8);
	tcp[7] = (uint8_t)isn;
	tcp[12] = 6 << 4;               /* 24 bytes: the MSS option */
	tcp[13] = 0x02;                 /* SYN */
	tcp[14] = 0xff;
	tcp[15] = 0xff;
	tcp[20] = 2;
	tcp[21] = 4;
	tcp[22] = 1400 >> 8;
	tcp[23] = 1400 & 0xff;
	ip4_head(pkt, 6, ims_pcscf[0], 24);
	l4_sum(pkt);
	pdp_send(ch, pkt, 44);
	{
		/* once: the bytes, to check the headers and sums off the phone (b1v137) */
		static bool said;
		char hex[3 * 44 + 1];

		if (!said) {
			said = true;
			hex_of(hex, pkt, 44);
			printf("shannon: 6: ims: the TCP SYN as sent:%s\n", hex);
		}
	}
}

/*
 * Does UDP leave the CP at all? (b1v135) Small UDP packets to the P-CSCF's 5060 with TTL 1, 2 and 3: a router's ICMP
 * time-exceeded (type 11, logged by pdp_packet) says the network forwards them and the silence is the P-CSCF's.
 */
static void
ims_udp_trace(uint32_t ch)
{
	for (uint8_t ttl = 1; ttl <= 3; ttl++) {
		uint8_t pkt[40];
		uint8_t *udp = pkt + 20;
		uint16_t sum;

		memset(pkt, 0, sizeof(pkt));
		udp[0] = 0x13;
		udp[1] = 0xc4;
		udp[2] = 0x13;
		udp[3] = 0xc4;
		udp[5] = 20;
		memcpy(udp + 8, "hakios-ttl-0", 12);
		udp[19] = (uint8_t)('0' + ttl);
		ip4_head(pkt, 17, ims_pcscf[0], 20);
		pkt[8] = ttl;
		pkt[10] = pkt[11] = 0;
		sum = ip_sum(pkt, 20);
		pkt[10] = (uint8_t)(sum >> 8);
		pkt[11] = (uint8_t)sum;
		l4_sum(pkt);
		pdp_send(ch, pkt, 40);
	}
}

/*
 * Does the CP pass UDP at all? (b1v140) On the attach's context (internet), from its own address: an echo and a DNS
 * query (UDP 53, "google.com" A) to its DNS (8.8.8.8 if it has none), on channels 10 to 30 -- which one is cid 0x14's is
 * not known (cid 3's is 12 = 10 + cid - 1, so 29 is the guess); the ids say the channel (0x49cc, 0x4acc).
 */
static void
inet_probe(void)
{
	static const uint8_t google[4] = { 8, 8, 8, 8 };
	const uint8_t *to = inet_dns[0][0] != 0 ? inet_dns[0] : google;
	uint8_t keep[4];

	uint32_t first = PDP_CH_FIRST, last = 30;

	memcpy(keep, ims_ip, 4);
	if (inet_ip[0] == 0) {
		/* no answer for the attach's context: the IMS context's own DNS then, up its channel (b1v141) */
		/* the network gives the IMS context its DNS only at times (b1v140 flags 27: 203.113.131.6 and .5; b1v141 21:
		 * none): that one otherwise */
		static const uint8_t seen_dns[4] = { 203, 113, 131, 6 };

		to = ims_dns[0][0] != 0 ? ims_dns[0] : seen_dns;
		memcpy(inet_ip, ims_ip, 4);
		first = last = ims_ch;
	}
	memcpy(ims_ip, inet_ip, 4);             /* ip4_head() sends from ims_ip */
	for (uint32_t ch = first; ch <= last; ch++) {
		uint8_t pkt[64];
		uint8_t *icmp = pkt + 20, *udp = pkt + 20;
		static const uint8_t q[] = { 0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 6, 'g', 'o', 'o', 'g', 'l', 'e', 3, 'c', 'o', 'm', 0,
			0, 1, 0, 1 };
		uint16_t sum;

		memset(pkt, 0, sizeof(pkt));
		icmp[0] = 8;
		icmp[4] = 0x49;
		icmp[5] = (uint8_t)ch;
		icmp[7] = 1;
		memcpy(icmp + 8, "hakios!!", 8);
		sum = ip_sum(icmp, 16);
		icmp[2] = (uint8_t)(sum >> 8);
		icmp[3] = (uint8_t)sum;
		ip4_head(pkt, 1, to, 16);
		pdp_send(ch, pkt, 36);

		memset(pkt, 0, sizeof(pkt));
		udp[0] = 0xc3;
		udp[1] = 0x50;                  /* 50000 */
		udp[3] = 53;
		udp[5] = (uint8_t)(8 + sizeof(q));
		memcpy(udp + 8, q, sizeof(q));
		udp[8] = 0x4a;
		udp[9] = (uint8_t)ch;           /* the query's id: the channel */
		ip4_head(pkt, 17, to, 8 + sizeof(q));
		l4_sum(pkt);
		pdp_send(ch, pkt, 28 + sizeof(q));
	}
	memcpy(ims_ip, keep, 4);
	printf("shannon: 6: pdp: an echo and a DNS query to %u.%u.%u.%u from %u.%u.%u.%u up channels %u-%u\n", to[0], to[1], to[2],
	    to[3], inet_ip[0], inet_ip[1], inet_ip[2], inet_ip[3], first, last);
	if (first == last) {
		memset(inet_ip, 0, 4);
	}
}

/*
 * VoLTE, stage 2b (b1v131): the first packets up the IMS bearer. Which PDP channel is cid 3's is not known yet, so on
 * each of 10 to 13: an ICMP echo to the first P-CSCF (its id the channel), and a SIP OPTIONS to it on UDP 5060 (its
 * branch names the channel) -- no identity in it. What comes back, on which channel, is said by pdp_packet.
 */
static void
ims_probe(void)
{
	uint8_t pkt[640];

	for (uint32_t ch = PDP_CH_FIRST; ch <= PDP_CH_FIRST + 3; ch++) {
		uint8_t *icmp = pkt + 20;
		uint16_t sum;

		memset(icmp, 0, 16);
		icmp[0] = 8;                            /* echo request */
		icmp[4] = 0x48;
		icmp[5] = (uint8_t)ch;
		icmp[7] = 1;
		memcpy(icmp + 8, "hakios!!", 8);
		sum = ip_sum(icmp, 16);
		icmp[2] = (uint8_t)(sum >> 8);
		icmp[3] = (uint8_t)sum;
		ip4_head(pkt, 1, ims_pcscf[0], 16);
		pdp_send(ch, pkt, 36);

		char sip[560];
		int n = snprintf(sip, sizeof(sip),
		    "OPTIONS sip:%u.%u.%u.%u SIP/2.0\r\n"
		    "Via: SIP/2.0/UDP %u.%u.%u.%u:5060;branch=z9hG4bK-hakios-ch%u;rport\r\n"
		    "Max-Forwards: 70\r\n"
		    "From: <sip:%u.%u.%u.%u>;tag=hakios%u\r\n"
		    "To: <sip:%u.%u.%u.%u>\r\n"
		    "Call-ID: hakios-ch%u@%u.%u.%u.%u\r\n"
		    "CSeq: 1 OPTIONS\r\n"
		    "Accept: application/sdp\r\n"
		    "Content-Length: 0\r\n\r\n",
		    ims_pcscf[0][0], ims_pcscf[0][1], ims_pcscf[0][2], ims_pcscf[0][3],
		    ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], ch,
		    ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], ch,
		    ims_pcscf[0][0], ims_pcscf[0][1], ims_pcscf[0][2], ims_pcscf[0][3],
		    ch, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3]);
		uint8_t *udp = pkt + 20;

		if (n <= 0 || n + 28 > (int)sizeof(pkt)) {
			continue;
		}
		udp[0] = 0x13;
		udp[1] = 0xc4;                          /* 5060 */
		udp[2] = 0x13;
		udp[3] = 0xc4;
		udp[4] = (uint8_t)((8 + n) >> 8);
		udp[5] = (uint8_t)(8 + n);
		udp[6] = udp[7] = 0;
		memcpy(udp + 8, sip, (size_t)n);
		ip4_head(pkt, 17, ims_pcscf[0], 8 + (uint32_t)n);
		l4_sum(pkt);
		pdp_send(ch, pkt, 28 + (uint32_t)n);
	}
	printf("shannon: 6: ims: probes up channels %u-%u: an echo and a SIP OPTIONS to %u.%u.%u.%u each\n", PDP_CH_FIRST,
	    PDP_CH_FIRST + 3, ims_pcscf[0][0], ims_pcscf[0][1], ims_pcscf[0][2], ims_pcscf[0][3]);
}

/* the SIM's IMSI (IPC_MISC_ME_IMSIM, 0a03: its digits in ASCII), for the IMS identity only: never in the log */

static void
ims_imsi_from(const volatile uint8_t *d, uint32_t n)
{
	uint32_t k = 0;
	char got[16];

	for (uint32_t i = 0; i < n && k < 15; i++) {
		if (d[i] >= '0' && d[i] <= '9') {
			got[k++] = (char)d[i];
		} else if (k != 0) {
			break;
		}
	}
	got[k] = 0;
	/* an empty answer (the SIM busy) must not wipe a good one: b1v145's second read had 0 digits, no REGISTER went */
	if (k >= 6) {
		memcpy(ims_imsi, got, k + 1);
	}
	printf("shannon: 6: ims: the IMSI read (%u digits, not said)%s\n", k, k >= 6 ? "" : ": the one before kept");
}


/*
 * VoLTE, stage 3 (b1v132): the first REGISTER, with the identity a SIM without an ISIM has (TS 23.003 13.3):
 * IMPI <IMSI>@ims.mnc<MNC>.mcc<MCC>.3gppnetwork.org, the IMPU sip: of it, and an empty Authorization so that the
 * S-CSCF answers 401 with its AKA challenge (RAND and AUTN in the nonce: stage 4, the SIM's answer via 0509).
 * b1v133-b1v134 got no answer at all; b1v135 offers sec-agree (TS 33.203: Security-Client, ESP transport, no
 * encryption), which a P-CSCF may require before it answers: its 401 then carries Security-Server (IPsec: stage 4).
 */
static char ims_l_domain[64], ims_l_impi[100], ims_l_impu[112], ims_l_cuser[64];

/*
 * An IPv4 datagram too big for one packet (b1v174: an INVITE with its SDP is ~1.7 KB, UDP SIP inside ESP): fragments
 * of at most 1276 bytes (1256 of payload, a multiple of 8), DF clear; the P-CSCF puts them together
 */
static bool
ip4_frag_send(uint8_t *pkt, uint32_t total)
{
	static uint8_t frag[1300];
	const uint32_t chunk = 1256;
	uint32_t payload = total - 20;

	for (uint32_t off = 0; off < payload; off += chunk) {
		uint32_t len = payload - off < chunk ? payload - off : chunk, t = 20 + len;
		bool more = off + len < payload;
		uint16_t fo = (uint16_t)((off / 8) | (more ? 0x2000 : 0)), sum;

		memcpy(frag, pkt, 20);
		frag[2] = (uint8_t)(t >> 8);
		frag[3] = (uint8_t)t;
		frag[6] = (uint8_t)(fo >> 8);
		frag[7] = (uint8_t)fo;
		frag[10] = frag[11] = 0;
		memcpy(frag + 20, pkt + 20 + off, len);
		sum = ip_sum(frag, 20);
		frag[10] = (uint8_t)(sum >> 8);
		frag[11] = (uint8_t)sum;
		if (!pdp_send(ims_ch, frag, t)) {
			return false;
		}
	}
	return true;
}

/* UDP inside ESP (transport mode, ealg null, hmac-sha-1-96) to the P-CSCF that challenged, SPI its spi-s or spi-c */
static bool
esp_send_spi(uint32_t spi_out, const uint8_t to[4], uint32_t sport, uint32_t dport, const char *msg, uint32_t mlen)
{
	static uint8_t tmp[4200], pkt[4200];
	uint32_t ul = 8 + mlen, pad = (4 - (ul + 2) % 4) % 4, el = 8 + ul + pad + 2 + 12;

	if (20 + el > sizeof(pkt) || 20 + ul > sizeof(tmp)) {
		return false;
	}
	/* the UDP segment and its checksum (over the pseudo header, as without ESP) */
	uint8_t *u = tmp + 20;

	u[0] = (uint8_t)(sport >> 8);
	u[1] = (uint8_t)sport;
	u[2] = (uint8_t)(dport >> 8);
	u[3] = (uint8_t)dport;
	u[4] = (uint8_t)(ul >> 8);
	u[5] = (uint8_t)ul;
	u[6] = u[7] = 0;
	memcpy(u + 8, msg, mlen);
	ip4_head(tmp, 17, to, ul);
	l4_sum(tmp);
	ip4_head(pkt, 50, to, el);
	uint8_t *e = pkt + 20;

	ims_esp_seq++;
	e[0] = (uint8_t)(spi_out >> 24);
	e[1] = (uint8_t)(spi_out >> 16);
	e[2] = (uint8_t)(spi_out >> 8);
	e[3] = (uint8_t)spi_out;
	e[4] = (uint8_t)(ims_esp_seq >> 24);
	e[5] = (uint8_t)(ims_esp_seq >> 16);
	e[6] = (uint8_t)(ims_esp_seq >> 8);
	e[7] = (uint8_t)ims_esp_seq;
	memcpy(e + 8, u, ul);
	for (uint32_t i = 0; i < pad; i++) {
		e[8 + ul + i] = (uint8_t)(i + 1);
	}
	e[8 + ul + pad] = (uint8_t)pad;
	e[8 + ul + pad + 1] = 17;
	esp_icv(e, 8 + ul + pad + 2, e + 8 + ul + pad + 2);
	if (20 + el <= 1400) {
		return pdp_send(ims_ch, pkt, 20 + el);
	}
	uint16_t sum;

	pkt[6] = 0;                     /* may fragment */
	pkt[10] = pkt[11] = 0;
	sum = ip_sum(pkt, 20);
	pkt[10] = (uint8_t)(sum >> 8);
	pkt[11] = (uint8_t)sum;
	return ip4_frag_send(pkt, 20 + el);
}

static bool
esp_send(const uint8_t to[4], uint32_t sport, uint32_t dport, const char *msg, uint32_t mlen)
{
	return esp_send_spi(ims_srv_spis, to, sport, dport, msg, mlen);
}

/* the second REGISTER: the challenge answered (RFC 3310), Security-Verify, inside the SA (TS 24.229 5.1.1.5.1) */
static void
ims_register_auth(void)
{
	static char sip[1500];
	char ha1[33], ha2[33], resp[33], cnonce[20], auth[600];
	struct md5c c;
	bool qop = strncmp(ims_qop, "auth", 4) == 0 || (ims_qop[0] != 0 && strchr(ims_qop, 'a') != NULL);
	uint32_t cseq = ims_reg_cseq + ims_auth_regs;   /* incremented below: the challenged one's + 1, + 2, ... */
	/* the challenged REGISTER's form (ims_register: (cseq - 1) % 3 + 1): form 2's instance, PANI, User-Agent again */
	bool form2 = ims_reg_cseq != 0 && (ims_reg_cseq - 1) % 3 + 1 == 2;
	char inst[80] = "";

	if (form2 && strlen(cellular_imei) >= 14) {
		snprintf(inst, sizeof(inst), ";+sip.instance=\"<urn:gsma:imei:%.8s-%.6s-0>\"", cellular_imei, cellular_imei + 8);
	}

	md5_init(&c);
	md5_add(&c, ims_l_impi, strlen(ims_l_impi));
	md5_add(&c, ":", 1);
	md5_add(&c, ims_realm, strlen(ims_realm));
	md5_add(&c, ":", 1);
	md5_add(&c, ims_res, ims_res_len);          /* AKAv1: the RES, as it is, is the password */
	md5_hex(&c, ha1);
	md5_init(&c);
	md5_add(&c, "REGISTER:sip:", 13);
	md5_add(&c, ims_l_domain, strlen(ims_l_domain));
	md5_hex(&c, ha2);
	snprintf(cnonce, sizeof(cnonce), "%08x%04x", (uint32_t)mach_absolute_time(), ims_auth_regs);
	md5_init(&c);
	md5_add(&c, ha1, 32);
	md5_add(&c, ":", 1);
	md5_add(&c, ims_nonce_s, strlen(ims_nonce_s));
	md5_add(&c, ":", 1);
	if (qop) {
		md5_add(&c, "00000001:", 9);
		md5_add(&c, cnonce, strlen(cnonce));
		md5_add(&c, ":auth:", 6);
	}
	md5_add(&c, ha2, 32);
	md5_hex(&c, resp);
	int an = snprintf(auth, sizeof(auth),
	    "Authorization: Digest username=\"%s\",realm=\"%s\",nonce=\"%s\",uri=\"sip:%s\",response=\"%s\",algorithm=AKAv1-MD5",
	    ims_l_impi, ims_realm, ims_nonce_s, ims_l_domain, resp);
	if (qop && an > 0 && an < (int)sizeof(auth)) {
		an += snprintf(auth + an, sizeof(auth) - (size_t)an, ",qop=auth,nc=00000001,cnonce=\"%s\"", cnonce);
	}
	if (ims_opaque[0] && an > 0 && an < (int)sizeof(auth)) {
		snprintf(auth + an, sizeof(auth) - (size_t)an, ",opaque=\"%s\"", ims_opaque);
	}
	cseq++;
	ims_auth_regs++;
	int n = snprintf(sip, sizeof(sip),
	    "REGISTER sip:%s SIP/2.0\r\n"
	    "Via: SIP/2.0/UDP %u.%u.%u.%u:%u;branch=z9hG4bK-hakios-areg%u;rport\r\n"
	    "Max-Forwards: 70\r\n"
	    "From: <%s>;tag=%s\r\n"
	    "To: <%s>\r\n"
	    "Call-ID: %s\r\n"
	    "CSeq: %u REGISTER\r\n"
	    "Contact: <sip:%s@%u.%u.%u.%u:%u>;expires=600000;+g.3gpp.icsi-ref=\"urn%%3Aurn-7%%3A3gpp-service.ims.icsi.mmtel\"%s\r\n"
	    "%s\r\n"
	    "Expires: 600000\r\n"
	    "Require: sec-agree\r\n"
	    "Proxy-Require: sec-agree\r\n"
	    "%s"
	    "Supported: %s\r\n"
	    "Security-Client: ipsec-3gpp;prot=esp;mod=trans;spi-c=%u;spi-s=%u;port-c=%u;port-s=%u;alg=hmac-sha-1-96;ealg=null\r\n"
	    "Security-Verify: %s\r\n"
	    "Allow: INVITE, ACK, CANCEL, BYE, UPDATE, PRACK, MESSAGE, OPTIONS, NOTIFY, REFER, INFO\r\n"
	    "User-Agent: %s\r\n"
	    "Content-Length: 0\r\n\r\n",
	    ims_l_domain, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], IMS_PORT_S, ims_auth_regs, ims_l_impu,
	    ims_reg_ftag[0] ? ims_reg_ftag : "hakiosreg1", ims_l_impu, ims_reg_callid[0] ? ims_reg_callid : "hakios-reg1", cseq,
	    ims_l_cuser, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], IMS_PORT_S,
	    inst, auth, form2 ? "P-Access-Network-Info: 3GPP-E-UTRAN-FDD\r\n" : "", form2 ? "path, gruu, sec-agree" : "path, sec-agree",
	    IMS_SPI_C, IMS_SPI_S, IMS_PORT_C, IMS_PORT_S, ims_secsrv, form2 ? "SM-G973F-G973FXXSGHWC1 Samsung IMS 6.0" : "HakiOS");
	if (n <= 0 || n >= (int)sizeof(sip)) {
		printf("shannon: 6: ims: the protected REGISTER did not fit (%d)\n", n);
		return;
	}
	bool ok = esp_send(ims_chal_ip, IMS_PORT_C, ims_srv_ports, sip, (uint32_t)n);

	printf("shannon: 6: ims: protected REGISTER %u (%d bytes, Digest AKAv1-MD5%s) in ESP SPI %u, seq %u, %u -> %u.%u.%u.%u:%u: %s\n",
	    cseq, n, qop ? " qop auth" : "", ims_srv_spis, ims_esp_seq, IMS_PORT_C, ims_chal_ip[0], ims_chal_ip[1], ims_chal_ip[2],
	    ims_chal_ip[3], ims_srv_ports, ok ? "sent" : "NOT sent");
}


/*
 * Stage 5 (b1v174): VoLTE calls over the registration b1v173 made. SIP over UDP inside the IPsec SAs: our requests from
 * port-c to the P-CSCF's port-s (its spi-s), our answers to its requests from port-s to its port-c (its spi-c). MO: an
 * INVITE (AMR-WB, the preconditions met on our side from the start: VIETTEL VOLTE has use_precondition), PRACK for each
 * reliable 18x, ACK, CANCEL/BYE. MT: 100, a reliable 183 with the SDP answer when the offer has preconditions (else
 * 180), 200 on answer, 486 on hangup, BYE/CANCEL from the far end. OPTIONS/NOTIFY get 200, UPDATE 200 with SDP. The
 * voice itself (RTP) is the CP's (CPVE, IPC 0x16): not yet. Numbers, URIs of people and tags are never logged.
 */
static char ims_svc_route[400], ims_pau[160];
static char sip_msg[1700];      /* the message in hand, as text */
static uint32_t sip_len;

struct ims_dialog {
	int st;                 /* 0 none; MO: 1 INVITE sent, 2 early, 3 confirmed, 5 cancelling; MT: 10 ringing, 11 confirmed */
	bool mt, offer_precond, reliable_sent, ringing_sent, answered, sdp_sent;
	char callid[72], ltag[24], branch[40], ruri[120];
	char local_hdr[200], remote_hdr[240];   /* From and To of our requests in this dialog */
	char target[200], route[480];           /* in-dialog: the far end's Contact, the route set */
	char inv_hdrs[1100];                    /* MT: the INVITE's Via/From/Call-ID/CSeq/Record-Route lines, for answers */
	char inv_to[240];                       /* MT: the INVITE's To value (our tag added) */
	char mo_extra[900], mo_sdp[1200];       /* MO: the INVITE's headers and SDP, for its retransmissions */
	uint32_t cseq, inv_cseq, last_rseq, sent_at, tries, started, ack_wait, ans_tries;
	int pt, tev;
	uint32_t tev_rate;                      /* b1v184: its clock (8000 or 16000; 0 = 8000) */
	bool pt_wb, octet, remote_qos;
	uint32_t modeset;                       /* b1v181: the chosen payload's mode-set (bit per mode), 0 = any */
	char remote_ip[48];
	uint32_t remote_port;
};
static struct ims_dialog icall;
static uint32_t ims_calls, ims_rnd, ims_now_ms;
/*
 * b1v176: b1v174-175's INVITE (preconditions, tel: URI) got 488 from the MMTel AS ("mtlg") 115 ms after the SBC's 100.
 * The forms in turn on 488/420/421/415, the one that works kept: 0 preconditions + tel:; 1 no preconditions + tel:;
 * 2 preconditions + sip:N@domain;user=phone; 3 no preconditions + sip:
 */
static uint32_t ims_inv_variant, ims_redial_at;
static char ims_redial_num[40];

static uint32_t
ims_rand32(void)
{
	ims_rnd = ims_rnd * 1103515245u + 12345u + (uint32_t)mach_absolute_time();
	return ims_rnd;
}

static bool
ci_eq(const char *a, const char *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		char x = a[i], y = b[i];

		if (x >= 'A' && x <= 'Z') {
			x = (char)(x + 32);
		}
		if (y >= 'A' && y <= 'Z') {
			y = (char)(y + 32);
		}
		if (x != y) {
			return false;
		}
	}
	return true;
}

static const char *
mem_find(const char *h, size_t hn, const char *needle)
{
	size_t nn = strlen(needle);

	for (size_t i = 0; nn && i + nn <= hn; i++) {
		if (memcmp(h + i, needle, nn) == 0) {
			return h + i;
		}
	}
	return NULL;
}

/* the end of the headers (the blank line), or sip_len */
static uint32_t
sip_head_end(void)
{
	const char *e = mem_find(sip_msg, sip_len, "\r\n\r\n");

	return e ? (uint32_t)(e - sip_msg) + 2 : sip_len;
}

/* does this header line (at i) have the name (or its compact form)? the value's start in *v */
static bool
sip_is_hdr(uint32_t i, const char *name, const char *compact, uint32_t *v)
{
	size_t nl = strlen(name);
	uint32_t he = sip_head_end();
	const char *nm[2] = { name, compact };

	for (int w = 0; w < 2; w++) {
		if (nm[w] == NULL) {
			continue;
		}
		nl = strlen(nm[w]);
		if (i + nl + 1 <= he && ci_eq(sip_msg + i, nm[w], nl)) {
			uint32_t j = i + (uint32_t)nl;

			while (j < he && sip_msg[j] == ' ') {
				j++;
			}
			if (j < he && sip_msg[j] == ':') {
				j++;
				while (j < he && sip_msg[j] == ' ') {
					j++;
				}
				*v = j;
				return true;
			}
		}
	}
	return false;
}

/* every value of a header, ", " between them; how many */
static int
sip_hdr(const char *name, const char *compact, char *out, size_t cap)
{
	uint32_t he = sip_head_end(), v;
	size_t k = 0;
	int count = 0;

	out[0] = 0;
	for (uint32_t i = 0; i < he; i++) {
		if ((i == 0 || sip_msg[i - 1] == '\n') && sip_is_hdr(i, name, compact, &v)) {
			if (count++ && k + 2 < cap) {
				out[k++] = ',';
				out[k++] = ' ';
			}
			while (v < he && sip_msg[v] != '\r' && sip_msg[v] != '\n' && k + 1 < cap) {
				out[k++] = sip_msg[v++];
			}
			out[k] = 0;
		}
	}
	return count;
}

/* copy the whole lines of these headers, in order, to out (appending) */
static void
sip_copy_lines(const char *const *names, const char *const *compacts, int nnames, char *out, size_t cap)
{
	uint32_t he = sip_head_end(), v;
	size_t k = strlen(out);

	for (uint32_t i = 0; i < he; i++) {
		if (i != 0 && sip_msg[i - 1] != '\n') {
			continue;
		}
		for (int w = 0; w < nnames; w++) {
			if (sip_is_hdr(i, names[w], compacts[w], &v)) {
				uint32_t e = v;

				while (e < he && sip_msg[e] != '\r' && sip_msg[e] != '\n') {
					e++;
				}
				int m = snprintf(out + k, cap - k, "%s: %.*s\r\n", names[w], (int)(e - v), sip_msg + v);

				if (m > 0 && (size_t)m < cap - k) {
					k += (size_t)m;
				}
				break;
			}
		}
	}
}

/* a parameter of a header value: ;tag= etc. */
static void
hdr_param(const char *val, const char *param, char *out, size_t cap)
{
	const char *p = mem_find(val, strlen(val), param);
	size_t k = 0;

	out[0] = 0;
	if (p == NULL) {
		return;
	}
	p += strlen(param);
	while (*p && *p != ';' && *p != ',' && *p != ' ' && *p != '>' && k + 1 < cap) {
		out[k++] = *p++;
	}
	out[k] = 0;
}

/* the URI inside <> of a value (or the value up to ';') */
static void
hdr_uri(const char *val, char *out, size_t cap)
{
	const char *a = strchr(val, '<');
	size_t k = 0;

	if (a) {
		a++;
		while (*a && *a != '>' && k + 1 < cap) {
			out[k++] = *a++;
		}
	} else {
		while (*val && *val != ';' && *val != ',' && k + 1 < cap) {
			out[k++] = *val++;
		}
	}
	out[k] = 0;
}

/* the SDP offer/answer in hand: the AMR-WB payload (bandwidth-efficient first), telephone-event, the far end's address */
static bool
sdp_read(struct ims_dialog *c)
{
	uint32_t b = sip_head_end() + 2, best_set = 0;
	int best = -1, best_score = 0, tev = -1, tev8 = -1, tev16 = -1;

	if (b >= sip_len || mem_find(sip_msg + b, sip_len - b, "m=audio") == NULL) {
		return false;
	}
	const char *s = sip_msg + b, *end = sip_msg + sip_len;
	const char *cl = mem_find(s, (size_t)(end - s), "c=IN IP4 ");

	if (cl) {
		size_t k = 0;

		cl += 9;
		while (cl < end && *cl != '\r' && *cl != '\n' && k + 1 < sizeof(c->remote_ip)) {
			c->remote_ip[k++] = *cl++;
		}
		c->remote_ip[k] = 0;
	}
	const char *ml = mem_find(s, (size_t)(end - s), "m=audio ");

	if (ml) {
		c->remote_port = dec_of(ml + 8);
	}
	for (const char *p = s; p && p < end; ) {
		const char *r = mem_find(p, (size_t)(end - p), "a=rtpmap:");

		if (r == NULL) {
			break;
		}
		int pt = (int)dec_of(r + 9);
		const char *name = r + 9;

		while (name < end && *name != ' ') {
			name++;
		}
		name++;
		int score = 0;
		bool wb = name + 13 <= end && memcmp(name, "AMR-WB/16000", 12) == 0;
		uint32_t set = 0;

		if (wb || (name + 9 <= end && memcmp(name, "AMR/8000", 8) == 0)) {
			/* b1v181: its fmtp: octet-align, mode-set */
			char fm[24];
			int fl = snprintf(fm, sizeof(fm), "a=fmtp:%d ", pt);
			const char *f = mem_find(s, (size_t)(end - s), fm);
			bool octet = false;

			if (f) {
				const char *fe = f + fl, *ms;

				while (fe < end && *fe != '\r') {
					fe++;
				}
				octet = mem_find(f, (size_t)(fe - f), "octet-align=1") != NULL;
				ms = mem_find(f, (size_t)(fe - f), "mode-set=");
				if (ms) {
					for (ms += 9; ms < fe && *ms >= '0' && *ms <= '9'; ) {
						uint32_t mo = dec_of(ms);

						set |= mo < 9 ? 1u << mo : 0;
						while (ms < fe && *ms >= '0' && *ms <= '9') {
							ms++;
						}
						if (ms < fe && *ms == ',') {
							ms++;
						}
					}
				}
			}
			/* AMR-WB before AMR, bandwidth-efficient before octet-aligned */
			score = (wb ? 3 : 1) + (octet ? 0 : 1);
		} else if (name + 21 <= end && memcmp(name, "telephone-event/16000", 21) == 0 && tev16 < 0) {
			tev16 = pt;
		} else if (name + 20 <= end && memcmp(name, "telephone-event/8000", 20) == 0 && tev8 < 0) {
			tev8 = pt;
		}
		if (score > best_score) {
			best_score = score;
			best = pt;
			best_set = set;
		}
		p = r + 9;
	}
	if (best < 0) {
		return false;
	}
	c->pt = best;
	c->pt_wb = best_score >= 3;
	c->octet = best_score == 3 || best_score == 1;
	c->modeset = best_set;
	/* b1v184: the telephone-event of the voice's own clock (its timestamps are the voice's) */
	tev = c->pt_wb ? (tev16 >= 0 ? tev16 : tev8) : (tev8 >= 0 ? tev8 : tev16);
	if (tev >= 0) {
		c->tev = tev;   /* (an UPDATE's SDP may leave it out: the first one stays) */
		c->tev_rate = tev == tev16 ? 16000 : 8000;
	}
	c->offer_precond = mem_find(s, (size_t)(end - s), "a=des:qos") != NULL;
	c->remote_qos = mem_find(s, (size_t)(end - s), "a=curr:qos local sendrecv") != NULL;
	printf("shannon: 6: ims: call: SDP from the far end: payload %d (%s), telephone-event %d, RTP port %u, preconditions %s\n",
	    best, best_score == 4 ? "AMR-WB bandwidth-efficient" : best_score == 3 ? "AMR-WB octet-aligned" :
	    best_score == 2 ? "AMR bandwidth-efficient" : "AMR octet-aligned", tev,
	    c->remote_port, c->offer_precond ? "yes" : "no");
	return true;
}

/* our SDP: AMR-WB (BE) + telephone-event, our QoS ready from the start */
static int
sdp_make(char *out, size_t cap, const struct ims_dialog *c, bool answer)
{
	int pt = answer ? c->pt : 104, tev = answer ? (c->tev >= 0 ? c->tev : 100) : 100;
	bool wb = answer ? c->pt_wb : true;
	static uint32_t ver = 1;
	const char *octet = answer && c->octet ? ";octet-align=1" : "";

	ver++;
	int n;

	if (!answer) {
		/* b1v175: the offer as Samsung's codec list (b1v174's AMR-WB alone got 488): AMR-WB BE/OA, AMR BE/OA, DTMF 16k/8k */
		n = snprintf(out, cap,
		    "v=0\r\no=hakios 1 %u IN IP4 %u.%u.%u.%u\r\ns=-\r\nc=IN IP4 %u.%u.%u.%u\r\nt=0 0\r\n"
		    "m=audio %u RTP/AVP 104 102 103 101 105 100\r\nb=AS:41\r\n"
		    "a=rtpmap:104 AMR-WB/16000/1\r\na=fmtp:104 mode-change-capability=2;max-red=0\r\n"
		    "a=rtpmap:102 AMR-WB/16000/1\r\na=fmtp:102 octet-align=1;mode-change-capability=2;max-red=0\r\n"
		    "a=rtpmap:103 AMR/8000/1\r\na=fmtp:103 mode-change-capability=2;max-red=0\r\n"
		    "a=rtpmap:101 AMR/8000/1\r\na=fmtp:101 octet-align=1;mode-change-capability=2;max-red=0\r\n"
		    "a=rtpmap:105 telephone-event/16000\r\na=fmtp:105 0-15\r\n"
		    "a=rtpmap:100 telephone-event/8000\r\na=fmtp:100 0-15\r\na=ptime:20\r\na=maxptime:240\r\n",
		    ver, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], IMS_RTP_PORT);
	} else n = snprintf(out, cap,
	    "v=0\r\no=hakios 1 %u IN IP4 %u.%u.%u.%u\r\ns=-\r\nc=IN IP4 %u.%u.%u.%u\r\nt=0 0\r\n"
	    "m=audio %u RTP/AVP %d %d\r\nb=AS:41\r\n"
	    "a=rtpmap:%d %s\r\na=fmtp:%d mode-change-capability=2;max-red=0%s\r\n"
	    "a=rtpmap:%d telephone-event/%s\r\na=fmtp:%d 0-15\r\na=ptime:20\r\na=maxptime:240\r\n",
	    ver, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], IMS_RTP_PORT, pt, tev,
	    pt, wb ? "AMR-WB/16000/1" : "AMR/8000/1", pt, octet, tev, wb ? "16000" : "8000", tev);

	if (n > 0 && (size_t)n < cap && (answer ? c->offer_precond : (ims_inv_variant & 1) == 0)) {
		n += snprintf(out + n, cap - (size_t)n,
		    "a=curr:qos local sendrecv\r\na=curr:qos remote %s\r\na=des:qos mandatory local sendrecv\r\n"
		    "a=des:qos %s remote sendrecv\r\n",
		    answer ? "sendrecv" : "none", answer ? "mandatory" : "optional");
	}
	if (n > 0 && (size_t)n < cap) {
		n += snprintf(out + n, cap - (size_t)n, "a=sendrecv\r\n");
	}
	return n;
}

/* the UDP SIP message into the SA: a request (ours: port-c -> port-s) or an answer (port-s -> its port-c) */
static bool
ims_sip_send(bool request, const char *msg, uint32_t len, const char *what)
{
	bool ok;

	if (request) {
		ok = esp_send_spi(ims_srv_spis, ims_chal_ip, IMS_PORT_C, ims_srv_ports, msg, len);
	} else {
		ok = esp_send_spi(ims_srv_spic, ims_chal_ip, IMS_PORT_S, ims_srv_portc, msg, len);
	}
	printf("shannon: 6: ims: call: %s sent (%u bytes%s)%s\n", what, len, len > 1300 ? ", over 1300: UDP may be dropped" : "",
	    ok ? "" : " -- NOT sent");
	return ok;
}

/* an answer to the request in hand (sip_msg), with our tag in To for a dialog's */
static void
sip_answer(uint32_t code, const char *reason, const char *ltag, const char *extra, const char *sdp)
{
	static char out[3200];
	static const char *const names[] = { "Via", "From", "Call-ID", "CSeq", "Record-Route" };
	static const char *const compacts[] = { "v", "f", "i", NULL, NULL };
	char to[240], tag[8];

	snprintf(out, sizeof(out), "SIP/2.0 %u %s\r\n", code, reason);
	sip_copy_lines(names, compacts, code == 100 ? 4 : 5, out, sizeof(out));
	sip_hdr("To", "t", to, sizeof(to));
	hdr_param(to, ";tag=", tag, sizeof(tag));
	size_t k = strlen(out);
	int m;

	if (tag[0] == 0 && ltag && ltag[0] && code != 100) {
		m = snprintf(out + k, sizeof(out) - k, "To: %s;tag=%s\r\n", to, ltag);
	} else {
		m = snprintf(out + k, sizeof(out) - k, "To: %s\r\n", to);
	}
	k += m > 0 ? (size_t)m : 0;
	m = snprintf(out + k, sizeof(out) - k, "%s%sContent-Length: %u\r\n\r\n%s", extra ? extra : "",
	    sdp ? "Content-Type: application/sdp\r\n" : "", sdp ? (uint32_t)strlen(sdp) : 0, sdp ? sdp : "");
	k += m > 0 ? (size_t)m : 0;
	char what[48];

	snprintf(what, sizeof(what), "answer %u", code);
	ims_sip_send(false, out, (uint32_t)k, what);
}

/* a request of ours in the dialog (or the INVITE itself): R-URI, Route, From/To, CSeq */
static void
ims_request(struct ims_dialog *c, const char *method, uint32_t cseq, const char *branch, const char *extra, const char *body,
    const char *ctype)
{
	static char out[3200];
	char br[40];
	bool initial = strcmp(method, "INVITE") == 0 && c->st <= 1 && !c->mt;
	bool same_tx = strcmp(method, "CANCEL") == 0 || (strcmp(method, "ACK") == 0 && branch != NULL);

	if (branch) {
		snprintf(br, sizeof(br), "%s", branch);
	} else {
		snprintf(br, sizeof(br), "z9hG4bK-hk%08x", ims_rand32());
	}
	const char *ruri = (initial || same_tx || c->target[0] == 0) ? c->ruri : c->target;
	char route[520];

	if (initial || same_tx || c->route[0] == 0) {
		snprintf(route, sizeof(route), "<sip:%u.%u.%u.%u:%u;lr>%s%s", ims_chal_ip[0], ims_chal_ip[1], ims_chal_ip[2],
		    ims_chal_ip[3], ims_srv_ports, ims_svc_route[0] ? ", " : "", ims_svc_route);
	} else {
		snprintf(route, sizeof(route), "%s", c->route);
	}
	int n = snprintf(out, sizeof(out),
	    "%s %s SIP/2.0\r\n"
	    "Via: SIP/2.0/UDP %u.%u.%u.%u:%u;branch=%s;rport\r\n"
	    "Max-Forwards: 70\r\n"
	    "Route: %s\r\n"
	    "From: %s\r\n"
	    "To: %s\r\n"
	    "Call-ID: %s\r\n"
	    "CSeq: %u %s\r\n"
	    "%s"
	    "Content-Length: %u\r\n\r\n%s",
	    method, ruri, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], IMS_PORT_S, br, route, c->local_hdr, c->remote_hdr,
	    c->callid, cseq, method, extra ? extra : "", body ? (uint32_t)strlen(body) : 0, body ? body : "");

	(void)ctype;
	if (n <= 0 || n >= (int)sizeof(out)) {
		printf("shannon: 6: ims: call: %s did not fit (%d)\n", method, n);
		return;
	}
	if (strcmp(method, "INVITE") == 0) {
		snprintf(c->branch, sizeof(c->branch), "%s", br);
	}
	ims_sip_send(true, out, (uint32_t)n, method);
}

static bool ims_cs_fallback;    /* b1v178: the next dial by CS (the IMS refused this one) */

static void
ims_call_end(const char *why)
{
	printf("shannon: 6: ims: call: ended (%s); RTP out %u, in %u (%u bytes), %u missing by the far end's sequence (lost "
	    "on the way); the plug-in's voice: %u payloads of ours (%u dropped), %u of the far end's not taken; %u keys sent\n",
	    why, ims_rtp_out, ims_rtp_in, ims_rtp_in_bytes, ims_rtp_gaps, voice_up_got, voice_up_lost, voice_down_lost, dtmf_sent);
	dtmf_sent = 0;
	voice_up_got = voice_up_lost = voice_down_lost = 0;
	voice_set(false, false, false, 0, 0);
	icall.st = 0;
	if (call_state >= 1 && call_state <= 3) {
		call_state = 4;
	}
}

/* MO: dial over IMS. The number never logged; national numbers with the home domain's phone-context. */
static bool
ims_call_dial(const char *number)
{
	struct ims_dialog *c = &icall;
	static char sdp[1200], extra[900];
	char digits[40], cuser[48];
	size_t k = 0;
	bool plus = number[0] == '+';

	for (const char *p = number; *p && k + 1 < sizeof(digits); p++) {
		if (*p >= '0' && *p <= '9') {
			digits[k++] = *p;
		}
	}
	digits[k] = 0;
	if (k < 3 || icall.st != 0) {
		return false;
	}
	memset(c, 0, sizeof(*c));
	ims_calls++;
	snprintf(ims_redial_num, sizeof(ims_redial_num), "%s%s", plus ? "+" : "", digits);
	if (ims_inv_variant >= 2) {
		snprintf(c->ruri, sizeof(c->ruri), "sip:%s%s@%s;user=phone", plus ? "+" : "", digits, ims_l_domain);
	} else if (plus) {
		snprintf(c->ruri, sizeof(c->ruri), "tel:+%s", digits);
	} else {
		snprintf(c->ruri, sizeof(c->ruri), "tel:%s;phone-context=%s", digits, ims_l_domain);
	}
	snprintf(c->ltag, sizeof(c->ltag), "hk%08x", ims_rand32());
	snprintf(c->callid, sizeof(c->callid), "hkc%08x%u@%u.%u.%u.%u", ims_rand32(), ims_calls, ims_ip[0], ims_ip[1], ims_ip[2],
	    ims_ip[3]);
	snprintf(c->local_hdr, sizeof(c->local_hdr), "<%s>;tag=%s", ims_pau[0] ? ims_pau : ims_l_impu, c->ltag);
	snprintf(c->remote_hdr, sizeof(c->remote_hdr), "<%s>", c->ruri);
	snprintf(cuser, sizeof(cuser), "%s", ims_l_cuser);
	c->pt = 104;
	c->pt_wb = true;
	c->tev = 100;
	c->tev_rate = 8000;
	sdp_make(sdp, sizeof(sdp), c, false);
	/*
	 * b1v177: P-Access-Network-Info with the cell (b1v176's four INVITE forms all got 488 from the MMTel AS):
	 * 3GPP-E-UTRAN-FDD (TDD for EARFCN 36000-43589);utran-cell-id-3gpp=MCC MNC TAC(4 hex) ECI(7 hex)
	 */
	char pani[120] = "";

	if (lte_plmn[0] && lte_tac[0] && lte_eci[0]) {
		char eci[8];
		size_t el = strlen(lte_eci);

		snprintf(eci, sizeof(eci), "%s%s", el < 7 ? &"0000000"[el] : "", el <= 7 ? lte_eci : lte_eci + el - 7);
		size_t tl = strlen(lte_tac);

		snprintf(pani, sizeof(pani), "P-Access-Network-Info: 3GPP-E-UTRAN-%s;utran-cell-id-3gpp=%s%s%s%s\r\n",
		    lte_earfcn >= 36000 && lte_earfcn < 43590 ? "TDD" : "FDD", lte_plmn, tl < 4 ? &"0000"[tl] : "", lte_tac, eci);
	}
	snprintf(extra, sizeof(extra),
	    "Contact: <sip:%s@%u.%u.%u.%u:%u>;+g.3gpp.icsi-ref=\"urn%%3Aurn-7%%3A3gpp-service.ims.icsi.mmtel\"\r\n"
	    "Accept-Contact: *;+g.3gpp.icsi-ref=\"urn%%3Aurn-7%%3A3gpp-service.ims.icsi.mmtel\"\r\n"
	    "P-Preferred-Service: urn:urn-7:3gpp-service.ims.icsi.mmtel\r\n"
	    "P-Preferred-Identity: <%s>\r\n"
	    "%s"
	    "Security-Verify: %s\r\n"
	    "Require: sec-agree\r\nProxy-Require: sec-agree\r\n"
	    "Supported: 100rel, %stimer\r\n"
	    "Session-Expires: 900\r\n"
	    "Allow: INVITE, ACK, CANCEL, BYE, UPDATE, PRACK, OPTIONS, INFO\r\n"
	    "Content-Type: application/sdp\r\n",
	    cuser, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], IMS_PORT_S, ims_pau[0] ? ims_pau : ims_l_impu, pani, ims_secsrv,
	    (ims_inv_variant & 1) == 0 ? "precondition, " : "");
	c->st = 1;
	c->cseq = 1;
	c->inv_cseq = 1;
	c->started = c->sent_at = ims_now_ms;
	c->tries = 1;
	printf("shannon: 6: ims: call: VoLTE dial (%u digits, %s), %s, identity %s, INVITE form %u (%s, %s)\n", (uint32_t)k,
	    pani[0] ? "PANI with the cell" : "no cell for PANI",
	    plus ? "international" : "national", ims_pau[0] ? "the P-Associated-URI's" : "the ISIM's IMPU", ims_inv_variant,
	    (ims_inv_variant & 1) == 0 ? "preconditions" : "no preconditions", ims_inv_variant >= 2 ? "sip:;user=phone" : "tel:");
	ims_request(c, "INVITE", 1, NULL, extra, sdp, "application/sdp");
	/* kept for retransmissions */
	snprintf(c->mo_extra, sizeof(c->mo_extra), "%s", extra);
	snprintf(c->mo_sdp, sizeof(c->mo_sdp), "%s", sdp);
	return true;
}

static void
ims_call_hangup(void)
{
	struct ims_dialog *c = &icall;

	ims_redial_at = 0;
	if (c->st == 0) {
		return;
	}
	if (!c->mt && c->st == 2) {
		ims_request(c, "CANCEL", c->inv_cseq, c->branch, NULL, NULL, NULL);
		c->st = 5;
		call_state = 4;
		return;
	}
	if (!c->mt && c->st == 1) {
		ims_call_end("hung up before any answer");
		return;
	}
	if (c->st == 3 || c->st == 11) {
		ims_request(c, "BYE", ++c->cseq, NULL, NULL, NULL, NULL);
		ims_call_end("we hung up: BYE");
		return;
	}
	if (c->mt && c->st == 10) {
		/* the INVITE's answer from its saved lines */
		static char out[3200];
		int n = snprintf(out, sizeof(out), "SIP/2.0 486 Busy Here\r\n%sTo: %s\r\nContent-Length: 0\r\n\r\n", c->inv_hdrs,
		    c->inv_to);

		if (n > 0 && n < (int)sizeof(out)) {
			ims_sip_send(false, out, (uint32_t)n, "answer 486 (declined)");
		}
		c->ack_wait = 1;
		ims_call_end("we declined");
	}
}

/* MT: answer the INVITE (200 with our SDP, unless a reliable 18x had it) */
static void
ims_call_answer_send(void)
{
	struct ims_dialog *c = &icall;
	static char out[3200];
	char sdp[700] = "";
	int sl = 0;

	if (!c->sdp_sent) {
		sl = sdp_make(sdp, sizeof(sdp), c, true);
	}
	int n = snprintf(out, sizeof(out),
	    "SIP/2.0 200 OK\r\n%sTo: %s\r\n"
	    "Contact: <sip:%s@%u.%u.%u.%u:%u>;+g.3gpp.icsi-ref=\"urn%%3Aurn-7%%3A3gpp-service.ims.icsi.mmtel\"\r\n"
	    "Allow: INVITE, ACK, CANCEL, BYE, UPDATE, PRACK, OPTIONS, INFO\r\n%s"
	    "Content-Length: %d\r\n\r\n%s",
	    c->inv_hdrs, c->inv_to, ims_l_cuser, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], IMS_PORT_S,
	    sl > 0 ? "Content-Type: application/sdp\r\n" : "", sl > 0 ? sl : 0, sdp);

	if (n > 0 && n < (int)sizeof(out)) {
		ims_sip_send(false, out, (uint32_t)n, "answer 200 to the INVITE (we answered)");
	}
	c->sdp_sent = true;
}

/* MT: the user answered */
static bool
ims_call_answer(void)
{
	struct ims_dialog *c = &icall;

	if (!c->mt || c->st != 10 || c->answered) {
		return false;
	}
	c->answered = true;
	c->sent_at = ims_now_ms;
	ims_call_answer_send();
	return true;
}

/* a reliable 183 (MT, preconditions) or a 180 */
static void
ims_call_provisional(bool reliable)
{
	struct ims_dialog *c = &icall;
	static char out[3200];
	char sdp[700] = "";
	int sl = 0;

	if (reliable) {
		sl = sdp_make(sdp, sizeof(sdp), c, true);
		c->sdp_sent = true;
		c->reliable_sent = true;
		c->last_rseq++;
	}
	char rel[64] = "";

	if (reliable) {
		snprintf(rel, sizeof(rel), "Require: 100rel, precondition\r\nRSeq: %u\r\n", c->last_rseq);
	}
	int n = snprintf(out, sizeof(out),
	    "SIP/2.0 %s\r\n%sTo: %s\r\n"
	    "Contact: <sip:%s@%u.%u.%u.%u:%u>;+g.3gpp.icsi-ref=\"urn%%3Aurn-7%%3A3gpp-service.ims.icsi.mmtel\"\r\n"
	    "%s%sContent-Length: %d\r\n\r\n%s",
	    reliable ? "183 Session Progress" : "180 Ringing", c->inv_hdrs, c->inv_to, ims_l_cuser, ims_ip[0], ims_ip[1],
	    ims_ip[2], ims_ip[3], IMS_PORT_S, rel, sl > 0 ? "Content-Type: application/sdp\r\n" : "", sl > 0 ? sl : 0, sdp);

	if (n > 0 && n < (int)sizeof(out)) {
		ims_sip_send(false, out, (uint32_t)n, reliable ? "answer 183 (reliable, our SDP)" : "answer 180 Ringing");
	}
	if (!reliable) {
		c->ringing_sent = true;
	}
}

/* the SIP message from the SA (text in sip_msg) */
static void
ims_sip_in(const volatile uint8_t *m, uint32_t n, uint32_t ms)
{
	struct ims_dialog *c = &icall;
	char callid[80], cseqv[40], tmp[480];

	sip_len = n < sizeof(sip_msg) - 1 ? n : (uint32_t)sizeof(sip_msg) - 1;
	for (uint32_t i = 0; i < sip_len; i++) {
		sip_msg[i] = (char)m[i];
	}
	sip_msg[sip_len] = 0;
	sip_hdr("Call-ID", "i", callid, sizeof(callid));
	sip_hdr("CSeq", NULL, cseqv, sizeof(cseqv));
	uint32_t cseq = dec_of(cseqv);
	const char *cmeth = strchr(cseqv, ' ');

	cmeth = cmeth ? cmeth + 1 : "";
	bool ours = c->st != 0 && strcmp(callid, c->callid) == 0;

	if (sip_len > 12 && memcmp(sip_msg, "SIP/2.0 ", 8) == 0) {
		uint32_t code = dec_of(sip_msg + 8);

		if (code == 200 && strcmp(cmeth, "REGISTER") == 0) {
			if (sip_hdr("Service-Route", NULL, ims_svc_route, sizeof(ims_svc_route)) == 0) {
				ims_svc_route[0] = 0;
			}
			sip_hdr("P-Associated-URI", NULL, tmp, sizeof(tmp));
			/* the first identity with a '+' (the MSISDN's), else the first */
			ims_pau[0] = 0;
			for (const char *p = tmp; (p = strchr(p, '<')) != NULL; p++) {
				char u[160];

				hdr_uri(p, u, sizeof(u));
				if (ims_pau[0] == 0 || (strchr(u, '+') && !strchr(ims_pau, '+'))) {
					snprintf(ims_pau, sizeof(ims_pau), "%s", u);
				}
			}
			char ct[480], ex[16];

			sip_hdr("Contact", "m", ct, sizeof(ct));
			hdr_param(ct, "expires=", ex, sizeof(ex));
			printf("shannon: 6: ims: registered: Service-Route %u characters, our identity %s (%u characters, not said), the registration for %s s\n",
			    (uint32_t)strlen(ims_svc_route), strchr(ims_pau, '+') ? "the MSISDN's" : ims_pau[0] ? "one given" : "none given",
			    (uint32_t)strlen(ims_pau), ex[0] ? ex : "?");
			return;
		}
		if (!ours) {
			return;
		}
		if (strcmp(cmeth, "INVITE") == 0 && !c->mt) {
			char to[240], tag[64];

			c->tries = 0;   /* an answer: no more retransmissions */
			if (code > 100) {
				sip_hdr("To", "t", to, sizeof(to));
				hdr_param(to, ";tag=", tag, sizeof(tag));
				if (tag[0]) {
					snprintf(c->remote_hdr, sizeof(c->remote_hdr), "%s", to);
				}
				if (sip_hdr("Contact", "m", tmp, sizeof(tmp))) {
					hdr_uri(tmp, c->target, sizeof(c->target));
				}
				/* the route set: Record-Route reversed */
				if (sip_hdr("Record-Route", NULL, tmp, sizeof(tmp))) {
					char parts[6][200];
					int np = 0;
					const char *p = tmp;

					while (*p && np < 6) {
						size_t k = 0;

						while (*p == ' ' || *p == ',') {
							p++;
						}
						while (*p && *p != ',' && k + 1 < sizeof(parts[0])) {
							parts[np][k++] = *p++;
						}
						parts[np][k] = 0;
						if (k) {
							np++;
						}
					}
					c->route[0] = 0;
					for (int i = np - 1; i >= 0; i--) {
						size_t rl = strlen(c->route);

						snprintf(c->route + rl, sizeof(c->route) - rl, "%s%s", rl ? ", " : "", parts[i]);
					}
				}
				sdp_read(c);
			}
			if (code > 100 && code < 200) {
				char req[80], rs[16];

				sip_hdr("Require", NULL, req, sizeof(req));
				sip_hdr("RSeq", NULL, rs, sizeof(rs));
				if (mem_find(req, strlen(req), "100rel") && rs[0] && dec_of(rs) > c->last_rseq) {
					char rack[64];

					c->last_rseq = dec_of(rs);
					snprintf(rack, sizeof(rack), "RAck: %u %u INVITE\r\n", c->last_rseq, c->inv_cseq);
					ims_request(c, "PRACK", ++c->cseq, NULL, rack, NULL, NULL);
				}
				if (c->st == 1) {
					c->st = 2;
				}
				printf("shannon: 6: ims: call: %u from the far end%s\n", code, code == 180 ? ": it rings" : "");
			} else if (code >= 200 && code < 300) {
				ims_request(c, "ACK", c->inv_cseq, NULL, NULL, NULL, NULL);
				if (c->st != 3) {
					c->st = 3;
					call_state = 3;
					printf("shannon: 6: ims: call: ACTIVE (200 to the INVITE, ACK sent)\n");
				}
			} else if (code >= 300) {
				/* the non-2xx ACK: the INVITE's branch and Route */
				char keep_target[200];

				snprintf(keep_target, sizeof(keep_target), "%s", c->target);
				c->target[0] = 0;
				ims_request(c, "ACK", c->inv_cseq, c->branch, NULL, NULL, NULL);
				snprintf(c->target, sizeof(c->target), "%s", keep_target);
				char reason[64];
				const char *r = sip_msg + 12;
				size_t k = 0;

				while (*r && *r != '\r' && k + 1 < sizeof(reason)) {
					reason[k++] = *r++;
				}
				reason[k] = 0;
				printf("shannon: 6: ims: call: the network refused the INVITE: %u %s (form %u)\n", code, reason, ims_inv_variant);
				if ((code == 488 || code == 420 || code == 421 || code == 415) && ims_inv_variant < 3) {
					ims_inv_variant++;
					c->st = 0;
					ims_redial_at = ims_now_ms + 1000;     /* the next form, the call still dialing */
					printf("shannon: 6: ims: call: again with INVITE form %u in 1 s\n", ims_inv_variant);
					return;
				}
				ims_call_end("refused");
				if (code != 486 && code != 487 && code != 600 && code != 603 && call_state == 4) {
					/* b1v178: not the far end's busy/decline: the same number by CS at once */
					snprintf(call_number, sizeof(call_number), "%s", ims_redial_num);
					call_command_slot = 0;
					ims_cs_fallback = true;
					call_command = 1;
					printf("shannon: 6: ims: call: falling back to a CS call\n");
				}
			}
		} else {
			printf("shannon: 6: ims: call: %u to our %s\n", code, cmeth);
			if (strcmp(cmeth, "BYE") == 0 || (strcmp(cmeth, "CANCEL") == 0 && code >= 200)) {
				/* done */
			}
		}
		return;
	}
	/* a request */
	char method[16];
	size_t k = 0;

	while (k + 1 < sizeof(method) && k < sip_len && sip_msg[k] != ' ') {
		method[k] = sip_msg[k];
		k++;
	}
	method[k] = 0;
	printf("shannon: 6: ims: call: %s from the network (%u bytes)%s\n", method, sip_len, ours ? ", in our call" : "");
	if (strcmp(method, "ACK") == 0) {
		if (ours && c->mt && c->answered) {
			c->st = 11;
			c->ack_wait = 0;
			call_state = 3;
			printf("shannon: 6: ims: call: ACTIVE (the far end ACKed our 200)\n");
		}
		return;
	}
	if (strcmp(method, "OPTIONS") == 0 || strcmp(method, "NOTIFY") == 0 || strcmp(method, "INFO") == 0) {
		sip_answer(200, "OK", NULL, NULL, NULL);
		return;
	}
	if (strcmp(method, "MESSAGE") == 0) {
		sip_answer(480, "Temporarily Unavailable", NULL, NULL, NULL);       /* SMS stays on SGs (no +g.3gpp.smsip) */
		return;
	}
	if (strcmp(method, "PRACK") == 0) {
		sip_answer(200, "OK", c->ltag, NULL, NULL);
		if (ours && c->mt && !c->ringing_sent && (!c->offer_precond || c->remote_qos)) {
			ims_call_provisional(false);
		}
		return;
	}
	if (strcmp(method, "UPDATE") == 0) {
		char sdp[700];

		if (ours && sdp_read(c)) {
			sdp_make(sdp, sizeof(sdp), c, true);
			sip_answer(200, "OK", c->ltag, "Content-Type: application/sdp\r\n", sdp);
		} else {
			sip_answer(200, "OK", c->ltag, NULL, NULL);
		}
		if (ours && c->mt && !c->ringing_sent) {
			ims_call_provisional(false);    /* the far end's QoS met: now it rings here */
		}
		return;
	}
	if (strcmp(method, "BYE") == 0) {
		sip_answer(200, "OK", NULL, NULL, NULL);
		if (ours) {
			ims_call_end("the far end hung up (BYE)");
		}
		return;
	}
	if (strcmp(method, "CANCEL") == 0) {
		sip_answer(200, "OK", NULL, NULL, NULL);
		if (ours && c->mt && !c->answered) {
			static char out[3200];
			int on = snprintf(out, sizeof(out), "SIP/2.0 487 Request Terminated\r\n%sTo: %s\r\nContent-Length: 0\r\n\r\n",
			    c->inv_hdrs, c->inv_to);

			if (on > 0 && on < (int)sizeof(out)) {
				ims_sip_send(false, out, (uint32_t)on, "answer 487 to the INVITE");
			}
			ims_call_end("the caller gave up (CANCEL)");
		}
		return;
	}
	if (strcmp(method, "INVITE") == 0) {
		if (ours) {
			/* a re-INVITE (session refresh): our SDP again */
			char sdp[700];

			sdp_read(c);
			sdp_make(sdp, sizeof(sdp), c, true);
			sip_answer(200, "OK", c->ltag, "Content-Type: application/sdp\r\n", sdp);
			return;
		}
		if (c->st != 0 || (call_state >= 1 && call_state <= 3 && call_slot != 2)) {
			sip_answer(486, "Busy Here", "hkbusy", NULL, NULL);
			return;
		}
		/* a new call to us */
		static const char *const names[] = { "Via", "From", "Call-ID", "CSeq", "Record-Route" };
		static const char *const compacts[] = { "v", "f", "i", NULL, NULL };
		char to[240], from[240], req[96], sup[96];

		memset(c, 0, sizeof(*c));
		ims_calls++;
		c->mt = true;
		c->st = 10;
		c->started = ms;
		snprintf(c->callid, sizeof(c->callid), "%s", callid);
		snprintf(c->ltag, sizeof(c->ltag), "hk%08x", ims_rand32());
		c->inv_hdrs[0] = 0;
		sip_copy_lines(names, compacts, 5, c->inv_hdrs, sizeof(c->inv_hdrs));
		sip_hdr("To", "t", to, sizeof(to));
		snprintf(c->inv_to, sizeof(c->inv_to), "%s;tag=%s", to, c->ltag);
		sip_hdr("From", "f", from, sizeof(from));
		snprintf(c->remote_hdr, sizeof(c->remote_hdr), "%s", from);
		snprintf(c->local_hdr, sizeof(c->local_hdr), "%s", c->inv_to);
		if (sip_hdr("Contact", "m", tmp, sizeof(tmp))) {
			hdr_uri(tmp, c->target, sizeof(c->target));
		}
		if (sip_hdr("Record-Route", NULL, tmp, sizeof(tmp))) {
			snprintf(c->route, sizeof(c->route), "%s", tmp);
		}
		c->inv_cseq = cseq;
		c->cseq = 1;
		c->pt = 104;
		c->pt_wb = true;
		c->tev = 100;
		c->tev_rate = 8000;
		bool offer = sdp_read(c);

		sip_hdr("Require", NULL, req, sizeof(req));
		sip_hdr("Supported", "k", sup, sizeof(sup));
		bool rel_ok = mem_find(req, strlen(req), "100rel") || mem_find(sup, strlen(sup), "100rel");

		sip_answer(100, "Trying", NULL, NULL, NULL);
		call_state = 2;
		call_slot = 1;
		printf("shannon: 6: ims: call: INCOMING VoLTE call (SDP offer %s, preconditions %s, 100rel %s)\n", offer ? "yes" : "no",
		    c->offer_precond ? "yes" : "no", rel_ok ? "yes" : "no");
		if (offer && c->offer_precond && rel_ok) {
			ims_call_provisional(true);     /* 183 with our SDP; 180 once its PRACK/UPDATE comes */
		} else {
			ims_call_provisional(false);
		}
		return;
	}
	sip_answer(405, "Method Not Allowed", NULL, NULL, NULL);
}

/*
 * b1v178: b1v177's first connected VoLTE call was released by the SBC 4 s in ("sbrs release inactive media"): no RTP.
 * Until the CP's voice engine (CPVE, IPC 0x16) carries the voice, RTP from here every 20 ms: AMR NO_DATA frames
 * (bandwidth-efficient {CMR 15, F 0, FT 15, Q 1} = f7 c0; octet-aligned f0 7c), in early media and the call
 */
static void
ims_rtp_tick(uint32_t ms)
{
	struct ims_dialog *c = &icall;
	static uint32_t last, seq, ts, ssrc, calls_seen, codec_seen;
	static int dtmf_ev = -1;
	static uint32_t dtmf_ts, dtmf_n, dtmf_gap;
	static uint8_t pkt[20 + 8 + 12 + 64], to[4];
	bool live = (c->st == 2 || c->st == 3 || c->st == 11) && c->remote_port != 0 && c->remote_ip[0] != 0;

	if (!live || ims_ip[0] == 0) {
		if (voice_call.active) {
			voice_set(false, false, false, 0, 0);
		}
		return;
	}
	if (calls_seen != ims_calls + (c->mt ? 0x10000u : 0)) {
		/* a new call: its address, a new SSRC */
		const char *p = c->remote_ip;

		calls_seen = ims_calls + (c->mt ? 0x10000u : 0);
		for (int i = 0; i < 4; i++) {
			to[i] = (uint8_t)dec_of(p);
			while (*p >= '0' && *p <= '9') {
				p++;
			}
			if (*p == '.') {
				p++;
			}
		}
		ssrc = ims_rand32();
		seq = ims_rand32() & 0xffff;
		ts = ims_rand32();
		ims_rtp_out = 0;
		ims_rtp_in = 0;
		ims_rtp_in_bytes = 0;
		ims_rtp_gaps = 0;
		ims_rtp_seq_have = false;
		vdump_down = vdump_up = 0;
		printf("shannon: 6: ims: call: RTP from :%u to the far end's %u.%u.%u.%u:%u, payload %d (%s), every 20 ms\n",
		    IMS_RTP_PORT, to[0], to[1], to[2], to[3], c->remote_port, c->pt, c->octet ? "octet-aligned" : "bandwidth-efficient");
		codec_seen = ~0u;
		last = ms - 20;
		dtmf_ev = -1;
		dtmf_gap = 0;
		dtmf_took = dtmf_put;   /* (keys from before this call: not sent) */
	}
	uint32_t codec = (uint32_t)c->pt | (c->pt_wb ? 0x100u : 0) | (c->octet ? 0x200u : 0) | (c->modeset << 16);

	if (codec != codec_seen) {
		/*
		 * b1v181: the voice to the plug-in: our encoder's mode the best the far end allows of AMR-WB 12.65 (mode 2, what
		 * every AMR-WB network takes) and AMR 12.2 (7); the lowest it allows if none of those
		 */
		uint32_t top = c->pt_wb ? 2 : 7, mode = top, set = c->modeset;

		if (set != 0 && (set & ((2u << top) - 1)) != 0) {
			mode = 31 - (uint32_t)__builtin_clz(set & ((2u << top) - 1));
		} else if (set != 0) {
			mode = (uint32_t)__builtin_ctz(set);
		}
		codec_seen = codec;
		voice_set(true, c->pt_wb, c->octet, mode, (uint32_t)c->pt);
		printf("shannon: 6: ims: call: the voice: %s %s, mode %u (mode-set %#x), payload %d, to /dev/hakios-voice\n",
		    c->pt_wb ? "AMR-WB" : "AMR", c->octet ? "octet-aligned" : "bandwidth-efficient", mode, set, c->pt);
	}
	if (ms - last > 200) {
		last = ms - 20;         /* (the thread was away: no burst) */
	}
	for (int burst = 0; burst < 4 && ms - last >= 20; burst++) {
	last += 20;
	uint8_t ours[64];
	uint32_t pl = voice_up_take(ours), ul;
	uint8_t *u = pkt + 20, *r = u + 8;
	int send_pt = c->pt;
	bool mark = ims_rtp_out == 0;

	/* b1v184: a key: telephone-events in the voice's place, all with the timestamp of the tone's start */
	if (dtmf_ev < 0 && dtmf_gap > 0) {
		dtmf_gap--;
	} else if (dtmf_ev < 0 && dtmf_took != __atomic_load_n(&dtmf_put, __ATOMIC_ACQUIRE) && c->tev >= 0) {
		dtmf_ev = dtmf_event(dtmf_q[dtmf_took % DTMF_QUEUE]);
		dtmf_took++;
		dtmf_ts = ts;
		dtmf_n = 0;
		mark = true;
		printf("shannon: 6: ims: call: a key sent as DTMF (telephone-event %d, %u Hz)\n", c->tev,
		    c->tev_rate ? c->tev_rate : 8000);
	}
	if (dtmf_ev >= 0) {
		/* 5 packets of the tone (100 ms), then 3 of its end; the duration in the event's clock */
		uint32_t step = (c->tev_rate ? c->tev_rate : 8000) / 50, end = dtmf_n >= 5;
		uint32_t dur = (end ? 5 : dtmf_n + 1) * step;

		ours[0] = (uint8_t)dtmf_ev;
		ours[1] = (uint8_t)((end ? 0x80 : 0) | 10);     /* E, volume -10 dBm0 */
		ours[2] = (uint8_t)(dur >> 8);
		ours[3] = (uint8_t)dur;
		pl = 4;
		send_pt = c->tev;
		if (++dtmf_n >= 8) {
			dtmf_ev = -1;
			dtmf_sent++;
			dtmf_gap = 3;
		}
	}
	if (pl > 4 && send_pt == c->pt && vdump_up < vdump_limit()) {
		vdump("up", ++vdump_up, (uint32_t)send_pt, seq, ours, pl);
	}
	if (pl == 0) {
		/* nothing from the plug-in: NO_DATA */
		ours[0] = c->octet ? 0xf0 : 0xf7;
		ours[1] = c->octet ? 0x7c : 0xc0;
		pl = 2;
	}
	ul = 8 + 12 + pl;

	ip4_head(pkt, 17, to, ul);
	u[0] = (uint8_t)(IMS_RTP_PORT >> 8);
	u[1] = (uint8_t)IMS_RTP_PORT;
	u[2] = (uint8_t)(c->remote_port >> 8);
	u[3] = (uint8_t)c->remote_port;
	u[4] = (uint8_t)(ul >> 8);
	u[5] = (uint8_t)ul;
	u[6] = u[7] = 0;
	r[0] = 0x80;
	r[1] = (uint8_t)((send_pt & 0x7f) | (mark ? 0x80 : 0));
	r[2] = (uint8_t)(seq >> 8);
	r[3] = (uint8_t)seq;
	{
		uint32_t t = send_pt == c->pt ? ts : dtmf_ts;

		r[4] = (uint8_t)(t >> 24);
		r[5] = (uint8_t)(t >> 16);
		r[6] = (uint8_t)(t >> 8);
		r[7] = (uint8_t)t;
	}
	r[8] = (uint8_t)(ssrc >> 24);
	r[9] = (uint8_t)(ssrc >> 16);
	r[10] = (uint8_t)(ssrc >> 8);
	r[11] = (uint8_t)ssrc;
	memcpy(r + 12, ours, pl);
	l4_sum(pkt);
	if (pdp_send(ims_ch, pkt, 20 + ul)) {
		ims_rtp_out++;
	}
	seq = (seq + 1) & 0xffff;
	ts += c->pt_wb ? 320 : 160;
	}
}

/* every ms from ims_step: retransmissions, the test dial, the call's end timers */
static void
ims_call_tick(uint32_t ms)
{
	struct ims_dialog *c = &icall;
	uint32_t now;
	static uint32_t test_at, test_done, last;

	ims_now_ms = ms;
	ims_rtp_tick(ms);
	if (ms - last < 100) {
		return;
	}
	last = ms;
	now = ms;
	/* MO INVITE without any answer: again at +2, +4, +8 s (timer A), given up at 32 s */
	if (!c->mt && c->st == 1 && c->tries > 0 && now - c->sent_at >= (2000u << (c->tries - 1))) {
		if (c->tries >= 4) {
			printf("shannon: 6: ims: call: no answer at all to the INVITE\n");
			ims_call_end("no answer to the INVITE");
		} else {
			c->tries++;
			c->sent_at = now;
			ims_request(c, "INVITE", c->inv_cseq, c->branch, c->mo_extra, c->mo_sdp, NULL);
		}
	}
	/* MT 200 not ACKed: again each 2 s, 4 times */
	if (c->mt && c->answered && c->st == 10 && now - c->sent_at >= 2000 && c->ans_tries < 4) {
		c->ans_tries++;
		c->sent_at = now;
		ims_call_answer_send();
	}
	if (c->mt && c->answered && c->st == 10 && c->ans_tries >= 4 && now - c->sent_at >= 4000) {
		c->st = 11;     /* no ACK seen: run it anyway */
		call_state = 3;
	}
	/* MT: a reliable 183 out and neither PRACK nor UPDATE let it ring: ring anyway after 3 s */
	if (c->mt && c->st == 10 && c->reliable_sent && !c->ringing_sent && now - c->started >= 3000) {
		ims_call_provisional(false);
	}
	if (ims_redial_at != 0 && now >= ims_redial_at) {
		ims_redial_at = 0;
		if (call_state == 1 && c->st == 0 && !ims_call_dial(ims_redial_num)) {
			ims_call_end("the redial failed");
		}
	}
	/* MO ringing for too long (VIETTEL ringback_timer 120 s) */
	if (!c->mt && c->st == 2 && now - c->started > 125000) {
		ims_request(c, "CANCEL", c->inv_cseq, c->branch, NULL, NULL, NULL);
		ims_call_end("no answer in 125 s: CANCEL");
	}
	/*
	 * b1v179 the incoming self test (s10_volte_mt=1): 20 s after the registration SIM 2 calls SIM 1's own number (the
	 * P-Associated-URI's, never said) by CS; SIM 1's IMS INVITE answered 4 s after it rings, hung up 20 s later
	 */
	{
		static uint32_t mt_test = 2, mt_at, mt_answer_at, mt_up_at;

		if (mt_test == 2) {
			mt_test = 0;
			PE_parse_boot_argn("s10_volte_mt", &mt_test, sizeof(mt_test));
		}
		if (mt_test == 1 && ims_registered && strchr(ims_pau, '+') != NULL) {
			if (mt_at == 0) {
				mt_at = now + 20000;
			} else if (mt_at != 1 && now >= mt_at && call_state != 1 && call_state != 2 && call_state != 3) {
				const char *u = strchr(ims_pau, '+');
				size_t k = 0;

				while (u[k] == '+' || (u[k] >= '0' && u[k] <= '9')) {
					k++;
				}
				snprintf(call_number, sizeof(call_number), "%.*s", (int)k, u);
				call_command_slot = 1;
				call_command = 1;
				mt_at = 1;
				printf("shannon: 6: ims: call: the incoming self test: SIM 2 calls SIM 1 by CS (%u digits)\n", (uint32_t)k - 1);
			}
			if (c->mt && c->st == 10 && !c->answered) {
				if (mt_answer_at == 0) {
					mt_answer_at = now + 4000;
				} else if (now >= mt_answer_at) {
					printf("shannon: 6: ims: call: the incoming self test: answering\n");
					ims_call_answer();
					mt_up_at = now;
				}
			}
			if (mt_up_at != 0 && now - mt_up_at >= 20000) {
				printf("shannon: 6: ims: call: the incoming self test: hanging up\n");
				mt_up_at = 0;
				ims_call_hangup();
				mt_test = 3;
			}
		}
	}
	/*
	 * the self test (s10_vt=NUMBER boot-arg, digits): once, 15 s after the registration, a VoLTE call to it,
	 * hung up 30 s later
	 */
	if (!test_done && ims_registered) {
		static char tnum[24];
		static bool parsed;

		if (!parsed) {
			parsed = true;
			if (!PE_parse_boot_arg_str("s10_vt", tnum, sizeof(tnum))) {
				tnum[0] = 0;
			}
		}
		if (tnum[0] == 0) {
			test_done = 1;
		} else if (test_at == 0) {
			test_at = now + 15000;
		} else if (now >= test_at && c->st == 0 && call_state != 1 && call_state != 2 && call_state != 3) {
			printf("shannon: 6: ims: call: the self test: dialing over VoLTE\n");
			if (ims_call_dial(tnum)) {
				call_state = 1;
				call_slot = 1;
			}
			test_done = now;
		}
	} else if (test_done > 1 && now - test_done >= 30000) {
		printf("shannon: 6: ims: call: the self test: hanging up (%s)\n", c->st != 0 ? "VoLTE" : "CS or none");
		if (c->st != 0) {
			ims_call_hangup();
		} else if (call_state >= 1 && call_state <= 3) {
			call_command_slot = 0;
			call_command = 2;
		}
		test_done = 1;
	}
}

static void
ims_register(void)
{
	static uint32_t cseq;
	char domain[64], sip[1400];
	uint8_t pkt[1500];
	int n;

	if (strlen(ims_imsi) < 6 || ims_pcscf[0][0] == 0) {
		printf("shannon: 6: ims: REGISTER not sent: %s\n", ims_pcscf[0][0] ? "no IMSI" : "no P-CSCF");
		return;
	}
	snprintf(domain, sizeof(domain), "ims.mnc0%c%c.mcc%c%c%c.3gppnetwork.org", ims_imsi[3], ims_imsi[4], ims_imsi[0],
	    ims_imsi[1], ims_imsi[2]);
	if (ims_home[0] != 0) {
		snprintf(domain, sizeof(domain), "%s", ims_home);       /* b1v172: the ISIM's own */
	}
	char impi[100];

	if (ims_impi[0] != 0) {
		snprintf(impi, sizeof(impi), "%s", ims_impi);
	} else {
		snprintf(impi, sizeof(impi), "%s@%s", ims_imsi, domain);
	}
	cseq++;
	/* b1v136: the second REGISTER to the second P-CSCF, when the network gave one */
	const uint8_t *to = (cseq % 2 == 0 && ims_pcscf[1][0] != 0) ? ims_pcscf[1] : ims_pcscf[0];
	/*
	 * b1v168: b1v167's REGISTER (the first ever answered) got 503 Service Unavailable. Three forms in turn:
	 * 1 as b1v167; 2 Samsung's (algorithm=AKAv1-MD5, gruu, +g.3gpp.smsip, +sip.instance of the IMEI,
	 * P-Access-Network-Info, a Samsung IMS User-Agent); 3 form 2 without sec-agree.
	 */
	uint32_t form = (cseq - 1) % 3 + 1;

	if (ims_restarts && form == 3) {
		cseq++;         /* b1v175: a restart wants sec-agree: forms 1 and 2 only */
		form = 1;
	}
	/*
	 * b1v169: the public identity, the ISIM's IMPU (else sip:+<MSISDN>@domain) when it was read; the user part of the
	 * Contact the same
	 */
	char impu[112], cuser[64];

	if (strncmp(ims_impu, "tel:", 4) == 0 && strlen(ims_impu) < 4 + sizeof(cuser)) {
		snprintf(cuser, sizeof(cuser), "%s", ims_impu + 4);    /* a tel: IMPU: as sip:<number>@domain */
		snprintf(impu, sizeof(impu), "sip:%s@%s", cuser, domain);
	} else if (ims_impu[0] != 0) {
		const char *a = strchr(ims_impu, '@'), *c = strchr(ims_impu, ':');
		size_t ul = a && c && a > c ? (size_t)(a - c - 1) : 0;

		snprintf(impu, sizeof(impu), "%s", ims_impu);
		if (ul >= sizeof(cuser)) {
			ul = sizeof(cuser) - 1;
		}
		memcpy(cuser, c ? c + 1 : ims_imsi, ul ? ul : strlen(ims_imsi));
		cuser[ul ? ul : strlen(ims_imsi)] = 0;
	} else {
		snprintf(impu, sizeof(impu), "sip:%s@%s", ims_imsi, domain);
		snprintf(cuser, sizeof(cuser), "%s", ims_imsi);
	}
	char inst[80] = "", ua[48] = "HakiOS";
	const char *alg = "", *sup = "path, sec-agree", *tags = "";
	char secag[300];

	if (form >= 2) {
		alg = ",algorithm=AKAv1-MD5";
		sup = form == 3 ? "path, gruu" : "path, gruu, sec-agree";
		tags = "";      /* b1v175: no +g.3gpp.smsip: SMS stays on SGs (b1v122) */
		if (strlen(cellular_imei) >= 14) {
			snprintf(inst, sizeof(inst), ";+sip.instance=\"<urn:gsma:imei:%.8s-%.6s-0>\"", cellular_imei, cellular_imei + 8);
		}
		snprintf(ua, sizeof(ua), "SM-G973F-G973FXXSGHWC1 Samsung IMS 6.0");
	}
	if (form == 3) {
		secag[0] = 0;
	} else {
		snprintf(secag, sizeof(secag),
		    "Require: sec-agree\r\n"
		    "Proxy-Require: sec-agree\r\n"
		    "Security-Client: ipsec-3gpp;prot=esp;mod=trans;spi-c=%u;spi-s=%u;port-c=%u;port-s=%u;alg=hmac-sha-1-96;ealg=null\r\n",
		    IMS_SPI_C, IMS_SPI_S, IMS_PORT_C, IMS_PORT_S);
	}
	n = snprintf(sip, sizeof(sip),
	    "REGISTER sip:%s SIP/2.0\r\n"
	    "Via: SIP/2.0/UDP %u.%u.%u.%u:5060;branch=z9hG4bK-hakios-reg%u;rport\r\n"
	    "Max-Forwards: 70\r\n"
	    "From: <%s>;tag=hakiosreg%u\r\n"
	    "To: <%s>\r\n"
	    "Call-ID: hakios-reg%u@%u.%u.%u.%u\r\n"
	    "CSeq: %u REGISTER\r\n"
	    "Contact: <sip:%s@%u.%u.%u.%u:5060>;expires=600000;+g.3gpp.icsi-ref=\"urn%%3Aurn-7%%3A3gpp-service.ims.icsi.mmtel\"%s%s\r\n"
	    "Authorization: Digest username=\"%s\",realm=\"%s\",nonce=\"\",uri=\"sip:%s\",response=\"\"%s\r\n"
	    "Expires: 600000\r\n"
	    "%s"
	    "Supported: %s\r\n"
	    "%s"
	    "Allow: INVITE, ACK, CANCEL, BYE, UPDATE, PRACK, MESSAGE, OPTIONS, NOTIFY, REFER, INFO\r\n"
	    "User-Agent: %s\r\n"
	    "Content-Length: 0\r\n\r\n",
	    domain, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], cseq, impu, form, impu,
	    form, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], cseq, cuser, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3],
	    tags, inst, impi, domain, domain, alg,
	    form >= 2 ? "P-Access-Network-Info: 3GPP-E-UTRAN-FDD\r\n" : "", sup, secag, ua);
	if (n <= 0 || n + 28 > (int)sizeof(pkt)) {
		return;
	}
	if (form == 1) {
		/* the identities the protected REGISTER repeats (b1v173) */
		snprintf(ims_l_domain, sizeof(ims_l_domain), "%s", domain);
		snprintf(ims_l_impi, sizeof(ims_l_impi), "%s", impi);
		snprintf(ims_l_impu, sizeof(ims_l_impu), "%s", impu);
		snprintf(ims_l_cuser, sizeof(ims_l_cuser), "%s", cuser);
	}
	uint8_t *udp = pkt + 20;

	/* from 5060 again (b1v167), Samsung's self_port: b1v139's 5070 was for answers that never came because pktproc,
	 * which brings every UDP and TCP packet down, was never set up */
	udp[0] = 5060 >> 8;
	udp[1] = 5060 & 0xff;
	udp[2] = 0x13;
	udp[3] = 0xc4;
	udp[4] = (uint8_t)((8 + n) >> 8);
	udp[5] = (uint8_t)(8 + n);
	udp[6] = udp[7] = 0;
	memcpy(udp + 8, sip, (size_t)n);
	ip4_head(pkt, 17, to, 8 + (uint32_t)n);
	l4_sum(pkt);
	ims_tcp_syn(ims_ch, 5060);
	ims_udp_trace(ims_ch);
	if (pdp_send(ims_ch, pkt, 28 + (uint32_t)n)) {
		printf("shannon: 6: ims: REGISTER %u, form %u, as %s (%d bytes, from 5060) with a TCP SYN from 40000 and UDP TTL 1-3 up ch %u to %u.%u.%u.%u:5060\n", cseq, form,
		    ims_impu[0] ? "the SIM's IMPU" : "the IMSI's IMPU", n, ims_ch, to[0],
		    to[1], to[2], to[3]);
	}
}

/* REGISTER over IPv6 UDP, from [ours]:5060 to [P-CSCF]:5060 (b1v144) */
/* b1v162: is SIP over TCP open on the IPv6 P-CSCF? A SYN to its 5060 (a SYN-ACK or a RST is printed by pdp_packet) */
static void
ims_syn6(const uint8_t to[16])
{
	static uint32_t isn = 0x48616b69;
	uint8_t pkt[60];
	uint8_t *tcp = pkt + 40;

	memset(pkt, 0, sizeof(pkt));
	tcp[0] = 0x9c;                  /* from 40000 */
	tcp[1] = 0x40;
	tcp[2] = 0x13;                  /* to 5060 */
	tcp[3] = 0xc4;
	isn += 0x10000;
	tcp[4] = (uint8_t)(isn >> 24);
	tcp[5] = (uint8_t)(isn >> 16);
	tcp[6] = (uint8_t)(isn >> 8);
	tcp[7] = (uint8_t)isn;
	tcp[12] = 0x50;                 /* 20 bytes of header */
	tcp[13] = 0x02;                 /* SYN */
	tcp[14] = 0xff;
	tcp[15] = 0xff;
	ip6_head(pkt, 6, ims_ip6, to, 20, 64);
	l6_sum(pkt);
	pdp_send(ims_ch, pkt, 60);
}

static void
ims_register6(void)
{
	static uint32_t cseq;
	char domain[64], host[48], sip[1400];
	uint8_t pkt[1500];
	int n;

	if (!ims_have6 || ims_pcscf6[0][0] == 0 || strlen(ims_imsi) < 6) {
		printf("shannon: 6: ims: no IPv6 REGISTER: %s\n", !ims_have6 ? "no IPv6 address (no router advertisement)" :
		    ims_pcscf6[0][0] == 0 ? "no IPv6 P-CSCF" : "no IMSI");
		return;
	}
	snprintf(domain, sizeof(domain), "ims.mnc0%c%c.mcc%c%c%c.3gppnetwork.org", ims_imsi[3], ims_imsi[4], ims_imsi[0],
	    ims_imsi[1], ims_imsi[2]);
	ip6_str(host, sizeof(host), ims_ip6);
	cseq++;
	const uint8_t *to = (cseq % 2 == 0 && ims_pcscf6[1][0] != 0) ? ims_pcscf6[1] : ims_pcscf6[0];
	n = snprintf(sip, sizeof(sip),
	    "REGISTER sip:%s SIP/2.0\r\n"
	    "Via: SIP/2.0/UDP [%s]:5060;branch=z9hG4bK-hakios-reg6-%u;rport\r\n"
	    "Max-Forwards: 70\r\n"
	    "From: <sip:%s@%s>;tag=hakiosreg6\r\n"
	    "To: <sip:%s@%s>\r\n"
	    "Call-ID: hakios-reg6@[%s]\r\n"
	    "CSeq: %u REGISTER\r\n"
	    "Contact: <sip:%s@[%s]:5060>;expires=600000;+g.3gpp.icsi-ref=\"urn%%3Aurn-7%%3A3gpp-service.ims.icsi.mmtel\";+g.3gpp.smsip\r\n"
	    "Authorization: Digest username=\"%s@%s\",realm=\"%s\",nonce=\"\",uri=\"sip:%s\",response=\"\"\r\n"
	    "Expires: 600000\r\n"
	    "Require: sec-agree\r\n"
	    "Proxy-Require: sec-agree\r\n"
	    "Supported: path, sec-agree\r\n"
	    "Security-Client: ipsec-3gpp;prot=esp;mod=trans;spi-c=%u;spi-s=%u;port-c=5000;port-s=6000;alg=hmac-sha-1-96;ealg=null\r\n"
	    "Allow: INVITE, ACK, CANCEL, BYE, UPDATE, PRACK, MESSAGE, OPTIONS, NOTIFY\r\n"
	    "User-Agent: HakiOS\r\n"
	    "Content-Length: 0\r\n\r\n",
	    domain, host, cseq, ims_imsi, domain, ims_imsi, domain, host, cseq, ims_imsi, host, ims_imsi, domain, domain, domain,
	    0x5861u + cseq * 2, 0x5862u + cseq * 2);
	if (n <= 0 || n + 48 > (int)sizeof(pkt)) {
		return;
	}
	uint8_t *udp = pkt + 40;

	udp[0] = udp[2] = 0x13;
	udp[1] = udp[3] = 0xc4;
	udp[4] = (uint8_t)((8 + n) >> 8);
	udp[5] = (uint8_t)(8 + n);
	udp[6] = udp[7] = 0;
	memcpy(udp + 8, sip, (size_t)n);
	ip6_head(pkt, 17, ims_ip6, to, 8 + (uint32_t)n, 64);
	l6_sum(pkt);
	ims_echo6(to);
	/* b1v162: the UL ring's read end before: if the CP never moves it, nothing of ours leaves */
	uint16_t ul_rp = ipc_word16(sbd_rp(0, SBD_ID_MPDP)), ul_wp = ipc_word16(sbd_wp(0, SBD_ID_MPDP));

	if (pdp_send(ims_ch, pkt, 48 + (uint32_t)n)) {
		char a[48];

		ip6_str(a, sizeof(a), to);
		ims_reg6_sent = cseq;
		ims_syn6(to);
		printf("shannon: 6: ims: IPv6 REGISTER %u (%d bytes), an echo and a TCP SYN up ch %u to [%s]:5060; UL ring rp %u wp %u "
		    "before, rp %u now\n", cseq, n, ims_ch, a, ul_rp, ul_wp, ipc_word16(sbd_rp(0, SBD_ID_MPDP)));
	}
}

static void
ims_step(uint32_t ms)
{
	/* IPv4v6 = 6 (b1v143): Samsung's imsprofile.json "VIETTEL VOLTE" has ipver ipv4v6, support_ipsec, mss_size 1180;
	 * over IPv4 alone the P-CSCFs answered pings only, never SIP */
	/*
	 * (b1v159 had it off: calls failed all the same, cause 0x18 -- from b1v153 the phone sat at -105..-115 dBm, 1-2 bars,
	 * where b1v151's connected at -75 dBm and fell back to 3G: the signal, not the IMS context)
	 */
	static uint32_t want = 1, cid = 3, type = 6, at, state;
	static bool args;

	if (!args) {
		args = true;
		PE_parse_boot_argn("s10_ims", &want, sizeof(want));
		PE_parse_boot_argn("s10_ims_cid", &cid, sizeof(cid));
		PE_parse_boot_argn("s10_ims_type", &type, sizeof(type));
	}
	/*
	 * b1v158: nothing of the IMS context while a call dials, rings or runs (b1v157: two calls failed, cause 0x18, while
	 * an IMS activation hung unanswered), and 30 s between a refusal and the next definition, eight at most a run (the
	 * network backs off a device that keeps asking)
	 */
	static uint32_t hold_until, defines;
	/*
	 * b1v191: the REGISTERs of state 7 (sent7 of them so far), and whether a CS call held the registration up. A call
	 * dialled before the registration was done went to 3G (CSFB); the REGISTERs sent then and right after it, while the
	 * phone was still on 3G, were never answered and used up the six of the run: no VoLTE until the next boot (runs
	 * v191b/c; v191d, no early call: REGISTERED at 74 s).
	 */
	static uint32_t sent7, last7;
	static bool held_by_call;

	if (ims_registered) {
		ims_call_tick(ms);      /* b1v174: VoLTE calls */
	}
	if (call_state >= 1 && call_state <= 3) {
		if (state >= 3 && state < 9 && ms % 250 == 0) {
			ap2cp_msg(MASK_INT_VALID | MASK_SEND_DATA);     /* the SIP of a VoLTE call goes on */
		}
		if (!ims_registered && state >= 3 && state < 9) {
			held_by_call = true;
		}
		return;
	}
	if (held_by_call) {
		/* the call is over: 5 s to be back on LTE, then the registration again, its tries counted afresh */
		held_by_call = false;
		if (!ims_registered && state >= 3 && state < 9) {
			if (ims_challenged && !ims_aka_ok) {
				ims_challenged = ims_have_chal = ims_auth_sent = false;      /* that challenge's REGISTER was lost */
			}
			sent7 = 0;
			at = state == 7 ? ms - 10000 : ms;
			printf("shannon: 6: ims: a CS call held the registration up (state %u): again in %u s\n", state,
			    state == 7 ? 5 : state == 4 ? 20 : state == 6 ? 15 : 3);
		}
	}
	if (ims_refused && (state < 3 || state == 9)) {
		hold_until = ms + 30000;
	}
	if (ims_refused && type == 5 && (state < 3 || state == 9)) {
		ims_refused = 0;
		printf("shannon: 6: ims: PDP type 5 (IPv6) refused: cid %u back to IPv4v6 (then IPv6 again)\n", cid);
		type = 6;
		state = 0;
		return;
	}
	if (ims_refused && type == 6 && (state < 3 || state == 9)) {
		/* (b1v156: "03 03 ff" straight after a refused IPv6 one: the old teardown's; IPv4v6 asked once more) */
		static uint32_t refused6;

		if (refused6++ < 1) {
			ims_refused = 0;
			printf("shannon: 6: ims: PDP type 6 refused: cid %u defined as IPv4v6 once more\n", cid);
			state = 0;
			return;
		}
	}
	if (ims_refused && type != 2 && (state < 3 || state == 9)) {
		ims_refused = 0;
		printf("shannon: 6: ims: PDP type %u refused (0d10 \"03 03\"): defining cid %u again as IPv4\n", type, cid);
		type = 2;
		state = 0;
		return;
	}
	static uint32_t summary_at;

	if (ms - summary_at >= 30000) {
		/* the IP bearers' packets so far, per PDP channel (stage 2a) */
		char line[200];
		int len = 0;

		summary_at = ms;
		for (uint32_t k = 0; k < 16; k++) {
			if (pdp_packets[k] != 0 && len < (int)sizeof(line) - 32) {
				len += snprintf(line + len, sizeof(line) - len, " ch %u: %u (%u bytes);", PDP_CH_FIRST + k, pdp_packets[k],
				    pdp_bytes[k]);
			}
		}
		printf("shannon: 6: pdp: at %u ms:%s\n", ms, len ? line : " no packet from the IP bearers yet");
		if (icall.st != 0) {
			printf("shannon: 6: ims: call: in progress (state %d%s): RTP out %u, in %u\n", icall.st, icall.mt ? ", incoming" : "",
			    ims_rtp_out, ims_rtp_in);
		}
		if (ims_auth_regs != 0) {
			printf("shannon: 6: ims: protected REGISTERs %u, ESP out %u, ESP in %u (%u failed integrity), %s\n", ims_auth_regs,
			    ims_esp_seq, ims_esp_in, ims_esp_bad, ims_registered ? "REGISTERED" : "not registered yet");
		}
		/* the IMS context, again (b1v151: the klog ring keeps two minutes; the bring-up is at 40-100 s) */
		char a6[48] = "none", p6[48] = "none";

		if (ims_have6) {
			ip6_str(a6, sizeof(a6), ims_ip6);
		}
		if (ims_pcscf6[0][0] != 0) {
			ip6_str(p6, sizeof(p6), ims_pcscf6[0]);
		}
		printf("shannon: 6: ims: now: state %u, PDP type %u, IPv4 %u.%u.%u.%u, IPv6 %s, IPv6 P-CSCF %s, IPv6 REGISTERs %u, the last REGISTER answer %u\n", state,
		    type, ims_ip[0], ims_ip[1], ims_ip[2], ims_ip[3], a6, p6, ims_reg6_sent, ims_reg_code);
		printf("shannon: 6: ims: multipdp UL ring: rp %u wp %u (the CP takes what is between)\n",
		    ipc_word16(sbd_rp(0, SBD_ID_MPDP)), ipc_word16(sbd_wp(0, SBD_ID_MPDP)));
		if (zmc != NULL) {
			printf("shannon: 6: pktproc: %u packets down so far, %u bad; fore %u rear %u, num %u\n", pktproc_seen,
			    pktproc_bad, pktproc_get32(12), pktproc_get32(16), pktproc_get32(4));
		}
		for (uint32_t at = 0; at < ims_ra_n; at += 32) {
			char hex[3 * 32 + 1];

			hex_of(hex, ims_ra + at, ims_ra_n - at < 32 ? ims_ra_n - at : 32);
			printf("shannon: 6: ims: the router advertisement +%u:%s\n", at, hex);
		}
		for (uint32_t at = 0; at < ims_cfg_n; at += 32) {
			char hex[3 * 32 + 1];

			hex_of(hex, ims_cfg + at, ims_cfg_n - at < 32 ? ims_cfg_n - at : 32);
			printf("shannon: 6: ims: the IPv4v6 0d09 +%u:%s\n", at, hex);
		}
	}
	/*
	 * b1v136: the CP let our UL packets (and so their answers) out only when the next one came: the echoes of 50.6 s
	 * and 70.7 s answered together at 73.8 s, 70 ms after the REGISTER (b1v135). While the IMS bearer is up, the
	 * doorbell again every 250 ms, as if a packet had gone up: an empty ring costs the CP a look.
	 */
	if (state >= 3 && state < 9 && ms % 250 == 0) {
		ap2cp_msg(MASK_INT_VALID | MASK_SEND_DATA);
	}
	if (ims_have_chal && !ims_auth_sent) {
		uint8_t a[35] = { 0, 16 };

		memcpy(a + 2, ims_rand, 16);
		a[18] = 16;
		memcpy(a + 19, ims_autn, 16);
		ims_auth_sent = true;
		fmt_send(0x05, 0x09, 0x02, a, sizeof(a));
		printf("shannon: 6: ims: the AKA challenge to the ISIM: 0509 GET, auth type 0 (IMS), RAND and AUTN 16 bytes each\n");
	}
	/*
	 * b1v175: three protected REGISTERs and no answer: the registration from the start (a new challenge, a new SA),
	 * twice at most a run
	 */
	if (ims_aka_ok && !ims_registered && ims_auth_regs >= 3 && ms - ims_auth_at >= 10000 && ims_restarts < 2) {
		ims_restarts++;
		ims_challenged = ims_have_chal = ims_auth_sent = ims_aka_ok = false;
		ims_auth_regs = 0;
		ims_srv_spis = 0;
		printf("shannon: 6: ims: no answer to the protected REGISTERs: registering from the start (%u)\n", ims_restarts);
		if (ims_ip[0] != 0 && ims_pcscf[0][0] != 0) {
			ims_register();
		}
	}
	/* b1v173: the challenge answered inside the SA, 3 tries 5 s apart, until a 200 */
	if (ims_aka_ok && ims_srv_spis != 0 && !ims_registered && ims_auth_regs < 3 && (ims_auth_regs == 0 || ms - ims_auth_at >= 5000)) {
		ims_auth_at = ms;
		ims_register_auth();
	}
	if (want && state == 3 && ms - at >= 1000 && ms - at < 1005) {
		/*
		 * b1v138: IPC_GPRS mobile data setting (0d1d SET {data on, roaming}, libsec-ril IpcTxSetMobileDataSetting): the
		 * RIL sends it at start; without it the CP may hold user data back -- the echoes went, SIP and TCP never answered
		 */
		uint8_t on[2] = { 1, 0 };

		fmt_send(0x0d, 0x1d, 0x03, on, 2);
		printf("shannon: 6: ims: mobile data setting: on, no roaming (0d1d)\n");
		uint8_t attach_cid = 0x14;

		fmt_send(0x0d, 0x09, 0x02, &attach_cid, 1);     /* IP config GET of the attach's context (b1v140) */
	}
	if (want && ((state == 3 && ms - at >= 2000) || (state == 4 && ms - at >= 20000))) {
		if (ims_ip[0] != 0) {
			ims_probe();    /* twice, 20 s apart (not on an IPv6-only context: no IPv4 address) */
		}
		inet_probe();
		if (ims_pcscf6[0][0] != 0) {
			/* b1v162: the RS always (b1v161, its address from 0d09, never sent one, and nothing at all came down) */
			ims_rs();
			if (ims_have6) {
				ims_echo6(ims_pcscf6[0]);
			}
		}
		if (state == 3) {
			fmt_send(0x0a, 0x03, 0x02, NULL, 0);    /* IPC_MISC_ME_IMSIM GET: for the REGISTER */
			if (simio_step == 0) {
				simio_step = 1;
				fmt_send(0x05, 0x0f, 0x02, NULL, 0);    /* IPC_SEC_SIM_APP_INFO GET: the AIDs, then the IMPU */
				printf("shannon: 6: sim: the applications asked (050F), for the ISIM's IMPU\n");
			}
		}
		at = ms;
		state++;
		return;
	}
	if (want && state == 7 && (ims_pcscf6[0][0] != 0 || ims_pcscf[0][0] != 0) && !ims_challenged) {
		/* b1v155: a third at +15 s, then every 20 s (UDP: nothing resends it), eight in all; b1v167 IPv4 too, until
		 * an answer comes (sent7, last7: above) */
		if (ms - at >= 15000 && sent7 < 6 && (sent7 == 0 || ms - last7 >= 20000)) {
			sent7++;
			last7 = ms;
			if (ims_pcscf[0][0] != 0 && ims_ip[0] != 0) {
				ims_register();
			}
			if (ims_pcscf6[0][0] != 0 && ims_have6) {
				ims_register6();
			}
		}
	}
	if (want && ((state == 5 && ms - at >= 3000) || (state == 6 && ms - at >= 15000))) {
		if (ims_ip[0] != 0 && !ims_challenged) {        /* b1v173: a 401 in hand: no new challenge */
			ims_register(); /* twice: UDP, nothing resends it */
		}
		if (ims_pcscf6[0][0] != 0) {
			if (!ims_have6) {
				ims_rs();       /* no advertisement yet: ask again */
			}
			ims_register6();
		}
		at = ms;
		state++;
		return;
	}
	/*
	 * b1v186: not up at the GET (state 9) was the end of it: b1v186's cid 3 came up 34 s after its activation (77 s of
	 * uptime) and nothing was ever registered -- no VoLTE for the whole run. Up later: on as if it had been up then;
	 * still nothing 30 s on: deactivated and made again from the start (the eight definitions' cap still holds).
	 */
	if (want && state == 9 && !ims_refused) {
		if (ims_up && (ims_pcscf[0][0] != 0 || ims_pcscf6[0][0] != 0)) {
			printf("shannon: 6: ims: cid %u came up late, %u ms after the GET: on with the registration\n", cid, ms - at);
			at = ms;
			state = 3;
			return;
		}
		if (ms - at >= 30000 && (call_state == 0 || call_state == 4)) {
			uint8_t d[241] = { 0, (uint8_t)cid };

			printf("shannon: 6: ims: cid %u not up 30 s after the GET: deactivate, then from the start\n", cid);
			ims_deactivating = 1;
			fmt_send(0x0d, 0x04, 0x03, d, sizeof(d));
			ims_up = false;
			at = ms;
			state = 10;
			return;
		}
	}
	if (!want || (state >= 3 && state != 10)) {
		return;
	}
	if (state == 0 && (ms < hold_until || defines >= 8)) {
		static bool said_cap;

		if (defines >= 8 && !said_cap) {
			said_cap = true;
			printf("shannon: 6: ims: eight definitions of cid %u this run: no more\n", cid);
		}
		return;
	}
	if (state == 0) {
		/*
		 * Registered on LTE, ten seconds since (the attach's default bearer up first). Not registered_by[3]: this CP
		 * reports its registration as domain 1 ({21 01 02}); the PS domain GET answers stay "searching" (b1v128).
		 */
		static uint32_t since;

		if (!cells[0].registered || cells[0].radio != 8) {
			since = 0;
			return;
		}
		if (since == 0) {
			since = ms ? ms : 1;
		}
		if (ms - since < 10000) {
			return;
		}
		static const char apn[] = "ims";
		uint8_t d[142] = { 1, (uint8_t)cid, (uint8_t)type };

		memcpy(d + 3, apn, sizeof(apn) - 1);
		/*
		 * b1v130: the P-CSCF asked for (b1v129's answer, 0d09, had the address and MTU, no DNS, no P-CSCF): frame +0x85,
		 * the RIL's PcscfViaPco byte (1 IPv4, 2 IPv6, 3 both, by the protocol), and frame +0x94, "add nw_apn", which
		 * it sets for every APN but the emergency one (IpcTxDefinePdpContext). The data is the frame from +7.
		 */
		/* b1v143: by the RIL's table (IpcTxDefinePdpContext: DataProtocol IP 1 -> 2, IPV6 2 -> 5, IPV4V6 3 -> 6); b1v137
		 * sent 3 -- no PDP type at all -- with the IPv6 PCO, so "03 03" was ours, not Viettel saying no to IPv4v6 */
		d[0x85 - 7] = type == 2 ? 1 : type == 5 ? 2 : 3;
		d[0x94 - 7] = 1;
		printf("shannon: 6: ims: SIM 1 on LTE: DEFINE_PDP_CONTEXT cid %u, APN \"%s\", PDP type %u\n", cid,
		    apn, type);
		fmt_send(0x0d, 0x01, 0x03, d, sizeof(d));
		defines++;
		at = ms;
		state = 1;
	} else if (state == 10 && ms - at >= 4000) {
		/* b1v147: an activation straight after our deactivation is refused ("03 03" each time): the deactivation
		 * drops the context's definition too, so define it again first (state 0), as b1v145's IPv4 retry did */
		at = ms;
		state = 0;
	} else if (state == 1 && ms - at >= 1000) {
		uint8_t d[241] = { 1, (uint8_t)cid };

		printf("shannon: 6: ims: PDP_CONTEXT SET: activate cid %u\n", cid);
		fmt_send(0x0d, 0x04, 0x03, d, sizeof(d));
		at = ms;
		state = 2;
	} else if (state == 2 && ms - at >= 5000) {
		static uint32_t again, lost;

		if (again > 0 && !ims_up && lost < 3) {
			/* the activation after our deactivation brought no address (the CP still tearing down): once more */
			lost++;
			printf("shannon: 6: ims: cid %u not up again yet (%u): activate once more\n", cid, lost);
			at = ms;
			state = 10;
			return;
		}
		/*
		 * b1v167: Samsung's IMS ("VIETTEL VOLTE", ipver ipv4v6) registers over IPv4 (its ImsRegistration records:
		 * mPcscf 10.196.172.1, 10.196.78.53, 10.196.160.36): an IPv4v6 context given IPv4 alone is what Android gets
		 * too. Down and up again only when no P-CSCF came at all.
		 */
		if ((type == 6 || type == 5) && ims_up && ims_pcscf[0][0] == 0 && ims_pcscf6[0][0] == 0 && again < 4 &&
		    (call_state == 0 || call_state == 4)) {
			/*
			 * b1v145: asked IPv4v6, given IPv4 only (b1v144: flags 21 20, P-CSCF 10.196.172.1; b1v143's had the IPv6
			 * P-CSCFs, by 10.196.76.50): Viettel's SIP is on IPv6. Down and up again, up to three times.
			 */
			uint8_t d[241] = { 0, (uint8_t)cid };

			again++;
			ims_deactivating = 1;
			/*
			 * b1v153: four IPv4v6 activations in a row, IPv4 each time. b1v154: IPv6 alone after one went down gave our
			 * IPv6 address and P-CSCFs; b1v156: IPv6 alone as the first activation was refused. So: IPv4v6, then IPv6.
			 */
			/*
			 * b1v166: IPv4v6 three times before IPv6 alone. The one IPv6 packet ever seen down (b1v149's router
			 * advertisement, 2 s after our RS) came on an IPv4v6 context given the IPv6 P-CSCFs (flags 27); on IPv6
			 * alone (b1v154-165) the CP took every packet up and nothing at all came down.
			 */
			type = 6;
			printf("shannon: 6: ims: cid %u came up without a P-CSCF (%u): deactivate, then again as PDP type %u\n", cid, again, type);
			fmt_send(0x0d, 0x04, 0x03, d, sizeof(d));
			ims_up = false;
			memset(ims_pcscf, 0, sizeof(ims_pcscf));
			at = ms;
			state = 10;             /* 4 s for the bearer to go, then state 1 (1 s more) */
			return;
		}
		printf("shannon: 6: ims: PDP_CONTEXT GET: what is up now\n");
		fmt_send(0x0d, 0x04, 0x02, NULL, 0);
		at = ms;
		state = ims_up && (ims_pcscf[0][0] != 0 || ims_pcscf6[0][0] != 0) ? 3 : 9;
	}
}
#else
static void
ims_step(__unused uint32_t ms)
{
}

static __unused void
ims_ipconfig(__unused const volatile uint8_t *d, __unused uint32_t n)
{
}

static __unused void
ims_imsi_from(__unused const volatile uint8_t *d, __unused uint32_t n)
{
}

static void
ims_v6_in(__unused const volatile uint8_t *d, __unused uint32_t n)
{
}
#endif

static void
call_send(void)
{
#ifndef HAKIOS_MODEM
	int command = call_command;

	for (uint32_t s = 0; s < 2; s++) {
		static const uint8_t available[1] = { 0x01 };

		if (sms_ready_due[s]) {
			/* the CP asked (0x0407 / 0x040c NOTI): libsec-ril's IpcTxSetDeviceReady and IpcTxSetMemStatus(room) */
			sms_ready_due[s] = 0;
			fmt_send_to(s, 0x04, 0x07, 0x03, NULL, 0);
			fmt_send_to(s, 0x04, 0x0c, 0x03, available, 1);
			printf("shannon: 6: SIM %u: SMS: the device ready, room for messages\n", s + 1);
			return;
		}
		if (sms_ack_due[s]) {
			uint8_t report[5] = { 0x02, 0x00, 0x00, (uint8_t)sms_ack_tpid[s], 0x00 };

			sms_ack_due[s] = 0;
			fmt_send_to(s, 0x04, 0x06, 0x01, report, 5);
			printf("shannon: 6: SIM %u: SMS in: acknowledged\n", s + 1);
			return;
		}
	}
	if (sms_pause_data && sms_out == sms_in && !sms_pending && link_ms - sms_pause_at >= 2000) {
		printf("shannon: 6: SMS: the queue is empty: mobile data back up\n");
		sms_pause_data = false;
	}
	if (sms_pause_data && link_ms - sms_pause_at >= 30000) {
		printf("shannon: 6: SMS: mobile data held down 30 s: back up\n");
		sms_pause_data = false;
	}
	if (sms_out != sms_in && sms_pause_data && data_busy() && link_ms - sms_pause_at < 10000) {
		/* (waiting for the internet context to go down) */
	} else if (sms_out != sms_in) {
		uint32_t q = sms_out % SMS_QUEUE, n = sms_len[q], s = sms_slot[q] & 1, sca = 1;
		uint8_t data[4 + 12 + 176];

		/*
		 * libsec-ril IpcTxSendSms: {type 0x02 outgoing, 0x02 single / 0x01 more to follow, the domain, the length,
		 * the SMSC address as an SMS's SCA (BuildScaPdu, from the SIM's 0x040a), the TPDU}. b1v114's {.., 0x01, ..,
		 * an empty SMSC} drew GEN_PHONE_RES 0x8001.
		 */
		data[0] = 0x02;
		data[1] = sms_more[q] ? 0x01 : 0x02;
		/*
		 * The domain: 0x00 (libsamsung-ipc's, ConvertDomainToIPC 2). b1v115's 0x02 drew a send result of 0x000b from
		 * the network side (the IMS domain, likely: no IMS here).
		 */
		data[2] = sms_domains[sms_domain_try % 3];
		uint32_t from = s;

		if (!(smsc_len[from] >= 3 && smsc[from][0] >= 2 && smsc[from][0] <= 11 && (smsc[from][1] & 0x80))) {
			from = s ^ 1;           /* (SIM 1's reads "06 00 ..": no type of address; the other SIM's, same carrier) */
		}
		if (sms_retry == 1) {
			from = 2;               /* (the retry: no SMSC given, the CP's own) */
		}
		if (from < 2 && smsc_len[from] >= 3 && smsc[from][0] >= 2 && smsc[from][0] <= 11 && (smsc[from][1] & 0x80) &&
		    smsc[from][0] + 1u <= smsc_len[from]) {
			sca = smsc[from][0] + 1u;  /* {length, type of address, BCD digits} */
			memcpy(data + 4, smsc[from], sca);
		} else {
			data[4] = 0x00;         /* (none known: the CP's own) */
		}
		data[3] = (uint8_t)(sca + n);
		memcpy(data + 4 + sca, sms_tpdu[q], n);
		fmt_send_to(s, 0x04, 0x01, 0x01, data, 4 + sca + n);
		sms_last_q = sms_out;   /* (the counter, not the slot) */
		sms_pending = true;
		sms_retry = sms_retry == 1 ? 2 : 0;
		printf("shannon: 6: SIM %u: an SMS out (%u bytes, the SMSC %s%s, domain %02x%s)\n", s + 1, n, sca > 1 ? "the SIM's" :
		    "none", sms_more[q] ? ", more to follow" : "", data[2], sms_pause_data ? ", mobile data held down" : "");
		sms_out++;
		return;                         /* (one a turn of the link's loop) */
	}
	if (command == 0) {
		return;
	}
	call_command = 0;
	/*
	 * b1v174: SIM 1's calls over VoLTE while IMS is registered (boot-arg s10_volte=0: CS as before); emergency
	 * numbers stay CS
	 */
	{
		uint32_t volte = 1;
		bool sos = strcmp(call_number, "112") == 0 || strcmp(call_number, "113") == 0 || strcmp(call_number, "114") == 0 ||
		    strcmp(call_number, "115") == 0 || strcmp(call_number, "911") == 0;

		PE_parse_boot_argn("s10_volte", &volte, sizeof(volte));
		bool cs_once = ims_cs_fallback;

		ims_cs_fallback = false;
		if (command == 1 && volte && !cs_once && call_command_slot == 0 && ims_registered && ims_aka_ok && !sos &&
		    icall.st == 0 && ims_call_dial(call_number)) {
			call_state = 1;
			call_slot = 1;
			return;
		}
		if (command == 2 && (icall.st != 0 || ims_redial_at != 0)) {
			ims_call_hangup();
			call_state = 4;
			return;
		}
		if (command == 3 && icall.st != 0 && ims_call_answer()) {
			return;
		}
	}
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
	/*
	 * boot-arg s10_csvoice=1: voice by CS (below). Off: b1v123 found the CP's own {03 00} and domain 01 with a
	 * combined attach that SMS goes over (call report TYPE 2) -- the network gives this SIM no CS voice (LAC 0000)
	 * either way -- and with domain 03 the CP attached for PS only (TYPE 1) and every SMS out was refused (0x0002).
	 */
	uint32_t cs_voice = 0;

	PE_parse_boot_argn("s10_csvoice", &cs_voice, sizeof(cs_voice));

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
		fmt_send_to(slot, 0x04, 0x0a, 0x02, NULL, 0);            /* IPC_SMS_SVC_CENTER_ADDR GET: the SMS centre */
		/*
		 * Calls. The CP registers LTE for data and SMS only (IPC_NET_REGIST CS: status 1, LAC 0000), as a phone
		 * with VoLTE does: its voice is meant to go over IMS, which this AP has not. A call then falls back to a
		 * CS network the phone was never attached to, and ends. What libsec-ril tells the CP when there is no
		 * IMS: voice by CS only (IpcTxSetDeviceCapa, IPC_MISC 0x2d SET {pref, pref}; 1 = CS voice only, as
		 * 3GPP 24.008 numbers them) and both domains (IpcTxNetSetServiceDomain, IPC_NET 0x08 SET, 3 = CS + PS).
		 * Asked first, so the log has what the CP had. Nothing here is written to efs.
		 */
		fmt_send_to(slot, 0x0a, 0x2d, 0x02, NULL, 0);            /* IPC_MISC_DEVICE_CAPA GET */
		fmt_send_to(slot, 0x08, 0x08, 0x02, NULL, 0);            /* IPC_NET_SERVICE_DOMAIN GET */
		if (cs_voice) {
			static const uint8_t cs_only[2] = { 0x01, 0x01 }, cs_ps[1] = { 0x03 };

			fmt_send_to(slot, 0x0a, 0x2d, 0x03, cs_only, 2);
			fmt_send_to(slot, 0x08, 0x08, 0x03, cs_ps, 1);
		}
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
			link_ms = ms;
			call_send();
			ims_step(ms);
			data_step(ms);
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
	voice_make();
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
