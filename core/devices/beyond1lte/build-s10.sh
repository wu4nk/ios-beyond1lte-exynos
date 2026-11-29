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
#   -s SECS   the run's length before the phone restarts into TWRP (default 600; 0: no limit)
#   -p PART   the GPT name the system image is mounted from (default hakios: the triple boot's own partition, cut from
#             the end of slot B's Windows partition by install-twrp.sh prep; system_apfs=ufs_PART)
#
# What comes out, in out-beyond1lte/:
#   esp/EFI/hakios/loader.efi     the XNU loader with your IPSW's identity
#   esp/EFI/hakios/payload.bin    the kernel, the small root (ALONE=1, rc.launchd, the lock screen swiped away by
#                                 rc.jobs.unlock: there is no touch on the S10 yet) and the command line
#   system.apfs                   iOS's system image (about 2.5 GB), for the hakios partition
#   tools/                        hakios-gpt and ntfsresize (static aarch64, for TWRP)
#   install-twrp.sh               what to run in TWRP (adb push it with the rest; it says each step)
#
# Needs what HakiOS's own build needs (docs/getting-started/building.md): theos with iPhoneOS16.5.sdk, clang, lld,
# python3; and, for the system image, the IPSW's root file system (sysimage/unpack.sh takes it out).
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
IPSW= K=$ROOT/hakios-kernel SECS=600 PART=hakios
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
(cd userland && ALONE=1 RC=rc.launchd RC_JOBS=rc.jobs.unlock GL=1 ./build.sh)
[ -f userland/root.apfs ] || { echo "build-s10.sh: userland/build.sh made no root.apfs" >&2; exit 1; }
[ -f userland/system.apfs ] || echo "build-s10.sh: no userland/system.apfs (REST=1 userland/build.sh makes it from sysimage/)" >&2

# 4. the payload: the kernel, the root, and the command line (this configuration's arguments; the system from PART)
python3 tools/hakios-config.py defconfig beyond1lte >/dev/null
ARGS=$(python3 tools/hakios-config.py args --with "system_apfs=ufs_$PART")
VER=$(python3 tools/kernel-version.py 2>/dev/null || echo unknown)
mkdir -p "$OUT/esp/EFI/hakios"
python3 xnuloader/mkpayload.py -o "$OUT/esp/EFI/hakios/payload.bin" loader.efi=xnuloader/loader.efi kernel="$K" \
	ramdisk=userland/root.apfs --cmdline "loader_platform=beyond1lte -v loader_return_after=$SECS epoch=$(date +%s) $ARGS"
cp xnuloader/loader.efi "$OUT/esp/EFI/hakios/loader.efi"
echo "$VER" > "$OUT/esp/EFI/hakios/kernel.ver"
[ -f userland/system.apfs ] && cp userland/system.apfs "$OUT/system.apfs"
cp devices/beyond1lte/install-twrp.sh "$OUT/install-twrp.sh"
chmod +x "$OUT/install-twrp.sh"
mkdir -p "$OUT/tools"
cp devices/beyond1lte/tools/bin/hakios-gpt devices/beyond1lte/tools/bin/ntfsresize "$OUT/tools/"
chmod +x "$OUT"/tools/*
( cd "$OUT" && sha256sum esp/EFI/hakios/* tools/* $( [ -f system.apfs ] && echo system.apfs ) > SHA256SUMS )
echo "build-s10.sh: $OUT ready (kernel $VER; args: $ARGS; run $SECS s)"
echo "build-s10.sh: next (TWRP, slot B): install-twrp.sh prep, reboot to recovery, then install (see its header)"
