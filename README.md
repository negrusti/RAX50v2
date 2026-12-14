# OpenWrt for the Netgear Nighthawk AX6 (RAX50v2)

This project runs **OpenWrt 25.12** on the Netgear RAX50v2, on a mainline Linux kernel (7.4 plus the
patches here), using the router's own bootloader. OpenWrt has no official support for this router or its SoC
family; this repo provides the kernel, the Wi-Fi driver work and the image format.

> **Status: experimental.** Use it only if you can recover a router with a wired PC and NMRP
> (see [Recovery](#recovery)). The 2.4 GHz radio needs a separately built experimental driver. Read
> [Limitations](#limitations) before flashing. You can always go back to the Netgear firmware.

## Hardware

| | |
|---|---|
| Model | Netgear Nighthawk AX6 **RAX50v2** / RAX50Sv2 (board ID `U12H478T00_NETGEAR`) |
| SoC | Broadcom BCM6750 (BCM63178 family), 3x ARM Cortex-A7 @ 1.5 GHz |
| RAM / flash | 512 MiB / 512 MiB NAND |
| Ethernet | 4x LAN + 1x WAN, gigabit |
| Wi-Fi | 5 GHz: BCM6715 (4x4 802.11ax) on PCIe. 2.4 GHz: integrated in the SoC |
| USB | 1x USB 3.0 |
| Bootloader | Broadcom CFE, unchanged (NMRP recovery built in) |

**Not for the RAX50 v1.** v1 is a different board, and the images are not interchangeable. The label on the
bottom of the router says "RAX50v2" on v2 units. The image checks the board ID, and the v1 bootloader refuses it.

## What works

| Feature | State |
|---|---|
| OpenWrt 25.12 with LuCI web interface and SSH | works |
| Ethernet, all 5 ports | works, gigabit |
| USB 2.0 / 3.0 | works (storage tested) |
| Hardware watchdog | works |
| 5 GHz Wi-Fi: access point, client (station), both at once | works, 802.11ax (HE) at 80 MHz |
| 5 GHz 160 MHz | experimental: advertised; an access point at 160 MHz needs the DFS option, see Limitations |
| Monitor mode | works |
| 5 GHz client bridging (WET: the uplink station in a bridge, LAN hosts on the upstream network) | experimental, in the image, off until turned on for the station: kernel patch 18. In LuCI, set the uplink station's Mode to "Client (WDS)" (OpenWrt `option wds '1'`, or `iw dev <sta> set 4addr on`), add a bridge device in Network → Interfaces → Devices with "Bring up empty bridge", make it the device of the uplink's interface, and attach the access points to share to that interface; kernel patch 20 lets the station connect from inside the bridge. An access point that expects 4-address WDS clients sees an ordinary client. All hosts behind the bridge share the station's MAC address upstream, so the upstream router lists them as one client whose IP address keeps changing. IPv4 and IPv6 tested, with the 2.4 GHz AP in the bridge; its clients get addresses from the upstream router |
| Saved settings, factory reset | in testing (UBIFS overlay on the NAND) |
| Firmware upgrades from LuCI / `sysupgrade`, with "keep settings" | in testing; the previous firmware stays as a fallback |
| Wi-Fi country / regulatory domain, selectable in LuCI (default Panama, `PA`): channels follow the country; the firmware stays on its world setting | works, see First steps |
| 2.4 GHz Wi-Fi | **experimental, not in the image**: access point works with the separately built [`wlshim`](wlshim/README.md) module, which runs Broadcom's closed driver core |
| Hardware flow offloading (SYSTEMPORT packet engine) | works for wired IPv4 TCP/UDP routing between Ethernet ports, on by default; Wi-Fi traffic uses software offloading |
| WireGuard VPN | works (kernel module, `wireguard-tools`, LuCI protocol) |
| Bluetooth over USB | dongles with `btusb` support (Realtek firmware included), BlueZ |
| LEDs, buttons | partial |

"In testing" means it is implemented and goes through hardware testing before a release.

## Before you start

* You need a PC with a **wired** Ethernet port and [nmrpflash](https://github.com/jclehner/nmrpflash).
* **On Windows, put a switch between the PC and the router.** With a direct cable the PC's link drops when the
  router powers on, and Windows takes longer to bring it back than the 4 s the bootloader waits for NMRP.
* Download the Netgear firmware for the RAX50v2 (version 1.1.7.40 was used here) from Netgear's support site
  and keep it: you need it to build the image and to go back to stock.
* Flashing replaces the Netgear firmware and its settings. Note your Netgear settings first if you need them.

## Getting the image

The image contains parts of Netgear's firmware (its boot stages), which can't be redistributed here, so you
build it from the Netgear file: see [Building](#building). The build produces two files:

| File | Use |
|---|---|
| `RAX50v2-openwrt-<version>.chk` | first installation and recovery, with nmrpflash |
| `RAX50v2-openwrt-<version>-sysupgrade.tar` | upgrades from a running OpenWrt (LuCI or `sysupgrade`) |

## First installation (NMRP)

The router's bootloader listens for NMRP for a few seconds at every power-on. The bootloader itself is never
changed, so a bad image can always be replaced by flashing again.

1. Connect the PC to any **LAN** port (not WAN) and turn the router off.
2. Start nmrpflash as root or administrator. `-i` is your Ethernet interface; `nmrpflash -L` lists them:
   ```
   nmrpflash -v -i <interface> -f RAX50v2-openwrt-<version>.chk
   ```
3. Turn the router on. nmrpflash uploads the image; flashing takes about a minute.
4. When nmrpflash says to reboot the device, power-cycle the router.
5. The first boot takes about a minute longer than later ones: OpenWrt prepares its settings storage.

## First steps

1. Set your PC's wired adapter to DHCP. (If DHCP doesn't answer, use the static address 192.168.2.2/24.)
2. Open **http://192.168.2.1** (LuCI). There is no password yet.
3. **Set a root password right away** (System > Administration). Until you do, anyone on the LAN can log in
   with SSH or LuCI without one.
4. Set up Wi-Fi: Network > Wireless. The radio is off until you configure it.
   * **Country:** in the radio's settings, under Advanced Settings > Country Code. The default is
     Panama (`PA`). Pick the country you operate in: the kernel then allows only that country's
     channels. The Wi-Fi firmware itself has only Broadcom's world setting (`#a`, as on the stock
     firmware) and can't be switched to a country, so transmit power follows the firmware's own limits.
   * **Access point:** add a network in mode "Access Point" with WPA2-PSK encryption.
   * **Wi-Fi uplink** (for example a satellite or ISP router's Wi-Fi as your internet): use
     "Scan" on the radio and "Join Network". The router then connects as a client, and you can add an access
     point on the same radio. Both must use the uplink's channel, which the router follows automatically.
   * Or, from an SSH session, run `rax-wifi-setup`. It asks for the uplink and access point names and
     passphrases (typed hidden, never shown) and the country, and configures both.
5. Internet over the **WAN** port works out of the box (DHCP client), as on any OpenWrt router.

## Upgrading

Use LuCI (System > Backup / Flash Firmware > Flash image) or `sysupgrade` with the
`...-sysupgrade.tar` file. Keep "Keep settings" checked to carry your configuration over.

The router has two firmware slots. An upgrade writes the slot that is not running and switches to it on the
next boot. The old firmware stays in the other slot as a fallback until the next upgrade. An upgrade that is
interrupted (power loss) leaves the old firmware in charge.

## Recovery

* **Image doesn't boot, or you locked yourself out:** flash the `.chk` again with nmrpflash, as in
  [First installation](#first-installation-nmrp). NMRP runs at every power-on, before anything is loaded from
  flash, so it works whatever is installed. It writes the image to the other slot; your settings are not
  carried over.
* **Factory reset** (keeps the firmware, clears all settings): System > Backup / Flash Firmware > Perform
  reset in LuCI, or `firstboot -y && reboot` over SSH.
* **Boot the previous firmware:** from the serial console only (see below). Interrupt the bootloader with a key
  press at power-on and set "Boot image" to "previous".
* **Serial console:** header **J10** near the board edge, 3.3 V logic, 115200 8N1. Pin 1 is 3.3 V: never
  connect it. Opening the case voids the warranty.

## Going back to stock

Flash the Netgear firmware with nmrpflash, the same way:

```
nmrpflash -v -i <interface> -f RAX50v2-V1.1.7.40_2.1.36.chk
```

## Limitations

* **2.4 GHz Wi-Fi is not in the image.** The radio built into the SoC is run by Broadcom's closed driver core.
  The experimental [`wlshim`](wlshim/README.md) module (source here, built separately because it links
  Broadcom's binary) runs it as an access point, 20 MHz only.
* **160 MHz and the DFS channels (52-144) are experimental.** Every 160 MHz channel includes DFS channels, so
  an access point at 160 MHz needs the `brcmfmac` module option `dfs_ap=1`. The firmware then runs the radar
  check (about 60 s) and radar detection itself, but with its default thresholds rather than Netgear's tuned
  ones. With a Wi-Fi uplink, the access point stays on the uplink's channel and width.
* **Access point + Wi-Fi uplink share one channel.** That's a property of the radio: the access point always
  uses the uplink's channel and width.
* **Up to 4 access point networks** on the 5 GHz radio, or 1 uplink + 1 access point.
* The Wi-Fi status shown in LuCI is incomplete (for example, some bit rates show as unknown).
* **Packages:** the kernel is not OpenWrt's own, so kernel module packages (`kmod-*`) from the OpenWrt package
  feeds can't be installed. Userspace packages (`apk add ...`) work.
* **Hardware flow offloading** covers only routed IPv4 TCP/UDP between the Ethernet ports. Offloaded packets
  bypass the firewall and traffic shaping (SQM) once a connection is established. Turn it off with
  Network > Firewall > Routing/NAT Offloading, or `uci set firewall.@defaults[0].flow_offloading_hw=0`.

## Building

Building needs a Linux machine (Debian/Ubuntu shown, x86-64, about 6 GB of free disk space) and the
Netgear file `RAX50v2-V1.1.7.40_2.1.36.chk`.

```
sudo apt install git make gcc bc bison flex libssl-dev gcc-arm-linux-gnueabihf python3 \
                 mtd-utils squashfs-tools curl bzip2 zstd gawk unzip rsync file
tools/build.sh /path/to/RAX50v2-V1.1.7.40_2.1.36.chk
```

The script:

1. fetches mainline Linux at the commit in `kernel/BASE` and applies `kernel/patches/`;
2. builds the kernel with `kernel/rax50v2_defconfig`, its modules (including the Wi-Fi driver) and a
   static busybox for the firmware upgrade tool;
3. takes the 5 GHz Wi-Fi firmware and its calibration data from the Netgear file;
4. builds the OpenWrt root filesystem with the official OpenWrt ImageBuilder (downloaded and checked
   against OpenWrt's published checksums), and adds the files in `openwrt/`;
5. packs the `.chk` and the sysupgrade file, reusing the boot stages from the Netgear file;
6. checks the image against the Netgear file: the boot parts must be unchanged and the kernel must fit
   what the bootloader can load.

The outputs are `RAX50v2-openwrt-<version>.chk` and `RAX50v2-openwrt-<version>-sysupgrade.tar` in `build/`.

## Repository layout

| Path | Contents |
|---|---|
| `kernel/patches/` | patch series against mainline Linux (`kernel/BASE`): boot, Ethernet and its flowtable offload, switch, USB, PCIe, device tree, BCM6715 Wi-Fi (see `DEVELOPMENT.md`) |
| `kernel/COVER-LETTER.md` | cover letter draft for upstream submission, with the AI disclosure and test summary |
| `kernel/rax50v2_defconfig` | kernel configuration |
| `openwrt/` | files added to OpenWrt: firmware upgrade tool, Wi-Fi setup, board and Wi-Fi script fixes |
| `wlshim/` | experimental 2.4 GHz driver module (built separately; see its README) |
| `tools/` | build script and the `.chk` / NAND image tools |
| `DEVELOPMENT.md` | developer notes |

## License

The kernel patches are GPL-2.0, like the Linux kernel. OpenWrt is built from the official OpenWrt
ImageBuilder under its own licenses.
