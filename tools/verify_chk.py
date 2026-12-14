"""Check a built RAX50v2 OpenWrt .chk against the stock firmware before flashing.

  verify_chk.py <built.chk> <stock.chk> <kernel Image> <dtb> <board dtb> <root.squashfs>

The CFE boot parts (cferam, image identity, METADATA) must match stock; the volume set must be the
OpenWrt layout (rootfs = the given SquashFS, empty rootfs_data with autoresize); the kernel must fit
what CFE can decompress. Exits non-zero if any check fails.
"""
import lzma
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import chk  # noqa: E402
import rax50img  # noqa: E402

f, STOCK, kimg, kdtb, bdtb, ROOT = sys.argv[1:7]
d = open(f, 'rb').read(); p = chk.parse(d); hl = p['hl']; body = d[hl:-20]; tag = d[-20:]
st = open(STOCK, 'rb').read()
ok = True
def check(name, cond):
    global ok
    ok &= bool(cond); print('%-34s %s' % (name, 'ok' if cond else 'FAIL'))
check('board id', p['board'] == b'U12H478T00_NETGEAR')
check('WFI crc / tag', rax50img.crc(body) == struct.unpack('<I', tag[:4])[0] and tag[4:] == st[-16:])
v, _ = rax50img.ubi_volumes(body); sv, _ = rax50img.ubi_volumes(st[hl:-20])
want = {k: (sv[k]['name'], sv[k]['type']) for k in sv}
want[0] = ('rootfs', sv[0]['type']); want[3] = ('rootfs_data', 'dynamic')
got = {k: (v[k]['name'], v[k]['type']) for k in v}
check('volume set (OpenWrt layout)', got == want)
check('rootfs_data empty, autoresize', v[3]['data'].strip(b'\xff') == b'' and v[3]['autoresize'] and not v[0]['autoresize'])
e = dict(rax50img.bootfs_parse(v[10]['data'])); s = dict(rax50img.bootfs_parse(sv[10]['data']))
order = list(s); order.insert(order.index(b'963178REF1.dtb') + 1, b'RAX50v2.dtb')
check('bootfs entry order', list(e) == order)
check('cferam == stock (boot ROM loads it)', e[b'cferam.000'] == s[b'cferam.000'])
check('image_ident/version', all(e[n] == s[n] for n in (b'image_ident', b'image_version')))
lz = e[b'vmlinux.lz']
check('vmlinux.lz header', struct.unpack('<3I', lz[:12]) == (0xC0018000, 0xC0018000, len(lz) - 20) and lz[12:20] == b'BRCM\0\0\0\0')
check('lzma props == stock', lz[20:25] == s[b'vmlinux.lz'][20:25])
k = open(kimg, 'rb').read()
# CFE (cferam 0xf0e004) decompresses to 0x18000 with max output 0xF00000 - 0x18000; the DTB goes to
# 0x8000 and the compressed file and CFE heap sit above 0xF6D000. Keep 1 MiB below CFE for the kernel BSS.
KMAX = 0xF00000 - 0x18000 - 0x100000
check('unpacked size <= %d (CFE limit - 1 MiB)' % KMAX, struct.unpack('<q', lz[25:33])[0] == len(k) <= KMAX)
z = bytearray(lz[20:]); z[5:13] = b'\xff' * 8
check('kernel roundtrip', lzma.decompress(bytes(z), format=lzma.FORMAT_ALONE) == k)
check('dtbs are ours', e[b'963178.dtb'] == e[b'963178REF1.dtb'] == open(kdtb, 'rb').read())
check('RAX50v2.dtb = board dtb (marker)', e[b'RAX50v2.dtb'] == open(bdtb, 'rb').read() and b'rax,board-dtb' in e[b'RAX50v2.dtb'])
check('rootfs == given SquashFS', v[0]['data'].rstrip(b'\xff') == open(ROOT, 'rb').read().rstrip(b'\xff'))
check('METADATA == stock', all(v[i]['data'].rstrip(b'\xff') == sv[i]['data'].rstrip(b'\xff') for i in (1, 2)))
print('bootfs PEBs', v[10]['reserved'], '| image', len(d), 'bytes')
sys.exit(0 if ok else 1)
