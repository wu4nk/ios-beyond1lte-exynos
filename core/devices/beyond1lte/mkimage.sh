#!/bin/bash
# SPDX-License-Identifier: MIT-0
# The iOS (HakiOS) BOOT image for the Galaxy S10 (beyond1lte, SM-G973F, Exynos 9820): the payload of this tree (the XNU
# loader, the kernel, a small root image, the command line) behind the S10's own UEFI, the one that boots Windows on the
# same phone (github.com/wu4nk/exynos-woa, branch beyond1lte-port, Platform/Beyond1LtePkg, v0.2.6 or later with
# HakiosBootDxe). Unlike the S9+'s mkimage.sh there is nothing borrowed: the UEFI is this phone's and has booted on it.
#
#   devices/beyond1lte/mkimage.sh [-o OUT.img] [-k kernel] [-r root.apfs] [-s SECS] [-q] [-W exynos-woa] [-V version]
#                                 [-T DEBUG|RELEASE] [boot-args...]
#
#   -W  the exynos-woa checkout whose firmware/edk2/Build/Beyond1LtePkg/<T>_CLANGDWARF/FV/BEYOND1LTE_UEFI.fd is built
#       (firmware/tools/build-uefi-linux.sh Beyond1LtePkg DEBUG); default ../exynos-woa next to this repository, or $EXYNOS_WOA
#   -V  the UEFI's version (PcdFirmwareVersionString in Beyond1LtePkg.dsc); default: read from that file
#   -s  the run returns after SECS seconds (loader_return_after; 0: no limit). Default 120: the first boots are short
#
# What happens at boot: S-Boot loads [shim][FD][payload]; the shim puts the FD at 0x90000000 and the payload at
# 0xA8000000; HakiosBootDxe makes loader.efi the BootNext; the loader finds the payload there (payload_landings),
# knows the phone by the framebuffer at 0xCA000000 (platform_beyond1lte) and starts the kernel. Flash it with TWRP
# (Install Image -> Boot) into the slot that is to start iOS. The Windows image of the same UEFI
# (pack-uefi-beyond1lte.sh) keeps booting Windows: keep both images on the phone to switch.
set -e
START=$PWD
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
OUT=$ROOT/xnu-beyond1lte.img K=$ROOT/hakios-kernel RD=$ROOT/userland/root.apfs SECS=120 VERBOSE=-v
WOA=${EXYNOS_WOA:-$ROOT/../../exynos-woa} VER= TGT=DEBUG
while getopts o:k:r:s:qW:V:T: opt; do
	case $opt in
	o) OUT=$OPTARG ;; k) K=$OPTARG ;; r) RD=$OPTARG ;; s) SECS=$OPTARG ;; q) VERBOSE= ;;
	W) WOA=$OPTARG ;; V) VER=$OPTARG ;; T) TGT=$OPTARG ;;
	*) sed -n 2,22p "$0"; exit 2 ;;
	esac
done
shift $((OPTIND - 1))
abs() { case "$1" in /*) echo "$1" ;; *) echo "$START/$1" ;; esac; }
OUT=$(abs "$OUT") K=$(abs "$K") RD=$(abs "$RD") WOA=$(abs "$WOA")
L=xnuloader/loader.efi
PACK=$WOA/firmware/tools/pack-hakios-beyond1lte.sh
for f in "$L" "$K" "$RD" "$PACK"; do
	[ -f "$f" ] || { echo "mkimage.sh: $f is missing (make loader, make beyond1lte_defconfig && make kernel, userland/build.sh ALONE=1, -W the exynos-woa checkout)" >&2; exit 1; }
done
[ -n "$VER" ] || VER=$(grep -o 'beyond1lte-uefi v[0-9.]*' "$WOA/firmware/Platform/Beyond1LtePkg/Beyond1LtePkg.dsc" | head -1 | sed 's/.* v//')
grep -q HakiosBootDxe "$WOA/firmware/Platform/Beyond1LtePkg/Beyond1LtePkg.fdf" ||
	{ echo "mkimage.sh: $WOA has no HakiosBootDxe in Beyond1LtePkg.fdf: that UEFI would boot Windows and ignore the payload" >&2; exit 1; }
grep -q 'platform_beyond1lte' xnuloader/loader.c ||
	{ echo "mkimage.sh: xnuloader/loader.c has no platform_beyond1lte" >&2; exit 1; }

ARGS="$*"
if grep -q '^CONFIG_DEVICE="beyond1lte"' .config 2>/dev/null; then FROM=; else FROM="--defconfig beyond1lte_defconfig"; fi
ARGS=$(python3 tools/hakios-config.py args $FROM --with "$ARGS")
ARGS="${VERBOSE:+$VERBOSE }$ARGS"
P=$(mktemp "${TMPDIR:-/tmp}/beyond1lte-payload.XXXXXX")
trap 'rm -f "$P"' EXIT
python3 xnuloader/mkpayload.py -o "$P" loader.efi="$L" kernel="$K" ramdisk="$RD" \
	--cmdline "loader_return_after=$SECS epoch=$(date +%s) $ARGS" >/dev/null
bash "$PACK" "$VER" "$P" "$TGT" "$OUT"
echo "mkimage.sh: $OUT (beyond1lte, exynos-woa UEFI v$VER $TGT): in TWRP, Install Image -> Boot of the iOS slot; power on"
if [ "$SECS" = 0 ]; then LIMIT="no time limit"; else LIMIT="the run returns after $SECS s"; fi
echo "mkimage.sh: boot-args: $ARGS; $LIMIT"
