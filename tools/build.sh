#!/bin/bash
# Build OpenWrt for the Netgear RAX50v2: mainline Linux + this repo's patches, the official OpenWrt
# userspace (ImageBuilder) + the files in openwrt/, packed into Netgear's .chk format (first install
# and recovery with nmrpflash) and a sysupgrade file (upgrades from a running OpenWrt). The bootloader
# parts and the Wi-Fi firmware are taken from the stock firmware, which can't be redistributed.
#
#   tools/build.sh <stock RAX50v2-V1.1.7.40_2.1.36.chk> [workdir]
#
# Outputs in <workdir> (default ./build): RAX50v2-<version>.chk, RAX50v2-<version>-sysupgrade.tar
# Needs (Debian/Ubuntu): git make gcc bc bison flex libssl-dev gcc-arm-linux-gnueabihf python3
#                        mtd-utils squashfs-tools curl bzip2 zstd gawk unzip rsync file
set -euo pipefail
STOCK=$(realpath "${1:?usage: build.sh <stock .chk> [workdir]}")
WORK=$(realpath -m "${2:-build}")
REPO=$(cd "$(dirname "$0")/.." && pwd)
STOCK_SHA=d36c9c4e00e459f901f654afeac7ac1179fe4362e874cb4993a3d67257f8372d
BUSYBOX=busybox-1.36.1
LINUX_GIT=https://github.com/torvalds/linux.git
BASE=$(awk '/^linux mainline/ {print $3}' "$REPO/kernel/BASE")
OWRT=25.12.6
OWRT_URL=https://downloads.openwrt.org/releases/$OWRT/targets/armsr/armv7
IB=openwrt-imagebuilder-$OWRT-armsr-armv7.Linux-x86_64
PACKAGES="luci wpad-mbedtls -wpad-basic-mbedtls iw iwinfo wifi-scripts wireless-regdb wireguard-tools luci-proto-wireguard bluez-daemon bluez-utils rtl8761bu-firmware"
VER=openwrt-$OWRT-$(git -C "$REPO" describe --always --dirty 2>/dev/null || echo dev)
export ARCH=arm CROSS_COMPILE=${CROSS_COMPILE:-arm-linux-gnueabihf-}
J=$(nproc)
LEB=126976

echo "$STOCK_SHA  $STOCK" | sha256sum -c --quiet || {
	echo "Expected the stock RAX50v2 firmware V1.1.7.40_2.1.36 (sha256 $STOCK_SHA)"; exit 1; }
mkdir -p "$WORK"; cd "$WORK"

echo "== 1. kernel source ($BASE) + patches"
if [ ! -d linux ]; then
	git init -q linux
	git -C linux fetch -q --depth 1 "$LINUX_GIT" "$BASE"
	git -C linux checkout -q FETCH_HEAD
	git -C linux -c user.name=build -c user.email=build@localhost am -q "$REPO"/kernel/patches/*.patch
fi

echo "== 2. static busybox (UBI tools for sysupgrade) and raxmeta"
if [ ! -x $BUSYBOX/busybox ]; then
	curl -fsSL https://busybox.net/downloads/$BUSYBOX.tar.bz2 | tar -xj
	make -s -C $BUSYBOX defconfig
	sed -i 's/^# CONFIG_STATIC is not set$/CONFIG_STATIC=y/' $BUSYBOX/.config
	make -s -C $BUSYBOX -j"$J" busybox
fi
APPLETS=$($BUSYBOX/busybox --list)
for a in ubiattach ubidetach ubimkvol ubirmvol ubiupdatevol; do
	grep -qx $a <<< "$APPLETS" || { echo "busybox lacks $a"; exit 1; }
done
${CROSS_COMPILE}gcc -static -Os -Wall -o raxmeta "$REPO/openwrt/raxmeta.c"

echo "== 3. kernel Image, DTBs, modules"
mkdir -p kbuild
cp "$REPO/kernel/rax50v2_defconfig" kbuild/.config
make -s -C linux O="$WORK/kbuild" olddefconfig
make -s -C linux O="$WORK/kbuild" -j"$J" Image modules broadcom/bcm6750-netgear-rax50v2.dtb
IMAGE=kbuild/arch/arm/boot/Image
DTB=kbuild/arch/arm/boot/dts/broadcom/bcm6750-netgear-rax50v2.dtb
KREL=$(cat kbuild/include/config/kernel.release)
# the board DTB is stored as RAX50v2.dtb, which CFE tries before 963178.dtb; /chosen/rax,board-dtb
# marks it, so a running system can tell which DTB CFE used
kbuild/scripts/dtc/dtc -q -I dtb -O dts $DTB | sed '0,/chosen {/s//chosen {\n\t\trax,board-dtb;/' \
	| kbuild/scripts/dtc/dtc -q -I dts -O dtb -o board.dtb

echo "== 4. stock firmware: volumes, Wi-Fi firmware"
rm -rf stock && mkdir stock
python3 "$REPO/tools/rax50img.py" split "$STOCK" stock >/dev/null
rm -rf stockfs fw && mkdir fw
unsquashfs -q -n -d stockfs stock/vol_0_rootfs_ubifs.bin \
	etc/wlan/dhd/6715b0/rtecdc.bin etc/wlan/nvram/RAX50v2.nvm >/dev/null
python3 "$REPO/tools/wififw.py" stockfs fw
rm -rf stockfs stock/vol_0_rootfs_ubifs.bin   # the stock rootfs is not needed further

echo "== 5. OpenWrt $OWRT userspace (ImageBuilder)"
if [ ! -d $IB ]; then
	curl -fsSLO $OWRT_URL/$IB.tar.zst
	curl -fsSL $OWRT_URL/sha256sums | grep " \*$IB.tar.zst\$" | sed 's/ \*/  /' | sha256sum -c --quiet
	tar --zstd -xf $IB.tar.zst && rm $IB.tar.zst
fi
make -s -C $IB image PROFILE=generic PACKAGES="$PACKAGES" BIN_DIR="$WORK/ib-out" > ib.log 2>&1 || {
	tail -30 ib.log; exit 1; }
ROOTTAR=ib-out/openwrt-$OWRT-armsr-armv7-generic-rootfs.tar.gz
find ib-out -type f ! -name "$(basename $ROOTTAR)" -delete   # x86/EFI disk images: not used

echo "== 6. root filesystem"
rm -rf root && mkdir root
tar -xzf $ROOTTAR -C root 2>/dev/null || true   # device nodes need root: devtmpfs provides them
rm -rf root/lib/modules/* root/etc/modules.d/*  # OpenWrt's own kernel modules don't fit this kernel
M=root/lib/modules/$KREL; mkdir -p $M root/lib/firmware/brcm
find kbuild/ -name '*.ko' -exec cp {} $M/ \;
${CROSS_COMPILE}strip --strip-debug $M/*.ko
install -m644 fw/brcmfmac6715-pcie.bin fw/brcmfmac6715-pcie.txt root/lib/firmware/brcm/
install -m755 $BUSYBOX/busybox root/usr/sbin/busybox-rax   # the name must start with "busybox"
install -m755 raxmeta "$REPO/openwrt/rax-sysupgrade" "$REPO/openwrt/files/rax-wifi-setup" root/usr/sbin/
install -m644 "$REPO/openwrt/files/60-rax-wifi" "$REPO/openwrt/files/30-rax-wireguard" "$REPO/openwrt/files/31-rax-bluetooth" root/etc/modules.d/
install -m644 "$REPO/openwrt/files/90-rax50v2" "$REPO/openwrt/files/99-spe-flow-offload" root/etc/uci-defaults/
install -m644 "$REPO/openwrt/files/platform.sh" root/lib/upgrade/platform.sh
install -m755 "$REPO/openwrt/files/20-rax-country" root/etc/hotplug.d/ieee80211/
rm -f root/etc/modules-boot.d/*   # links to OpenWrt's own module lists, removed above
echo '0x14e4 0x6715 0x14e4 0x6715    0      0  "Broadcom" "BCM6715"' >> root/usr/share/libiwinfo/devices.txt
sed -i '/^esac/i\	netgear,rax50-v2)\n\t\tucidef_set_interface_lan "lan1 lan2 lan3 lan4"\n\t\tucidef_set_interface_wan "wan"\n\t\t;;' \
	root/etc/board.d/02_network
grep -q 'netgear,rax50-v2' root/etc/board.d/02_network
python3 "$REPO/openwrt/patch_wifi_uc.py" root/usr/share/hostap/common.uc root/usr/share/ucode/wifi/supplicant.uc
$IB/staging_dir/host/bin/mksquashfs4 root root.squashfs -nopad -noappend -all-root -comp xz -Xpreset 9 \
	-Xe -Xlc 0 -Xlp 2 -Xpb 2 -b 256k -mkfs-time 0 -all-time 0 -quiet

echo "== 7. images"
python3 "$REPO/tools/rax50img.py" bootfs stock/vol_10_filestruct_full.bin.bin bootfs.bin \
	--kernel $IMAGE --dtb $DTB --board-dtb board.dtb
python3 "$REPO/tools/mksysupgrade.py" bootfs.bin root.squashfs "$VER" RAX50v2-$VER-sysupgrade.tar
# NMRP image: CFE's volumes + rootfs = the SquashFS + an empty rootfs_data that grows on first boot
rm -rf ubi && mkdir ubi
cp stock/vol_1_METADATA.bin stock/vol_2_METADATACOPY.bin ubi/
cp bootfs.bin ubi/vol_10_filestruct_full.bin.bin; cp root.squashfs ubi/vol_0_rootfs_ubifs.bin
NB=$(( ($(stat -c %s bootfs.bin) + LEB - 1) / LEB + 1 )); [ $NB -lt 26 ] && NB=26
NR=$(( ($(stat -c %s root.squashfs) + LEB - 1) / LEB + 1 ))
sed -e "s/^vol_size=3301376\$/vol_size=$((NB * LEB))/" -e "s/^vol_size=78344192\$/vol_size=$((NR * LEB))/" \
	"$REPO/tools/ubinize-openwrt.ini" > ubi/ubinize.ini
grep -q "vol_size=$((NR * LEB))" ubi/ubinize.ini
(cd ubi && ubinize -o ../rax50v2.ubi -p 131072 -m 2048 -s 2048 -O 2048 -Q 907430199 ubinize.ini)
python3 "$REPO/tools/rax50img.py" chk "$STOCK" rax50v2.ubi RAX50v2-$VER.chk
python3 "$REPO/tools/verify_chk.py" RAX50v2-$VER.chk "$STOCK" $IMAGE $DTB board.dtb root.squashfs
sha256sum RAX50v2-$VER.chk RAX50v2-$VER-sysupgrade.tar
