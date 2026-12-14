# SPDX-License-Identifier: GPL-2.0-or-later
# RAX50v2 (CFE, two UBI image slots): `sysupgrade` and LuCI write the image into the backup slot with
# rax-sysupgrade. The running slot is never touched; CFE boots the new slot after the reboot and the
# old one stays as the fallback (CFE serial menu or NMRP to go back). "Keep settings" puts the
# settings archive in the new slot's rootfs_data, restored by preinit on its first boot.
RAMFS_COPY_BIN="/usr/sbin/busybox-rax /usr/sbin/raxmeta /usr/sbin/rax-sysupgrade"
REQUIRE_IMAGE_METADATA=0

platform_check_image() {
	[ "$#" -gt 1 ] && return 1
	case "$(board_name)" in
	netgear,rax50-v2) ;;
	*) v "Board $(board_name) is not a RAX50v2"; return 1;;
	esac
	tar -xOf "$1" sysupgrade-rax50v2/CONTROL 2>/dev/null | grep -qx BOARD=rax50v2 || {
		v "Not a RAX50v2 sysupgrade image (sysupgrade-rax50v2/CONTROL with BOARD=rax50v2)"
		return 1
	}
	/usr/sbin/rax-sysupgrade -n "$1"
}

platform_do_upgrade() {
	if [ -n "$UPGRADE_BACKUP" ] && [ -s "$UPGRADE_BACKUP" ]; then
		/usr/sbin/rax-sysupgrade -c "$UPGRADE_BACKUP" "$1"
	else
		/usr/sbin/rax-sysupgrade "$1"
	fi
}

# settings are already in the new slot (rax-sysupgrade -c)
platform_copy_config() {
	:
}
