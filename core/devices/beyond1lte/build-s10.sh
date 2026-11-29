#!/bin/bash
# SPDX-License-Identifier: MIT-0
# devices/beyond1lte/build-s10.sh: everything the Galaxy S10 (beyond1lte, SM-G973F) needs to start HakiOS from the
# beyond1lte UEFI (v0.2.6 or later, github.com/wu4nk/exynos-woa, branch beyond1lte-port), made from YOUR OWN IPSW.
# Nothing of Apple's is in this repository or in what was sent with it: the identity, the user space and the system
# image are made here, on your machine, from the iPhone X (D22AP) iOS 16.5 restore archive 20F66 you supply.
#
#   devices/beyond1lte/build-s10.sh -i iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw [-k hakios-kernel] [-s SECS] [-p PART]
#
#   -i IPSW   your iPhone X iOS 16.5 (20F66) restore archive (needed once: sysimage/ keeps what it took out)
#   -k FILE   the kernel (default: ./hakios-kernel, from `make beyond1lte_defconfig && make kernel`, or the one sent)
#   -s SECS   the run's length before the phone restarts into TWRP (default 0: no limit, the run ends with Settings > Shut Down, which goes to TWRP in a few seconds; 600 before b1v074)
#   -p PART   the GPT name the system image is mounted from (default hakios: sda46, 3 GiB, carved from the end of slot B's
#             Windows partition by the earlier prep; system_apfs=ufs_PART)
#
# What comes out, in out-beyond1lte/:
#   esp/EFI/hakios/loader.efi     the XNU loader with your IPSW's identity
#   esp/EFI/hakios/payload.bin    the kernel, the small root (ALONE=1, rc.launchd, the lock screen swiped away by
#                                 rc.jobs.unlock: there is no touch on the S10 yet) and the command line
#   system.apfs                   iOS's system image (about 2.5 GB), for hakios (sda46)
#   tools/                        ntfsresize (static aarch64, for TWRP: handoff step 4) and hakios-gpt
#   install-twrp.sh               what to run in TWRP (adb push it with the rest; it says each step)
#
# Needs what HakiOS's own build needs (docs/getting-started/building.md): theos with iPhoneOS16.5.sdk, clang, lld,
# python3; and, for the system image, the IPSW's root file system (sysimage/unpack.sh takes it out).
set -e
umask 022     # files made here are not group- or world-writable (launchd refuses such plists)
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
IPSW= K=$ROOT/hakios-kernel SECS=0 PART=hakios
while getopts i:k:s:p: opt; do
	case $opt in
	i) IPSW=$OPTARG ;; k) K=$OPTARG ;; s) SECS=$OPTARG ;; p) PART=$OPTARG ;;
	*) sed -n 2,26p "$0"; exit 2 ;;
	esac
done
OUT=$ROOT/out-beyond1lte
[ -f "$K" ] || { echo "build-s10.sh: no kernel $K (make beyond1lte_defconfig && make kernel)" >&2; exit 1; }

# 1. the IPSW: unpacked once into sysimage/ (DeviceTree.d22ap.im4p, the root file system, the shared cache)
if [ -n "$IPSW" ]; then
	sysimage/unpack.sh "$IPSW"
fi
[ -f sysimage/DeviceTree.d22ap.im4p ] || { echo "build-s10.sh: sysimage/ has no IPSW yet: give -i YOUR.ipsw" >&2; exit 1; }

# 2. the loader, with the identity of your IPSW
rm -f xnuloader/identity.h
xnuloader/mkidentity.sh sysimage/DeviceTree.d22ap.im4p
xnuloader/build.sh

# 3. the user space: the small root alone, which mounts the system image from PART; with Mesa (GL=1) for the Mali-G76
# OSLOG= (empty): no daemon's os_log mirrored to the console. userland/build.sh's default mirrors backboardd's, and
# with a working touch screen (s6sy761=2) backboardd logs every digitizer event (~25 lines each): the console, drawn on
# the panel by the CPU with -v, fell behind, its tty filled, and backboardd blocked writing to it -- the UI froze.
# REST=1: the rest of iOS's LaunchDaemons too, started only when asked for (configd among them: wifid lists the network
# interfaces through it, and Settings' Wi-Fi page hung on its lookups without it), as the S9 runs. Only root.apfs changes.
# BT=1: bluetoothd and BlueTool (the kernel's BCM4375, drivers/bluetooth/hakios.bcm4361_bt.c, on by itself on this phone),
# at the rate the kernel raises the chip to: 1625000, all that the UART's 26 MHz gives.
(cd userland && CCD=1 OSLOG= REST=1 ALONE=1 RC=rc.launchd RC_JOBS=rc.jobs.s10 GL=1 BT=1 BT_HCI_TRANSPORT=H4:POSIX:com.apple.uart.bluetooth,1625000 ./build.sh)
[ -f userland/root.apfs ] || { echo "build-s10.sh: userland/build.sh made no root.apfs" >&2; exit 1; }
[ -f userland/system.apfs ] || echo "build-s10.sh: no userland/system.apfs (REST=1 userland/build.sh makes it from sysimage/)" >&2

# 4. the payload: the kernel, the root, and the command line (this configuration's arguments; the system from PART)
python3 tools/hakios-config.py defconfig beyond1lte >/dev/null
# wifi=1: com.hakios.wifi has configd configure en0 (src/net_test.m). Added here, not as CONFIG_WIFI, whose check is the WCN6750's (fw-wifi/).
# (mali_khz=: no longer given: s10_gov asks the APM for the G76 at 702 MHz, the top of its table, while it is cool)
# s10_dvfs: INT 400 MHz, the A55s 1456 MHz, the A75s 1794 MHz (the rates exynos-woa saw taken: notes/m15-perf.md run 32)
# fb_rt=1: backboardd's render thread real-time, as an iPhone's render server is (a refresh's period, 8 ms of work in it): an
#   application starting no longer takes its processor from it (b1v069; it replaced glprof=1000, the profiler that stopped
#   the drawing thread every millisecond to sample it, left on since its measurements)
# fb_cpu=4: backboardd's render thread kept on cpu 4, the A75 (1793 MHz measured, the A55s about 1 GHz before their request)
# glenv=HMC=1,HMD=1 glhash=1 ca_vbl=1 mcp=1 mcs=1 touch_coalesce=1: the S9+'s installed GLES speed-ups (profiles/installed-gles.json), none of them SoC-specific:
#   Mesa keeps cached BOs' CPU mappings (HMC), unchanged surfaces skipped by hash, CoreAnimation paced by the refresh
#   notifications, the GPU cache seeding, touches coalesced. Not taken: fb_dpp (wedges the 9820's DECON), mali_gov,
#   cpufreq_gov, isa_floor/m3_prep/pan (the 9810's and its M3s'), fbwidth/fb_nativeui (the S10's canvas was reverted)
# gpu_panel=1: the GPU scales each shown frame straight into the panel's framebuffer (userland/src/eagl.c panel_draw, patches
#   1515/1516): the processor copies none of it (8.6 ms a frame before). fb_flip=1: three buffers (the boot framebuffer
#   and two below 4 GB from the loader), the GPU drawing into one not shown and the DECON flipped to it at a refresh
#   (only G0's base address changes, not its channel as fb_dpp did): no tearing
# s10_gov=1: the A55s, A75s and G3D at their highest (1950/2400/702 MHz) while cool, MIF at 2093 (the A75s need it; TWRP leaves it low), stepped down by the TMU's
#   temperatures from 65 C (CPU) and 80 C (G3D), as exynos-woa's s10egov (drivers/gpu/hakios.mali.c)
# ufs_write=1 var_hfs=ufs_hakios_data: /private/var kept between boots, HFS Plus at the end of hakios past the system
#   image (blocks 622592.., 640 MiB; install-twrp.sh data makes it once): no first boot's work at every boot. The only
#   writes of the run, the kernel and the loader each refusing any other place
# sb_trailing=45: the status bar's battery side 45 points left, clear of the front camera's hole (userland/src/display_native.c)
# (b1v185: ufs_write and var_hfs first: b1v183-185's test boot-args went past 608 and XNU cut "var_hfs=..." off the end
# -- /private/var was a memory filesystem and everything the user did was gone at the next boot)
ARGS="$(python3 tools/hakios-config.py args --with "system_apfs=ufs_$PART") ufs_write=1 var_hfs=ufs_hakios_data wifi=1 sb_trailing=45 s10_dvfs=1:400000 s10_gov=1 fb_cpu=4 glenv=HMC=1,HMD=1 glhash=1 ca_vbl=1 mcp=1 mcs=1 touch_coalesce=1 gpu_panel=1 fb_flip=1 fb_rt=1${S10_EXTRA:+ $S10_EXTRA}"
# S10_DROP="a b": boot-args left out of a test image (room for S10_EXTRA under XNU's 607 characters)
for drop in ${S10_DROP:-}; do ARGS=$(printf '%s\n' "$ARGS" | sed -E "s/(^| )$drop( |$)/ /; s/^ +| +$//g"); done
VER=$(python3 tools/kernel-version.py 2>/dev/null || echo unknown)
# XNU keeps the first 607 characters of the boot-args (BOOT_LINE_LENGTH 608 with its NUL) and drops the rest without a
# word; the loader puts its own before these, exactly (b1v185, from a run's "Boot args:"): "debug=0x8 rd=md0
# ufs_shared_pa=0x%016llx dpu_mem_at=0x%016llx wifi_dma_at=0x%016llx hakios_kver=VERSION " -- the old guess (100 + VERSION
# for it, 600 in all) let b1v183-185 lose var_hfs
LINE="loader_platform=beyond1lte loader_return_after=$SECS epoch=$(date +%s) $ARGS"
LOADER="debug=0x8 rd=md0 ufs_shared_pa=0x0000000000000000 dpu_mem_at=0x0000000000000000 wifi_dma_at=0x0000000000000000 hakios_kver=$VER "
[ $(( ${#LOADER} + ${#LINE} )) -le 606 ] ||
	{ echo "build-s10.sh: the boot-args (${#LINE} bytes here, ${#LOADER} the loader's) pass XNU's 607: the last ones would be lost" >&2; exit 1; }
echo "build-s10.sh: the boot-args: $(( ${#LOADER} + ${#LINE} )) of XNU's 607 characters"
mkdir -p "$OUT/esp/EFI/hakios"
python3 xnuloader/mkpayload.py -o "$OUT/esp/EFI/hakios/payload.bin" loader.efi=xnuloader/loader.efi kernel="$K" \
	ramdisk=userland/root.apfs --cmdline "loader_platform=beyond1lte loader_return_after=$SECS epoch=$(date +%s) $ARGS"
cp xnuloader/loader.efi "$OUT/esp/EFI/hakios/loader.efi"
echo "$VER" > "$OUT/esp/EFI/hakios/kernel.ver"
[ -f userland/system.apfs ] && cp userland/system.apfs "$OUT/system.apfs"
# the system image must end before /private/var begins (hakios's block 622592: drivers/storage/hakios.ufs.c UFS_TAIL_FIRST)
[ ! -f "$OUT/system.apfs" ] || [ "$(stat -c %s "$OUT/system.apfs")" -le $((622592 * 4096)) ] ||
	{ echo "build-s10.sh: system.apfs reaches /private/var (hakios's block 622592)" >&2; exit 1; }
# an empty /private/var for install-twrp.sh data (once; it erases what iOS kept)
[ -f "$OUT/data/userdata.txt" ] || python3 tools/mkdatavol.py --tail 163840 "$OUT/data" >/dev/null
cp devices/beyond1lte/install-twrp.sh "$OUT/install-twrp.sh"
chmod +x "$OUT/install-twrp.sh"
# the partitioning's tools (install-twrp.sh prep, done once on this phone): only where they are (static aarch64 builds,
# not in the repository; esp, system, data and klog do not need them)
mkdir -p "$OUT/tools"
for t in hakios-gpt ntfsresize; do
	[ -f "devices/beyond1lte/tools/bin/$t" ] && install -m 0755 "devices/beyond1lte/tools/bin/$t" "$OUT/tools/"
done
( cd "$OUT" && sha256sum esp/EFI/hakios/* $(ls tools/* 2>/dev/null) $( [ -f system.apfs ] && echo system.apfs ) > SHA256SUMS )
echo "build-s10.sh: $OUT ready (kernel $VER; args: $ARGS; run $SECS s)"
echo "build-s10.sh: next: (TWRP, slot B) install-twrp.sh esp; the UEFI v0.3.0+ goes in boot (sda14), never boot_b (Android's, kept by the Slot Switcher)"
