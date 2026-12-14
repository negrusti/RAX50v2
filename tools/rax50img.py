"""RAX50v2 test-image tooling.

  rax50img.py split  <stock.chk> <outdir>
      -> outdir/vol_<id>_<name>.bin  (UBI volume contents) + ubinize.ini
  rax50img.py bootfs <stock_bootfs.bin> <out.bin> [--kernel zImage] [--dtb file.dtb]
      -> rebuilt filestruct_full.bin with vmlinux.lz/963178*.dtb replaced
  rax50img.py chk    <stock.chk> <new.ubi> <out.chk>

Formats:
  .chk    : Netgear header (chk.py), payload = whole pureUBI image
  bootfs  : entries {u32 tot, u32 namelen+9, u32 datalen, u32 ~crc32(hdr[0:12])}
            name\\0 data, u32 ~crc32(name\\0 data); next entry at off+tot+4; u32 0 ends
  vmlinux.lz: <u32 load, u32 entry, u32 len, 'BRCM', u32 0> + LZMA-alone (lc1 lp2 pb2, 4M)
"""
import lzma
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import chk  # noqa: E402

PEB = 131072


def crc(b):
    return zlib.crc32(b) ^ 0xffffffff


# --- UBI ---------------------------------------------------------------------
def ubi_volumes(ubi):
    vid_off = struct.unpack('>I', ubi[16:20])[0]
    data_off = struct.unpack('>I', ubi[20:24])[0]
    leb = PEB - data_off
    vols = {}
    for i in range(len(ubi) // PEB):
        v = ubi[i * PEB + vid_off:i * PEB + vid_off + 64]
        if v[:4] != b'UBI!':
            continue
        vid, lnum = struct.unpack('>II', v[8:16])
        vtype = v[5]
        dsize = struct.unpack('>I', v[20:24])[0]
        n = dsize if vtype == 2 else leb
        vols.setdefault(vid, {})[lnum] = ubi[i * PEB + data_off:i * PEB + data_off + n]
    # volume table = layout volume LEB 0
    vtbl = vols[0x7fffefff][0]
    names = {}
    for idx in range(128):
        r = vtbl[idx * 172:(idx + 1) * 172]
        rp = struct.unpack('>I', r[0:4])[0]
        if rp == 0:
            continue
        nl = struct.unpack('>H', r[14:16])[0]
        names[idx] = dict(name=r[16:16 + nl].decode(), reserved=rp,
                          type='static' if r[12] == 2 else 'dynamic',
                          autoresize=bool(r[144] & 1))
    out = {}
    for vid, info in names.items():
        lebs = vols.get(vid, {})
        data = b''.join(lebs[k] for k in sorted(lebs))
        out[vid] = dict(info, data=data)
    return out, leb


def cmd_split(chkfile, outdir):
    d = open(chkfile, 'rb').read()
    hl = chk.parse(d)['hl']
    vols, leb = ubi_volumes(d[hl:])
    os.makedirs(outdir, exist_ok=True)
    ini = []
    # keep the stock physical order: bootfs, METADATA, METADATACOPY, rootfs
    order = sorted(vols, key=lambda v: {10: 0, 1: 1, 2: 2, 0: 3}.get(v, 9))
    for vid in order:
        v = vols[vid]
        data = v['data']
        if v['type'] == 'dynamic':
            data = data.rstrip(b'\xff')
        fn = 'vol_%d_%s.bin' % (vid, v['name'])
        open(os.path.join(outdir, fn), 'wb').write(data)
        ini += ['[%s]' % v['name'], 'mode=ubi', 'image=%s' % fn, 'vol_id=%d' % vid,
                'vol_type=%s' % v['type'], 'vol_name=%s' % v['name'],
                'vol_alignment=1']
        ini += ['vol_size=%d' % (v['reserved'] * leb)]
        if v['autoresize']:
            ini += ['vol_flags=autoresize']
        ini.append('')
        print(vid, v['name'], v['type'], 'reserved', v['reserved'], 'bytes', len(data))
    open(os.path.join(outdir, 'ubinize.ini'), 'w', newline='\n').write('\n'.join(ini))


# --- bootfs ------------------------------------------------------------------
def bootfs_parse(d):
    ents, o = [], 0
    while o + 16 <= len(d):
        tot, nlx, dl, _ = struct.unpack_from('>IIII', d, o)
        if tot == 0:
            break
        e = d.index(b'\0', o + 16)
        ents.append((d[o + 16:e], d[e + 1:e + 1 + dl]))
        o += tot + 4
    return ents


def bootfs_build(ents):
    out = b''
    for name, data in ents:
        body = name + b'\0' + data
        h = struct.pack('>III', 16 + len(body), len(name) + 9, len(data))
        out += h + struct.pack('>I', crc(h)) + body + struct.pack('>I', crc(body))
    return out + b'\0' * 4


def mk_vmlinux_lz(kernel, load=0xC0018000):
    filt = [{'id': lzma.FILTER_LZMA1, 'dict_size': 4 << 20, 'lc': 1, 'lp': 2, 'pb': 2,
             'preset': 9 | lzma.PRESET_EXTREME}]
    z = bytearray(lzma.compress(kernel, format=lzma.FORMAT_ALONE, filters=filt))
    # verify the bitstream as written (unknown size + end marker) ...
    assert lzma.decompress(bytes(z), format=lzma.FORMAT_ALONE) == kernel
    # ... then store the known size like stock: CFE's LzmaDecode stops after
    # that many bytes and never reads the end marker
    z[5:13] = struct.pack('<q', len(kernel))
    return struct.pack('<III', load, load, len(z)) + b'BRCM' + b'\0' * 4 + bytes(z)


def cmd_bootfs(src, dst, kernel=None, dtb=None, board_dtb=None):
    d = open(src, 'rb').read()
    ents = bootfs_parse(d)
    assert bootfs_build(ents) == d, 'bootfs rebuild self-test failed'
    new = []
    for name, data in ents:
        if name == b'vmlinux.lz' and kernel:
            data = mk_vmlinux_lz(open(kernel, 'rb').read())
        elif name.endswith(b'.dtb') and dtb:
            data = open(dtb, 'rb').read()
        elif name == b'vmlinux.sig':
            raise SystemExit('signed image: not supported')
        new.append((name, data))
        # CFE looks for <BoardId>.dtb before 963178.dtb: add it after the reference DTBs
        if board_dtb and name == b'963178REF1.dtb':
            new.append((b'RAX50v2.dtb', open(board_dtb, 'rb').read()))
    for name, data in new:
        print('%-16s %8d' % (name.decode(), len(data)))
    open(dst, 'wb').write(bootfs_build(new))


def cmd_chk(stock, ubi, out):
    sd = open(stock, 'rb').read()
    p = chk.parse(sd)
    body = open(ubi, 'rb').read()
    assert len(body) % PEB == 0, 'UBI image must be whole PEBs'
    # Broadcom WFI tag (bcmTag.h): {crc, version, chip, flash type, flags},
    # crc = crc32 without final xor over the image; copy the rest from stock
    stag = sd[-20:]
    assert crc(sd[p['hl']:-20]) == struct.unpack('<I', stag[:4])[0], 'stock WFI tag?'
    payload = body + struct.pack('<I', crc(body)) + stag[4:]
    open(out, 'wb').write(chk.build(payload, p['board'], bytes.fromhex(p['ver'])))
    print('wrote', out, len(payload) + p['hl'])


if __name__ == '__main__':
    a = sys.argv[1:]
    if a[0] == 'split':
        cmd_split(a[1], a[2])
    elif a[0] == 'bootfs':
        k = a[a.index('--kernel') + 1] if '--kernel' in a else None
        t = a[a.index('--dtb') + 1] if '--dtb' in a else None
        b = a[a.index('--board-dtb') + 1] if '--board-dtb' in a else None
        cmd_bootfs(a[1], a[2], k, t, b)
    elif a[0] == 'chk':
        cmd_chk(a[1], a[2], a[3])
