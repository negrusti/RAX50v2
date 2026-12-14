# Cover letter draft for the RAX50v2 series

Template for `[PATCH 00/20]` when the series, or parts of it, is sent
upstream. The submitter adds their own `Signed-off-by:` to every patch
(`git format-patch --signoff`) and fills in the From: line. An AI must not
sign off; see `Documentation/process/coding-assistants.rst`.

---

Subject: [PATCH 00/20] Netgear RAX50v2 (BCM6750) support: boot, Ethernet, switch, USB, PCIe, BCM6715 Wi-Fi

This series adds support for the Netgear Nighthawk AX6 (RAX50v2), a
router built on the Broadcom BCM6750 (BCM63178 family, 3x Cortex-A7)
with a BCM6715 802.11ax radio on PCIe:

 - ARM: bcmbca: a kernel link address for the CFE bootloader, and the
   brcm,bca-smp enable method (patches 1-2)
 - a driver for the BCMBCA SYSTEMPORT, the conduit of the integrated
   switch, and netfilter flowtable offload through its packet engine
   (3-5)
 - BCM63178 support in bcm_sf2, the brcm-usb PHY and pcie-brcmstb (6-8)
 - the board device tree (9)
 - BCM6715 support in brcmfmac, split by area, with the device IDs last
   (10-16), 160 MHz with firmware DFS (17), bridging of station
   interfaces by MAC address translation (18), recovery of an AP
   multicast flowring that the firmware stopped fetching (19), and the
   control port over nl80211 (20)

## How it was made (generated-content.rst)

Tool: Claude (Anthropic), an AI coding assistant, working in agent mode
with shell access to a build VM and to the router's serial console and SSH.

The work took several weeks of interactive sessions. The submitter set
the goals and approved every hardware test. The prompts were of this
kind: "bring up mainline Linux and OpenWrt on the RAX50v2 with the stock
bootloader", "make the BCM6715 work as station and access point at the
same time", "offload routed flows to the SYSTEMPORT packet engine", "tidy
the patches to kernel standards and split them". The assistant:

 - worked out the hardware interfaces from register dumps and tests on
   the device and from the vendor's device tree;
 - wrote the code, the commit messages and this letter;
 - ran the builds and the tests on the router, with the submitter
   flashing images and connecting client devices.

All 20 patches are affected in full.

## Testing

On a Netgear RAX50v2 running OpenWrt 25.12 on this kernel:

 - 1-3, 6-9: boot, SMP, all five Ethernet ports at gigabit, USB 2.0/3.0
   storage, PCIe link, NAND partitions and MAC address, over many test
   images.
 - 4-5: the flowtable offload was validated on hardware before the
   cleanup: function tests (offloaded flows, punts for fragments and
   TTL 1, flow removal) and throughput (62k pps forwarded at 3.1%
   softirq CPU, against 12.7% in software). The cleaned-up version in
   this series is compile-tested with the option on and off.
 - 10-16: station, access point, station and access point on one
   channel, WPA2, DHCP and routed traffic, 802.11ax at 80 MHz. The
   cleanup (diagnostics removed or moved to brcmf_dbg()) is
   compile-tested; its hardware run is pending.
 - 17: the 160 MHz capabilities and a firmware-DFS access point on
   channel 36 (60 s CAC, then beaconing at 160 MHz). A 160 MHz client and
   a real radar event are not tested.
 - 18: with brcmfmac.wet=1 and 4addr on the uplink station, the station
   in a Linux bridge whose MAC differs from its own: the bridge got its
   own DHCP lease from the access point and reached the gateway and the
   Internet (ICMP, DNS, HTTP). With patch 20, the same from boot with the
   station and a 2.4 GHz access point in the bridge: a client behind it
   got IPv4 and IPv6 addresses from the upstream router and passed an
   IPv6 connectivity test.
 - 19: diagnosed on a router whose access point had stopped sending:
   the firmware no longer fetched the AP's multicast flowring and the
   netdev was stopped by flow control. Deleting that ring, the recovery
   the watchdog performs, restored the AP without a reboot. The patched
   driver runs on the router; the watchdog itself has not yet seen a
   stall.
 - 20: wpa_supplicant and hostapd use the control port: a station in a
   bridge from boot completes the 4-way handshake (without the patch the
   bridge dropped it), and clients still complete it with the access
   points of the same radio.
 - Every brcmfmac and SYSTEMPORT patch builds on its own with -Werror.
   checkpatch --strict notes that remain are listed in DEVELOPMENT.md.

## Known gaps

 - The device tree bindings for the new compatibles are not yet written.
 - Patch 14 could be split further.
