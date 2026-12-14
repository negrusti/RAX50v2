# Developer notes

## Kernel patch series

`kernel/patches/` applies with `git am` on top of mainline commit `kernel/BASE`.
It is laid out the way it would be sent upstream: one logical change per
patch, each one building on its own.

| # | Patch | Area |
|---|---|---|
| 1–2 | `ARM: bcmbca:` kernel link address, `brcm,bca-smp` enable method | boot, SMP |
| 3 | `net: ethernet: broadcom: add BCMBCA SYSTEMPORT driver` | Ethernet conduit of the switch |
| 4 | `net: bcmbca_sysport: factor out TX descriptor submission` | preparation for 5 |
| 5 | `net: bcmbca_sysport: offload netfilter flowtables to the SPE` | `CONFIG_BCMBCA_SYSPORT_FLOW_OFFLOAD` |
| 6 | `net: dsa: bcm_sf2: support the BCM63178 switch` | switch |
| 7 | `phy: broadcom: brcm-usb:` BCM63178 init | USB |
| 8 | `PCI: brcmstb: add BCM63178 support` | PCIe |
| 9 | `ARM: dts: broadcom: add Netgear RAX50v2` | board |
| 10 | `wifi: brcmfmac: chip:` BCM6715 IDs and RAM layout | 5 GHz |
| 11 | `wifi: brcmfmac: msgbuf:` BCA compact work items | 5 GHz |
| 12 | `wifi: brcmfmac: bca:` firmware events above 127 | 5 GHz |
| 13 | `wifi: brcmfmac:` v1 scan parameters on the BCM6715 | 5 GHz |
| 14 | `wifi: brcmfmac: cfg80211:` AP, AP+STA, HE, regulatory | 5 GHz |
| 15 | `wifi: brcmfmac:` apsta and mbss at preinit | 5 GHz AP next to STA |
| 16 | `wifi: brcmfmac: pcie:` BCM6715 PCIe IPC; enables the device | 5 GHz |
| 17 | `wifi: brcmfmac:` 160 MHz and firmware DFS on the BCM6715 | 5 GHz, `dfs_ap=1` opt-in |
| 18 | `wifi: brcmfmac:` bridge station interfaces by MAC address translation (WET) | 5 GHz client bridging, on for stations set to 4addr |
| 19 | `wifi: brcmfmac: msgbuf:` recover a stalled multicast flowring of an AP | 5 GHz AP keeps working when the firmware stops fetching its broadcast ring |
| 20 | `wifi: brcmfmac:` control port over nl80211 | EAPOL to wpa_supplicant/hostapd over nl80211; a WET station can connect from inside a bridge |

The wireless patches are ordered so that the device IDs come last: until
patch 16 the new code is present but no BCM6715 binds.
Patch 20 is the newest: with it, a station bridged with WET from boot
connects (without it the bridge drops the 4-way handshake), and the access
points still complete their handshakes; it runs on the router.
Patch 19 runs on the router, and its recovery (deleting the
stalled ring) was tested by hand on a stalled AP; the watchdog has not yet
seen a stall on its own.
Patch 18 (WET) was tested on the router for IPv4 and IPv6: first as a module
(DHCP, ICMP, DNS, HTTP through a bridge behind the station), then with patch 20
and OpenWrt's `option wds '1'` from boot, with the 2.4 GHz AP in the bridge: a
phone got its IPv4 and IPv6 addresses from the upstream router and passed an
IPv6 test. Without the module parameter, the same works from boot with the
5 GHz AP, on the station's own radio, in the bridge instead. The upstream
router sees every host behind the bridge under the station's MAC address,
as one client whose IP address changes. In images it is built in; it is off until a station is set
to 4addr ("Client (WDS)" in LuCI), with no module parameter.
Patch 17 is the least tested of the rest: the 160 MHz capabilities and a
firmware-DFS access point on channel 36 have run on the router, but a 160 MHz
client and a real radar event have not.

### How the series is checked

* Each brcmfmac patch (10–20) builds on its own with `-Werror`
  (out-of-tree `make M=` against the RAX50v2 config). The SYSTEMPORT
  patches 3–5 build with `-Werror`, patch 5 with the offload both off (no
  `spe_ft` symbols) and on.
* The device tree builds with `dtc`.
* `scripts/checkpatch.pl --strict` is clean except for the items below.
* The code is what ran on the router (5 GHz STA+AP on test26, SPE trial
  on kernel #35), with these differences, which are compile-checked only:
  bring-up diagnostics removed or moved to `brcmf_dbg()`, the SPE research
  `spe_test` sysfs attribute dropped, and comments and style tidied. The
  next image built from this series is the hardware check for them.

### Open items before upstream submission

* `Signed-off-by:` lines are missing. Only a human can add them, as the
  certification of the Developer Certificate of Origin
  (`git format-patch --signoff`).
* AI disclosure: each changelog says the patch was written with an AI
  coding assistant, as `Documentation/process/generated-content.rst` asks.
  `kernel/COVER-LETTER.md` has the full disclosure (tool, kind of prompts,
  what it produced) and what was tested, for the `[PATCH 00/20]` mail.
* Device tree bindings: `brcm,bca-smp`, `brcm,bcm63178-systemport`,
  `brcm,bcm63178-wlan`, the switch, USB and PCIe compatibles, and
  `netgear,rax50v2` need YAML binding patches. MAINTAINERS entries are
  missing for the new files (checkpatch `FILE_PATH_CHANGES`).
* checkpatch notes left as they are: `udelay()` in atomic or early code
  (`USLEEP_RANGE`), `extern` for the SMP trampoline symbols, `(1 << n)`
  in `bcm_sf2_regs.h` to match the surrounding defines, and the
  flowtable's `last_used != jiffies` check (an equality test, not an
  ordering).
* Patch 14 is still large. It could be split further into AP start,
  station info, HE capabilities and regulatory.
* The 2.4 GHz radio (wlshim on the closed wl core, source in `wlshim/`) is
  not part of the series and cannot go upstream in its current form.

## Test procedures

The SPE flowtable offload was validated with the trial in the working
notes (T1–T4 function, P1–P5 performance). Bringing those tests into this
repository is still to do.
