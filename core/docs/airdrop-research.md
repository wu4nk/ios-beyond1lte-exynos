# AirDrop on the Galaxy S10 (beyond1lte): research notes

Status: research only, nothing implemented (2026-11-29). Parked behind VoLTE and mobile data.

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
