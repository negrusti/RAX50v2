# wlshim: experimental 2.4 GHz driver

The RAX50v2's 2.4 GHz radio is built into the SoC (BCM63178/6750 WLAN0: D11 core rev 130, AC-PHY rev
51). No open driver supports it. `wlshim` is an out-of-tree kernel module that runs Broadcom's closed
802.11 core (`wl.o`, from Broadcom's 4.19 BSP) on the mainline 7.4 kernel and exposes it through
cfg80211, so OpenWrt's normal Wi-Fi scripts (netifd, hostapd) can drive it.

**Status: experimental, not part of the images built by this repo.** It works as a WPA2 access point
on OpenWrt: bridged into the LAN, configured from LuCI, surviving `wifi down`/`wifi up`, tested with an
Android phone and an Intel Windows client (DHCP and traffic through `br-lan`). It cannot go upstream:
the module links a proprietary object and taints the kernel.

## What's here

| Path | What |
|---|---|
| `src/` | The shim: platform setup, osl (memory, DMA, packets), cfg80211 ops, netdev, event handling |
| `include/` | The BCM 4.19 `sk_buff` layout (`bskb.h`) and small stand-ins for BSP headers |
| `gen/` | Symbol lists and veneers generated from the blob by `tools/prep_blob.py` |
| `tools/prep_blob.sh` | Turns the original `wl.o` into `blob/wl_prep.o` using the lists in `gen/` |
| `tools/check_ko.py` | Offline check that the built module has no branches the ARM module loader rejects |
| `Kbuild`, `flags.mk` | One module: shim + GPL `hnd` sources + the prepared blob |

**Not included, because they can't be redistributed here:**

* `blob/wl_orig.o`: Broadcom's `wl.o_saved-63178-arm` (17.10.188.6401) from the Asuswrt-Merlin GPL tree,
  `release/src-rt-5.04axhnd.675x/bcmdrivers/broadcom/net/wl/impl87/main/src/wl/linux/prebuilt/`.
* `gpl/`: the GPL `hnd` sources, i.e. `impl87/main/` from the same tree. `src/shared`, `src/include`
  and `components/` are used.
* The board's radio calibration file, `RAX50v2.nvm`: Netgear's file, from the stock firmware. Extract it
  from the same Netgear `.chk` the image build uses (see [Getting the NVRAM file](#getting-the-nvram-file)).

## Building

With the kernel built as in the top-level README (`O=<build dir>`):

```
cp <merlin>/.../prebuilt/wl.o_saved-63178-arm blob/wl_orig.o
cp -r <merlin>/.../impl87/main gpl
CROSS_COMPILE=arm-linux-gnueabihf- sh tools/prep_blob.sh
make -C <linux> O=<build dir> ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- M=$PWD
python3 -I tools/check_ko.py wlshim.ko
```

## Getting the NVRAM file

From the repository root, with the stock firmware file (needs `unsquashfs` from squashfs-tools):

```
python3 tools/rax50img.py split RAX50v2-V1.1.7.40_2.1.36.chk stock
unsquashfs -q -n -d stockfs stock/vol_0_rootfs_ubifs.bin etc/wlan/nvram/RAX50v2.nvm
md5sum stockfs/etc/wlan/nvram/RAX50v2.nvm      # 5aa1822c9a504162ee6cea2405e4d139
```

Copy it to `/lib/firmware/wlshim/RAX50v2.nvm` on the router (create the directory first).

## Installing on the router

```
cp wlshim.ko /lib/modules/$(uname -r)/
echo wlshim > /etc/modules.d/61-rax-wlshim      # load at boot (also in openwrt/files/)
modprobe wlshim && wifi config                  # should add the 2.4 GHz radio to /etc/config/wireless
```

Then set up an access point on the 2.4 GHz radio in LuCI as usual.

## Notes and limitations

* **Access point only** has been tested. 20 MHz channels only for now.
* The radio uses Broadcom's placeholder MAC (`00:90:4c:…`) instead of the router's own.
* LuCI shows the driver as "Generic MAC80211" and some rate details as unknown.
* OpenWrt sets `hairpin_mode` on Wi-Fi bridge ports, so the core's own "Layer 2 Update" frame at each
  association came back to it. The core then took that as the client roaming away and dropped it at
  once. The shim drops these reflected frames in its transmit path.
