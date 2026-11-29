/*
 * What the drivers share, kept apart from any one of them, so that each can be left out of the kernel on its own
 * (drivers/<subsystem>/conf, CONFIG_HAKIOS_*: docs/drivers-config.md).
 *
 *   the locks      of the hardware several drivers take turns at: the PMIC arbiter (the buttons, the flashlight, the
 *                  camera's regulators, the PMIC survey), the always-on processor's mailbox, the shared memory's
 *                  allocation and RPMh's sequencer (the Wi-Fi, audio DSP and modem bring-ups, the touch screen's
 *                  supply), and the SMMU's free match registers (Wi-Fi, sound, camera, modem). They were in
 *                  hakios.buttons.c and hakios.wifi.c, which the others then needed in the kernel to link.
 *   kern.hakios    the sysctl node the drivers hang theirs under (it was hakios.battery.c's)
 *   the list       of the drivers this kernel was built with: sysctl kern.hakios.drivers, and a line in the boot log,
 *                  so that a run says what was in it (hakios.drivers.h is made by tools/hakios-config.py kernel).
 */
#include <kern/locks.h>
#include <kern/startup.h>
#include <libkern/libkern.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/reboot.h>
#include <sys/kauth.h>
#include <sys/proc.h>

#include "hakios.drivers.h"

/* kern.hakios: the node every driver of this port hangs its sysctls under (it was hakios.battery.c's) */
SYSCTL_NODE(_kern, OID_AUTO, hakios, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "redwood phone bits");

static LCK_GRP_DECLARE(hakios_platform_lock_group, "hakios-platform");

/*
 * One transfer at a time through the PMIC arbiter for this system, whoever asks: with two at once the arbiter drops
 * one ("the transfer was dropped"), as Linux never lets happen (one lock for the bus). A spin lock: it is taken
 * around a transfer of some tens of microseconds.
 */
static LCK_SPIN_DECLARE(spmi_lock, &hakios_platform_lock_group);

void
hakios_spmi_lock(void)
{
	lck_spin_lock(&spmi_lock);
}

void
hakios_spmi_unlock(void)
{
	lck_spin_unlock(&spmi_lock);
}

/*
 * What the DSPs' starts use while another may be at work beside them: the mailbox to the always-on processor, one
 * message at a time, and the allocation of items in the shared memory (whose hardware lock both take under the same
 * number, so it does not keep the two apart); RPMh's sequencer (TCS 0 of the RSC); a free match register and context
 * of the SMMU, found and taken.
 */
LCK_MTX_DECLARE(hakios_aop_mailbox_lock, &hakios_platform_lock_group);
LCK_MTX_DECLARE(hakios_smem_alloc_lock, &hakios_platform_lock_group);
LCK_MTX_DECLARE(hakios_rsc_lock, &hakios_platform_lock_group);
LCK_MTX_DECLARE(hakios_smmu_lock, &hakios_platform_lock_group);

static char hakios_drivers_string[] = HAKIOS_DRIVERS_LIST;

SYSCTL_STRING(_kern_hakios, OID_AUTO, drivers, CTLFLAG_RD | CTLFLAG_LOCKED, hakios_drivers_string, 0,
    "the drivers this kernel was built with (CONFIG_HAKIOS_* of its configuration, lowercase)");

static void
hakios_platform_init(void)
{
	printf("hakios-kernel: %d drivers built in (%s): %s\n", HAKIOS_DRIVERS_COUNT, HAKIOS_DRIVERS_CONFIG, hakios_drivers_string);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_platform_init);

/*
 * ---- the shutdown's watchdog ----
 *
 * The Galaxy S10 (b1v065-66): Settings > Shut Down never ended the run -- the screen stayed, the loader never came
 * back, the keys had to. reboot_kernel() (bsd/kern/kern_shutdown.c, patch 1517) arms this as it starts: if the
 * machine has not gone back to the loader HAKIOS_SHUTDOWN_WAIT_S seconds later, whatever the shutdown waits for (a
 * process that does not exit, an unmount, a driver's power-off), it goes back now. loader_return() gives the drivers
 * back (the UFS controller to UEFI among them) and the loader goes to TWRP as after any run.
 */
#include <kern/thread_call.h>

#define HAKIOS_SHUTDOWN_WAIT_S  20

extern void loader_log_line(const char *line);
extern void loader_exit_wanted(bool reset);
extern void loader_return(void);

static thread_call_t hakios_shutdown_call;
static int hakios_shutdown_howto;

static void
hakios_shutdown_late(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	char line[160];

	snprintf(line, sizeof(line), "hakios: shutdown: not done in time (howto %x; %d s at most, 3 once the writable volumes "
	    "are unmounted): back to the loader now\n", hakios_shutdown_howto, HAKIOS_SHUTDOWN_WAIT_S);
	loader_log_line(line);
	printf("%s", line);
	loader_exit_wanted((hakios_shutdown_howto & RB_HALT) == 0);
	loader_return();
}

/*
 * The non-system volumes are unmounted (/private/var, the only one written): what is left of the shutdown is the
 * read-only ones and the drivers' power-off. b1v067 hung there, in devfs' unmount (a driver's close that never returns),
 * for the 20 s: now 3 s more at most. (After the 20 s one has fired, nothing.)
 */
void hakios_shutdown_data_safe(void);
void
hakios_shutdown_data_safe(void)
{
	uint64_t deadline;

	if (hakios_shutdown_call == NULL) {
		return;
	}
	loader_log_line("hakios: shutdown: the writable volumes are unmounted: back to the loader in 3 s at the latest\n");
	clock_interval_to_deadline(3, NSEC_PER_SEC, &deadline);
	if (thread_call_cancel(hakios_shutdown_call)) {
		thread_call_enter_delayed(hakios_shutdown_call, deadline);
	}
}

void hakios_shutdown_watchdog(int howto);
void
hakios_shutdown_watchdog(int howto)
{
	uint64_t deadline;
	char line[128];

	if (hakios_shutdown_call != NULL) {
		return;
	}
	hakios_shutdown_howto = howto;
	snprintf(line, sizeof(line), "hakios: shutdown: reboot_kernel(howto %x) began; back to the loader in %d s at the latest\n",
	    howto, HAKIOS_SHUTDOWN_WAIT_S);
	loader_log_line(line);
	printf("%s", line);
	hakios_shutdown_call = thread_call_allocate_with_priority(hakios_shutdown_late, NULL, THREAD_CALL_PRIORITY_KERNEL_HIGH);
	if (hakios_shutdown_call != NULL) {
		clock_interval_to_deadline(HAKIOS_SHUTDOWN_WAIT_S, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(hakios_shutdown_call, deadline);
	}
}

/*
 * kern.hakios.relax_task_ports: root writes 1, and a process that is not a platform binary may then take the read
 * port of one that is (task_read_for_pid: the threads' registers and the memory, not control) -- XNU's
 * cs_relax_platform_task_ports, which is otherwise only a boot-arg, and the S10's command line has no room for it
 * (608 bytes). For userland/src/hangwatch.c, which reads SpringBoard's main thread when the screen stops answering
 * (Control Center's connectivity module, b1v126-b1v129): without it every task_threads failed, and it wrote nothing.
 * Control ports stay refused (Developer Mode is off).
 */
extern int cs_relax_platform_task_ports;

static int
sysctl_relax_task_ports(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = cs_relax_platform_task_ports, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	cs_relax_platform_task_ports = value != 0;
	printf("hakios: platform task read ports %s (kern.hakios.relax_task_ports, pid %d)\n",
	    cs_relax_platform_task_ports ? "relaxed" : "as XNU keeps them", proc_selfpid());
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, relax_task_ports, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    sysctl_relax_task_ports, "I", "1: a non-platform root process may read a platform task (cs_relax_platform_task_ports)");
