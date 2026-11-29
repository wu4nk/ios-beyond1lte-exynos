# AirDrop on the Galaxy S10 (beyond1lte): research notes

Status: step 0 done on the device, 2026-11-29 (run v189z): the nexmon firmware runs as the station (scans, 64 access points) and in monitor mode captures AWDL from nearby iPhones. Next: frames to userland, injection.

## What AirDrop needs

AirDrop is three layers, and each has to work for an iPhone or Mac to see the S10 (or the other way round):

1. **Discovery over Bluetooth LE.** The sender broadcasts an Apple BLE advertisement that carries short hashes of its
   contact identifiers. The advertisement is what makes a receiver bring up AWDL and its AirDrop server. Bluetooth
   already works on the S10 port, so this layer is the cheap one. Format: Stute et al., USENIX Security 2019 (below).
2. **AWDL (Apple Wireless Direct Link)**, Apple's own 802.11 ad hoc protocol. Nodes send action frames that announce
   Availability Windows. An elected master synchronises them, and nodes hop between channels: 6, then 44 or 149. Data
   is IPv6 link-local over the `awdl0` interface. On an iPhone, AWDL lives in Apple's Broadcom firmware and in
   AppleBCMWLAN with IO80211Family in the kernel. **The S10 has neither.** Samsung's BCM4375 firmware has no AWDL, and
   our brcmfmac port has none either.
3. **The AirDrop protocol.** HTTPS over AWDL, announced over mDNS/DNS-SD (`_airdrop._tcp`). The requests are
   `/Discover`, `/Ask` and `/Upload`. Contacts-only mode needs Apple-signed sender records. OpenDrop works only in
   "Everyone" mode.

## The route: nexmon firmware + a software AWDL

- **nexmon** (SEEMOO, TU Darmstadt) is a framework for patching Broadcom/Cypress Wi-Fi firmware. It adds monitor
  mode and frame injection. Its compatibility table lists **bcm4375b1, firmware 18_38_18_sta, Samsung Galaxy S10**,
  on a rooted phone with SELinux disabled. Kali NetHunter documents S10 monitor mode and injection with a nexmon
  module. Still to check: which features the table marks for that row. **Our phone's firmware is newer than what
  nexmon patches.** `bcmdhd_sta.bin_b1` from VENDOR (1297036 bytes) reports itself as "BCM4375/5 wl0: Jul 19 2022
  version 18.41.117 (B1 Network/rsdb)" (run v188). nexmon's patches are made for 18.38.18, so the firmware the driver
  loads would have to be swapped for the 18.38.18 blob (from an older S10 firmware release) with nexmon's patch on
  it.
- **OWL (Open Wireless Link)** is AWDL in C, from the same group, for Linux and macOS. Its platform needs:
  - monitor mode *with ACKs* ("active monitor"), plus frame injection;
  - fast channel switching;
  - access to the IPv6 neighbour table;
  - a virtual interface (TUN/TAP). OWL makes `awdl0` itself.

  Known trouble: without active monitor mode the sender retransmits every frame up to 7 times. Some cards never
  deliver AWDL frames while they are associated to an AP.
- **OpenDrop** is the AirDrop protocol in Python (GPLv3). It runs over OWL on Linux. It sends the BLE wake-up
  advertisement, browses `_airdrop._tcp`, and does `/Discover`, `/Ask` and `/Upload`.

## What it would take here (iOS userland on our XNU)

iOS's own stack expects an Apple driver underneath:

- `Sharing.framework` / sharingd for AirDrop;
- `WiFiPeerToPeer.framework` and `IO80211.framework` for the AWDL control path;
- `Rapport.framework` and mDNSResponder's D2D plug-ins.

The dyld cache has about 700 AWDL strings: `AWDLActivator`, `AWDLElectionParameters`, `AWDLBTLEStateParameters`, and
more. There are two ways to do it:

- **A. iOS's AirDrop UI over our AWDL.** Implement AWDL in the kernel's brcmfmac driver, porting OWL's state machine
  on top of nexmon monitor mode and injection. Then present `awdl0` and the IO80211 AWDL ioctls the way
  WiFiPeerToPeer and sharingd expect them. This is a large job: the IO80211 AWDL interface is undocumented and has to
  be reverse-engineered from IO80211.framework and WiFiPeerToPeer.framework in this image.
- **B. Our own sender and receiver.** Run OWL and OpenDrop logic in a daemon of ours on raw frames, with a small app
  or share extension for the UI. This is smaller, and it does not depend on Apple's private driver interface.
  Everyone-mode only.

Both need nexmon-patched firmware first. Step 0 is to get the S10's firmware into monitor mode with injection under
our driver: load the nexmon patch, run `nexutil`'s `-m` equivalent through the firmware's ioctl, and capture AWDL
action frames from a nearby iPhone.

## Step 0 findings (2026-11-29): nexmon on our firmware as it is

- nexmon's tree has `firmwares/bcm4375b1/18_41_117_sta/`, the memory layout of **our** firmware. Its
  `bcmdhd_sta.bin_b1` is byte for byte the phone's (1297036 bytes, sha256 1676f46ce56b96f5...). No older blob is
  needed. Nobody has written the patch for 18_41_117 yet. `patches/bcm4375b1/` has 18_38_18 and 18_41_8_9 only.
- The 18_41_8_9 monitor-mode and injection patch uses 10 RAM functions and 4 hook sites that move from version to
  version. Everything else is ROM, marked `FW_VER_ALL`, the same on every B1 chip. These were mapped to 18_41_117 by
  matching the code with BL and literal-load offsets masked. The scripts are `match.py` and `hook.py` in the job's
  tmp/nexmon.

  | symbol (18_41_8_9) | 8_9 | 117 | how |
  |---|---|---|---|
  | called_by_wlc_ioctl | 0x1FD9BC | 0x2020E8 | 48 B match; the ioctl table pointer at 0x1819A0 holds 0x2020E9 |
  | path_to_..._rssi_compute | 0x232E0E | 0x23A9BE | 48 B |
  | wlc_recv | 0x231DE0 | 0x2398C4 | 24 B |
  | memcpy | 0x1845A0 | 0x1845FC | 48 B |
  | pkt_buf_get_skb | 0x1876A8 | 0x186E58 | 48 B |
  | pkt_buf_free_skb | 0x187718 | 0x186EC8 | 48 B |
  | wl_set_copycount_bytes | 0x1D5CBC | 0x1D8224 | 48 B |
  | wlc_okc_attach | 0x271C00 | 0x279070 | 48 B |
  | wlc_tunables_init | 0x267594 | 0x26EC84 | through its caller (one immediate differs) |
  | wlc_sendctl | 0x1D7CF8 | 0x1D9E70 | 48 B |
  | rssi BLPatch site (wlc_recv+0xCA) | 0x231EAA | 0x23998E | same code |
  | exit_wlc_recv BPatch site | 0x231EB0 | 0x239994 | overwritten: `ldrb r2,[r6,#0xE]; lsls r2,r2,#0x1F` (r2, not r1 as in 8_9) |
  | exit_wlc_recv continue | 0x231EB4 | 0x239998 | |
  | exit_wlc_recv quit (monitor == 2) | 0x23203C | 0x239B02 | same 20 B |
  | wlc_okc_attach_hook BLPatch site | 0x265502 | 0x26CC7E | the one BL to wlc_okc_attach |

- The D11 ucode is not modified. nexmon only recompresses it from the RAM file to make room, so no ucode work is
  needed. Every hook is in RAM, so the ROM dump (`rom.bin`) is only needed for nexmon's "complete" image. The patch
  should build without it, though this is untested.
- Next:
  1. Build the patch (nexmon toolchain: arm-none-eabi gcc plus its gcc plugin) into a patched `bcmdhd_sta.bin_b1`.
  2. Load it with our brcmfmac.
  3. Set monitor mode the nexmon way (WLC_SET_MONITOR 108 = 2, radiotap).
  4. Capture AWDL action frames on channel 6 from a nearby iPhone.

## Step 0 on the device (2026-11-29)

- v189x: Wi-Fi with `wifi_fw=nexmon.bin` hung at `WLC_UP` (ioctl 2 never answered, then `brcmf_dongle_scantime -5`).
  Cause: `gen/ucode1_compressed.bin` was 0 bytes, because the first build ran before a `zlib-flate` existed and make
  never redid it. The firmware downloaded an empty ucode. Rebuilt (33350 bytes, zlib, checked to decompress to
  ucode1.bin). Every other address was verified against the blob.
- v189y: station mode with the nexmon firmware: scans fine (61-64 access points).
- v189z: `wifi_mon=6` (lx_cfg.c): 20 s after the station is offered, `chanspec` 0x1006, then `WLC_SET_MONITOR` 2
  (GET_MONITOR afterwards 0x80000002). Frames arrive up the ordinary data path (lx_netif_rx()), radiotap first, and
  none is flagged 802.11. In 110 s: 6920 frames, of them AWDL **PSF 351, MIF 132, data 24 from 4 senders**, with an
  iPhone's AirDrop share sheet open nearby. The MIF is 889 bytes: category 127, 00:17:f2, type 8, version 0x10,
  subtype 3, then TLVs. The kernel's scans and joins are refused while monitoring.

Next: a channel for raw frames between the kernel and a daemon (rx with radiotap, tx through nexmon's injection),
then OWL's AWDL state machine (sync to the master's PSF/MIF, availability windows, channel 6/149 hopping) and
OpenDrop's BLE wake-up plus `/Discover`.

## Sources

- nexmon: https://github.com/seemoo-lab/nexmon (compatibility table on https://www.seemoo.tu-darmstadt.de/nexmon/)
- NexMon paper: https://ar5iv.labs.arxiv.org/html/1601.07077
- S10 NetHunter (nexmon monitor/injection): https://www.kali.org/docs/nethunter/installing-nethunter-on-the-samsung-galaxy-s10/
- Android nexmon setup notes: https://desecurity.github.io/hacktricks/generic-methodologies-and-resources/pentesting-wifi/enable-nexmon-monitor-and-injection-on-android.html
- OWL: https://github.com/seemoo-lab/owl/blob/master/README.md and https://github.com/seemoo-lab/owlink.org/blob/master/code.md
- OWL issue on card support (mt76): https://github.com/seemoo-lab/owl/issues/10
- OpenDrop: https://github.com/seemoo-lab/opendrop (https://pypi.org/project/opendrop)
- AWDL paper, MobiCom 2018 ("One Billion Apples' Secret Sauce"): https://arxiv.org/pdf/1808.03156
- Linux AWDL demo, MobiCom 2018: https://arxiv.org/pdf/1812.06743
- AirDrop/AWDL security, USENIX Security 2019 ("A Billion Open Interfaces for Eve and Mallory"):
  https://www.usenix.net/system/files/sec19-stute.pdf
- mac80211 injection: https://docs.kernel.org/6.1/networking/mac80211-injection.html
