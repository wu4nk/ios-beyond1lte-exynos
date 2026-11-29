# Galaxy S10 (beyond1lte, SM-G973F, Exynos 9820): HakiOS port, v0.1.0 (b1v010)

Started 2026-11-24 from the S9+ (star2lte) port and the exynos-woa Beyond1Lte UEFI (github.com/wu4nk/exynos-woa,
branch beyond1lte-port). Nothing here has run on an S10 yet.

## How it starts

    S-Boot -> BOOT: beyond1lte UEFI v0.2.6 (exynos-woa) -> Beyond1LteXnuBootDxe: \EFI\hakios\loader.efi + payload.bin
    on the ESP (CACHE, FAT) -> Boot1A05 first in BootOrder -> the XNU loader (platform "beyond1lte", by the framebuffer
    at 0xCA000000) reads payload.bin itself -> XNU on cores 1-5, the loader on core 0 serving UFS (ufs=2, UEFI BlockIo)
    -> the small root (ALONE=1) -> init mounts the system image from UFS partition HAKIOS (system_apfs=ufs_HAKIOS)

No \EFI\hakios on the ESP: the UEFI boots Windows exactly as v0.2.5 did. `install-twrp.sh off|on` switches.
Checked in QEMU (ArmVirtQemu with ArmPkg's PlatformBootManagerLib and this DXE driver): the option is made, the loader
reads payload.bin from the volume, this kernel reaches user space; with the folder renamed, \EFI\BOOT\BOOTAA64.EFI boots.

## What is in this first build

| Part | State |
|---|---|
| loader platform `beyond1lte` | written: GIC-400 0x10101000/0x10102000, 26 MHz timer, PMU 0x15860000 (INFORM2/3, SWRESET +0x3A00 = 2: back to TWRP after the run), cores 0x000-0x005 + 0x100-0x101, log in log_pstore 0xEB308000 |
| GPU | Mali-G76 MP12 (GPU_ID 0x7211) through the nine steps; power, DTZPC and the 260 MHz clock are the UEFI's (GpuProbeDxe); panfrost's G76 quirks (TLS hash, IDVS group size) |
| display | the UEFI's framebuffer, 1440 x 3040, drawn by the processor (no DPU driver) |
| storage | UFS through the loader's block service (read only); /private/var in RAM |
| touch, buttons, battery, Wi-Fi (BCM4375), sound, cameras | not yet: rc.jobs.unlock swipes the lock screen away |

## Build (on your machine, with your own IPSW)

    make beyond1lte_defconfig && make kernel        # or use the hakios-kernel that was sent
    devices/beyond1lte/build-s10.sh -i iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw -p HAKIOS
    adb push out-beyond1lte /tmp/hakios && adb shell sh /tmp/hakios/install-twrp.sh all

The system image needs a UFS partition of at least 2.5 GB named HAKIOS (or another name with -p): SYSTEM and USERDATA
are Android's and the installer refuses them without FORCE=1.
