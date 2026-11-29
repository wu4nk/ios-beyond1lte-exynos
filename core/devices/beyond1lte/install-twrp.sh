#!/sbin/sh
# HakiOS on the Galaxy S10 (beyond1lte), TRIPLE BOOT: install from TWRP. Made by devices/beyond1lte/build-s10.sh. v0.1.4 (3 GiB layout)
#
#   slot A  Android (system, userdata_b = sda34)                       never written
#   slot B  the beyond1lte UEFI v0.3.0+ in boot (sda14; boot_b holds slot A's Android): its boot menu (Vol+/Vol-, Power) offers
#             Windows (sda45), iOS (\EFI\hakios on the ESP sda39, system from hakios sda46), TWRP, restart
#
# The layout on this phone (read in TWRP 2026-11-26): Windows' sda45 is LBA 24365764..30449658 (NTFS already shrunk to
# 24918585344 B) and sda46 "hakios" (APFS type, 3 GiB) is 30449659..31236090. This script never writes sda45.
#
#   adb push out-beyond1lte /tmp/hakios
#   adb shell sh /tmp/hakios/install-twrp.sh all        (TWRP is root already: no su needed here)
#
#   esp      \EFI\hakios\loader.efi + payload.bin + kernel.ver onto the ESP (sda39, "cache" with slot B active)
#   system   iOS's system image onto hakios (sda46), read back and compared
#   all      esp + system
#   data     an EMPTY /private/var (HFS Plus, journaled, 640 MiB) at the end of hakios, past the system image (from its
#            block 622592; tools/mkdatavol.py --tail): what iOS kept there is gone. Run once, or to start /var over
#   default ios|windows|last [SECS]   the menu's default entry and countdown (\EFI\hakios\bootmenu.cfg)
#   log      print the menu's and the loader's logs (\EFI\hakios\bootmenu.log, loader.log)
#   klog [N] the kernel's log as the last run left it on /private/var (userland/src/klogd.c, every 10 s, a cold reset
#            too): read from the data volume's blocks, no mount; N: the Nth newest slot (default 1, the newest)
#   status   what is where, writes nothing
#
# Every target is checked by WHERE it is (first sector, size), never by its name alone: the Slot Switcher renames.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
WHAT=${1:-all}
# this phone's triple-boot GPT as read from it on 2026-11-26 (3 GiB hakios, made by the earlier v0.2.x prep)
WIN_START=24365764 WIN_BYTES=24919633920         # sda45 "userdata" (slot B active): Windows, shortened
IOS_START=30449659 IOS_BYTES=3221225472          # sda46 hakios
DATA_FIRST=622592 DATA_BLOCKS=163840             # its blocks of 4096 from here to its end: /private/var (ufs_hakios_data)
IOS_BLOCKS=786432 DATA_BYTE=2550136832           # (TWRP's sh counts in 32 bits: these are not worked out here)
ESP_START=24172350                               # sda39 "cache\0b" (slot B active)
die() { echo "install: $*" >&2; exit 1; }
node() {
	for d in /dev/block/by-name /dev/block/platform/*/by-name; do
		[ -e "$d/$1" ] && { readlink -f "$d/$1"; return 0; }
	done
	return 1
}
# start_of /dev/block/sdaNN: its first 4096-byte sector (sysfs counts 512-byte ones)
start_of() { echo $(( $(cat /sys/class/block/$(basename "$1")/start) / 8 )); }
check_layout() {
	WINDEV=$(node userdata) || die "no by-name/userdata"
	ESPDEV=$(node cache) || die "no by-name/cache"
	IOSDEV=$(node hakios) || die "no by-name/hakios: the 3 GiB iOS partition sda46 is missing"
	[ "$(start_of "$ESPDEV")" = "$ESP_START" ] && [ "$(start_of "$WINDEV")" = "$WIN_START" ] ||
		die "by-name/cache or userdata is not slot B's (sda39 / sda45): switch to slot B (Slot Switcher), reboot to TWRP"
	[ "$(blockdev --getsize64 "$WINDEV")" = "$WIN_BYTES" ] ||
		die "Windows' $WINDEV is $(blockdev --getsize64 "$WINDEV") bytes, not the shortened $WIN_BYTES: GPT not carved as planned"
	[ "$(start_of "$IOSDEV")" = "$IOS_START" ] && [ "$(blockdev --getsize64 "$IOSDEV")" = "$IOS_BYTES" ] ||
		die "hakios is $IOSDEV at $(start_of "$IOSDEV"), $(blockdev --getsize64 "$IOSDEV") bytes: not the planned sda46"
	grep -q "^$IOSDEV " /proc/mounts 2>/dev/null && die "$IOSDEV is mounted: unmount it first"
	echo "install: slot B: Windows $WINDEV (kept), iOS $IOSDEV, ESP $ESPDEV"
}
mount_esp() {
	mkdir -p /mnt/hakios-esp
	grep -q " /mnt/hakios-esp " /proc/mounts || mount -t vfat "$ESPDEV" /mnt/hakios-esp || die "$ESPDEV is not FAT"
	[ -d /mnt/hakios-esp/EFI ] || die "no \\EFI on $ESPDEV"
}
case "$WHAT" in
log|status|default|esp) ESPDEV=$(node cache) || die "no by-name/cache"
	[ "$(start_of "$ESPDEV")" = "$ESP_START" ] || die "by-name/cache is not slot B's ESP sda39: switch to slot B" ;;
*) check_layout ;;
esac
case "$WHAT" in
esp|all)
	[ -f "$HERE/esp/EFI/hakios/loader.efi" ] && [ -f "$HERE/esp/EFI/hakios/payload.bin" ] || die "esp/EFI/hakios/ missing here"
	mount_esp
	[ -d /mnt/hakios-esp/EFI/Microsoft ] || echo "install: note: no \\EFI\\Microsoft on the ESP (Windows' boot files)"
	rm -rf /mnt/hakios-esp/EFI/hakios.off
	mkdir -p /mnt/hakios-esp/EFI/hakios
	cp "$HERE"/esp/EFI/hakios/* /mnt/hakios-esp/EFI/hakios/
	sync
	for f in loader.efi payload.bin; do
		cmp "$HERE/esp/EFI/hakios/$f" "/mnt/hakios-esp/EFI/hakios/$f" || die "$f did not read back the same"
	done
	# ABOX's DSP firmware (Calliope: the call's voice, b1v148), from Android's vendor partition, once: the loader
	# reads it from here (Samsung's, so it is not in the build; nothing is written to vendor)
	# (slot B's vendor_b first: on this phone slot A's vendor is empty, b1v148)
	if [ ! -s /mnt/hakios-esp/EFI/hakios/calliope_dram.bin ]; then
		mkdir -p /mnt/hakios-vendor
		for v in vendor_b vendor; do
			VEND=$(node $v) || continue
			mount -t ext4 -o ro "$VEND" /mnt/hakios-vendor 2>/dev/null || continue
			if [ -s /mnt/hakios-vendor/firmware/calliope_dram.bin ]; then
				for f in calliope_sram.bin calliope_dram.bin calliope_sram_2.bin calliope_dram_2.bin; do
					[ -s "/mnt/hakios-vendor/firmware/$f" ] && cp "/mnt/hakios-vendor/firmware/$f" /mnt/hakios-esp/EFI/hakios/
				done
			fi
			umount /mnt/hakios-vendor
			[ -s /mnt/hakios-esp/EFI/hakios/calliope_dram.bin ] && break
		done
		sync
		if [ -s /mnt/hakios-esp/EFI/hakios/calliope_dram.bin ]; then
			echo "install: ESP: Calliope firmware from $v: $(ls -l /mnt/hakios-esp/EFI/hakios/calliope_*.bin | awk '{print $5}' | tr '\n' ' ')"
		else
			echo "install: ESP: note: no Calliope firmware in vendor_b or vendor (no call voice)"
		fi
	fi
	echo "install: ESP: \\EFI\\hakios ($(cat /mnt/hakios-esp/EFI/hakios/kernel.ver 2>/dev/null)); Windows' files untouched"
	umount /mnt/hakios-esp
	;;
esac
case "$WHAT" in
system|all)
	[ -f "$HERE/system.apfs" ] || die "no system.apfs here"
	NEED=$(stat -c %s "$HERE/system.apfs")
	[ "$NEED" -le "$DATA_BYTE" ] || die "system.apfs ($NEED) reaches /private/var at byte $DATA_BYTE"
	echo "install: writing system.apfs ($NEED bytes) to hakios $IOSDEV"
	dd if="$HERE/system.apfs" of="$IOSDEV" bs=4M conv=fsync 2>/dev/null
	A=$(sha256sum "$HERE/system.apfs" | cut -d' ' -f1)
	B=$(head -c "$NEED" "$IOSDEV" | sha256sum | cut -d' ' -f1)
	[ "$A" = "$B" ] || die "$IOSDEV does not read back the same ($B, wanted $A)"
	echo "install: hakios verified ($A)"
	;;
esac
case "$WHAT" in
default)
	case "$2" in ios|windows|last|twrp) ;; *) die "default ios|windows|last|twrp [SECS]" ;; esac
	mount_esp; mkdir -p /mnt/hakios-esp/EFI/hakios
	printf 'default=%s\ntimeout=%s\n' "$2" "${3:-5}" > /mnt/hakios-esp/EFI/hakios/bootmenu.cfg; sync
	cat /mnt/hakios-esp/EFI/hakios/bootmenu.cfg; umount /mnt/hakios-esp ;;
log)	mount_esp
	for f in bootmenu.log loader.log; do echo "==== $f"; cat "/mnt/hakios-esp/EFI/hakios/$f" 2>/dev/null || echo "(none)"; done
	umount /mnt/hakios-esp ;;
status)	mount_esp; ls -l /mnt/hakios-esp/EFI /mnt/hakios-esp/EFI/hakios 2>/dev/null; umount /mnt/hakios-esp ;;
klog)
	# klogd's slots: 256 KB each, "HKLOGSLOT seq=N ..." at a 4 KB block's start; the highest seq is the newest
	dd if="$IOSDEV" bs=4096 skip=$DATA_FIRST count=$DATA_BLOCKS 2>/dev/null | grep -a -b -o 'HKLOGSLOT seq=[0-9]*' |
		sed 's/:HKLOGSLOT seq=/ /' | sort -k2 -n -r > /tmp/hakios-klog.idx
	[ -s /tmp/hakios-klog.idx ] || die "no klogd slot on /private/var (a run of b1v066 or later writes them)"
	PICK=$(sed -n "${2:-1}p" /tmp/hakios-klog.idx)
	OFF=${PICK%% *}
	echo "install: klog: slot seq ${PICK#* } at byte $OFF of the data volume ($(wc -l < /tmp/hakios-klog.idx) slots found)" >&2
	dd if="$IOSDEV" bs=4096 skip=$((DATA_FIRST + OFF / 4096)) count=64 2>/dev/null | tr -d '\000'
	;;
data)
	[ $((DATA_FIRST + DATA_BLOCKS)) -eq "$IOS_BLOCKS" ] || die "the data volume is not the end of hakios"
	[ -f "$HERE/data/userdata-head.img.gz" ] && [ -f "$HERE/data/userdata-tail.img" ] || die "data/ missing here"
	grep -q "^head: blocks 0\.\." "$HERE/data/userdata.txt" && grep -q "(seek=$((DATA_BLOCKS - 1)))" "$HERE/data/userdata.txt" ||
		die "data/ is not a volume of $DATA_BLOCKS blocks"
	HEAD=$(sed -n 's/^head: .*sha256 //p' "$HERE/data/userdata.txt")
	gunzip -c "$HERE/data/userdata-head.img.gz" > /tmp/hakios-data-head.img
	N=$(( $(stat -c %s /tmp/hakios-data-head.img) / 4096 ))
	echo "install: an empty /private/var at hakios's blocks $DATA_FIRST..$((DATA_FIRST + DATA_BLOCKS - 1)) ($N + 1 written)"
	dd if=/tmp/hakios-data-head.img of="$IOSDEV" bs=4096 seek=$DATA_FIRST conv=notrunc,fsync 2>/dev/null
	dd if="$HERE/data/userdata-tail.img" of="$IOSDEV" bs=4096 seek=$((DATA_FIRST + DATA_BLOCKS - 1)) conv=notrunc,fsync 2>/dev/null
	sync
	B=$(dd if="$IOSDEV" bs=4096 skip=$DATA_FIRST count=$N 2>/dev/null | sha256sum | cut -d' ' -f1)
	rm -f /tmp/hakios-data-head.img
	[ "$B" = "$HEAD" ] || die "the volume's head did not read back the same"
	echo "install: /private/var made: kept between boots from the next one (ufs_write=1 var_hfs=ufs_hakios_data)"
	;;
esp|system|all) echo "install: done. With slot B active, boot (sda14: S-Boot loads only boot; the Slot Switcher keeps the other slot in boot_b, never write that) must hold the beyond1lte UEFI v0.3.0+; reboot and pick iOS in the menu" ;;
klog) ;;
*) die "what? esp, system, all, data, default, log, klog or status" ;;
esac
