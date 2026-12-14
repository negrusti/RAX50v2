"""RAX50v2 patches to OpenWrt 25.12's Wi-Fi ucode scripts.

  patch_wifi_uc.py <usr/share/hostap/common.uc> <usr/share/ucode/wifi/supplicant.uc>

common.uc (wdev_create): OpenWrt reuses any idle ("down") interface of a full-MAC phy for whichever wdev it
creates next. On the BCM6715 the tested STA+AP combination is station = primary interface (wlan0), AP =
secondary interface. The OpenWrt trial of 2026-12-13 showed the generic rule fails both ways: the AP took
the primary, or (with only the AP excluded) the station took over the freshly created, still-down AP
interface and renamed it, leaving wlan0 unused. On this board:
  * an AP never reuses an interface while a station is configured (it gets a new one);
  * a station reuses only a station-type interface (the primary).

supplicant.uc: the station key is always written quoted (psk="..."), so a 64-hex-digit PSK is rejected
("Invalid passphrase length 64"). ap.uc already treats 64 hex digits as a raw PSK; do the same here.
"""
import sys

common, supp = sys.argv[1], sys.argv[2]

s = open(common).read()
old = "\tlet reuse_ifname = find_reusable_wdev(phyidx);\n"
assert s.count(old) == 1, 'common.uc changed upstream: review the RAX50v2 patch'
s = s.replace(old, "\tlet reuse_ifname = rax_reusable_wdev(phyidx, data.mode);\n")
fn = '''function rax_reusable_wdev(phyidx, mode)
{
	// RAX50v2 (BCM6715, brcmfmac): station on the primary interface, APs on secondary ones
	if (trim(readfile("/tmp/sysinfo/board_name") ?? "") != "netgear,rax50-v2")
		return find_reusable_wdev(phyidx);
	if (mode == "ap") {
		// hostapd runs jailed as user "network"; if it can't read the config, assume a station may be configured
		let cfg = readfile("/etc/config/wireless");
		if (cfg == null || match(cfg, /option mode '?sta'?/))
			return null;
	}
	if (mode != "sta")
		return find_reusable_wdev(phyidx);
	let data = nl80211.request(
		nl80211.const.NL80211_CMD_GET_INTERFACE,
		nl80211.const.NLM_F_DUMP,
		{ wiphy: phyidx });
	for (let res in data)
		if (res.iftype == nl80211.const.NL80211_IFTYPE_STATION &&
		    trim(readfile(`/sys/class/net/${res.ifname}/operstate`)) == "down")
			return res.ifname;
	return null;
}

function wdev_create(phy, name, data)
'''
assert s.count("function wdev_create(phy, name, data)\n") == 1
s = s.replace("function wdev_create(phy, name, data)\n", fn)
open(common, 'w', newline='\n').write(s)
print('patched', common)

s = open(supp).read()
old = "\t\t\tconfig.psk = `\"${config.key}\"`;\n"
assert s.count(old) == 1, 'supplicant.uc changed upstream: review the RAX50v2 patch'
s = s.replace(old, "\t\t\tconfig.psk = match(config.key, /^[0-9a-fA-F]{64}$/) ? config.key : `\"${config.key}\"`;\n")
open(supp, 'w', newline='\n').write(s)
print('patched', supp)
