"""Netgear .chk header: parse / verify / build (algorithm as in OpenWrt mkchkimg)."""
import struct, sys
from itertools import accumulate

def nchk(data):
    c0 = c1 = 0
    for b in data:
        c0 += b
        c1 += c0
    c0 &= 0xffffffff; c1 &= 0xffffffff
    x = (c0 & 0xffff) + (c0 >> 16); c0 = ((x >> 16) + x) & 0xffff
    x = (c1 & 0xffff) + (c1 >> 16); c1 = ((x >> 16) + x) & 0xffff
    return (c1 << 16) | c0

def nchk_fast(data):
    """nchk() at C speed: c0 = sum of the bytes, c1 = sum of the running sums of c0."""
    c0 = sum(data); c1 = sum(accumulate(data))
    c0 &= 0xffffffff; c1 &= 0xffffffff
    x = (c0 & 0xffff) + (c0 >> 16); c0 = ((x >> 16) + x) & 0xffff
    x = (c1 & 0xffff) + (c1 >> 16); c1 = ((x >> 16) + x) & 0xffff
    return (c1 << 16) | c0

HDR = '>4sI8sIIIIII'

def build(payload, board_id, ver=bytes([1, 1, 1, 7, 28, 2, 1, 36])):
    hl = struct.calcsize(HDR) + len(board_id)
    ck = nchk_fast(payload)
    h = struct.pack(HDR, b'*#$^', hl, ver, ck, 0, len(payload), 0, ck, 0) + board_id
    hc = nchk(h)
    h = h[:struct.calcsize(HDR) - 4] + struct.pack('>I', hc) + board_id
    return h + payload

def parse(d):
    m, hl, ver, kc, rc, kl, rl, ic, hc = struct.unpack_from(HDR, d)
    bid = d[struct.calcsize(HDR):hl]
    return dict(magic=m, hl=hl, ver=ver.hex(), kc=kc, rc=rc, kl=kl, rl=rl, ic=ic, hc=hc, board=bid)

if __name__ == '__main__':
    d = open(sys.argv[1], 'rb').read()
    p = parse(d); print({k: (hex(v) if isinstance(v, int) else v) for k, v in p.items()})
    hl = p['hl']
    h0 = bytearray(d[:hl]); h0[struct.calcsize(HDR) - 4:struct.calcsize(HDR)] = b'\0' * 4
    print('hdr chk calc', hex(nchk(bytes(h0))), 'ok' if nchk(bytes(h0)) == p['hc'] else 'MISMATCH')
    kc = nchk_fast(d[hl:hl + p['kl']])
    print('kernel chk calc', hex(kc), 'ok' if kc == p['kc'] else 'MISMATCH')
    if len(sys.argv) > 2:
        r = build(d[hl:], p['board'], bytes.fromhex(p['ver']))
        print('rebuild identical:', r == d)
