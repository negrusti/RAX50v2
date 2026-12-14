"""Point the blob's branch relocations (PC24/CALL/JUMP24) for each function F at __wltr_F.

Runs in the VM on the ld -r merge of wl_prep.o and trace_refs.o (which supplies the undefined
__wltr_F symbols). The edit is in place: only r_info symbol indices change.
Usage: python3 retarget_calls.py obj.o trace.txt
"""
import struct, sys

def main(path, listfile):
    funcs = [l.split()[0] for l in open(listfile) if l.strip() and not l.startswith('#')]
    d = bytearray(open(path, 'rb').read())
    shoff, = struct.unpack_from('<I', d, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 0x2e)
    secs = [struct.unpack_from('<10I', d, shoff + i * shentsize) for i in range(shnum)]
    symtab = [s for s in secs if s[1] == 2][0]
    strtab = secs[symtab[6]]
    idx = {}
    for i in range(symtab[5] // 16):
        n, = struct.unpack_from('<I', d, symtab[4] + i * 16)
        info = d[symtab[4] + i * 16 + 12]
        name = d[strtab[4] + n:d.index(b'\0', strtab[4] + n)].decode()
        if name in idx and name in funcs:
            sys.exit('duplicate symbol ' + name)
        if name in funcs and info >> 4 != 1:
            sys.exit(name + ' is not a global symbol (calls to it are resolved in-section)')
        idx.setdefault(name, i)
    count = {}
    for f in funcs:
        if f not in idx or '__wltr_' + f not in idx:
            sys.exit('missing symbol for ' + f)
        count[f] = 0
    rev = {idx[f]: idx['__wltr_' + f] for f in funcs}
    names = {idx[f]: f for f in funcs}
    for s in secs:
        if s[1] != 9 or not (secs[s[7]][2] & 4):      # SHT_REL against executable sections
            continue
        for k in range(s[5] // 8):
            o = s[4] + k * 8 + 4
            info, = struct.unpack_from('<I', d, o)
            t, si = info & 0xff, info >> 8
            if si in rev and t in (1, 28, 29):
                struct.pack_into('<I', d, o, (rev[si] << 8) | t)
                count[names[si]] += 1
    open(path, 'wb').write(d)
    print('retargeted:', ', '.join('%s %d' % kv for kv in count.items()))

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
