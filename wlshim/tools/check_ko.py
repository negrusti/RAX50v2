"""Offline check of wlshim.ko against what the 7.4 Thumb-2 ARM module loader rejects.

  * R_ARM_CALL / R_ARM_JUMP24 / R_ARM_PC24 (ARM code) to a Thumb or undefined (kernel = Thumb) symbol
  * R_ARM_THM_CALL / R_ARM_THM_JUMP24 (Thumb code) to a defined ARM function
  * leftover 4.19 sections (__bug_table, __ksymtab*, __param from the blob)
  * relocation types the loader does not handle
and prints section sizes (module area pressure).
Usage: python -I check_ko.py wlshim.ko
"""
import struct, sys, collections

HANDLED = {0, 1, 2, 3, 28, 29, 38, 40, 42, 43, 44, 47, 48, 10, 30, 51, 52, 102, 25, 26, 41}
NAMES = {1: 'PC24', 2: 'ABS32', 3: 'REL32', 28: 'CALL', 29: 'JUMP24', 10: 'THM_CALL', 30: 'THM_JUMP24',
         43: 'MOVW_ABS_NC', 44: 'MOVT_ABS', 47: 'THM_MOVW_ABS_NC', 48: 'THM_MOVT_ABS', 42: 'PREL31',
         40: 'V4BX', 38: 'TARGET1', 51: 'THM_JUMP19', 102: 'THM_JUMP11', 25: 'BASE_PREL', 26: 'GOT_BREL',
         41: 'TARGET2', 52: 'THM_JUMP6'}

def main(path):
    d = open(path, 'rb').read()
    shoff, = struct.unpack_from('<I', d, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 0x2e)
    secs = [struct.unpack_from('<10I', d, shoff + i * shentsize) for i in range(shnum)]
    st = secs[shstrndx]
    nm = lambda i: d[st[4] + secs[i][0]:d.index(b'\0', st[4] + secs[i][0])].decode()
    symtab = [s for s in secs if s[1] == 2][0]
    strtab = secs[symtab[6]]
    syms = []
    for i in range(symtab[5] // 16):
        n, val, sz, info, oth, shn = struct.unpack_from('<IIIBBH', d, symtab[4] + i * 16)
        syms.append((d[strtab[4] + n:d.index(b'\0', strtab[4] + n)].decode(), val, info & 0xf, shn))
    bad = collections.Counter()
    examples = collections.defaultdict(list)
    types = collections.Counter()
    for s in secs:
        if s[1] != 9:
            continue
        tgt = nm(s[7])
        if not (secs[s[7]][2] & 2):          # SHF_ALLOC only; debug sections are not relocated
            continue
        for k in range(s[5] // 8):
            off, info = struct.unpack_from('<II', d, s[4] + k * 8)
            t, si = info & 0xff, info >> 8
            types[t] += 1
            name, val, typ, shn = syms[si]
            why = None
            if t not in HANDLED:
                why = 'unhandled type %d' % t
            elif t in (1, 28, 29):
                if shn == 0:
                    why = 'ARM branch to undefined (kernel Thumb) ' + name
                elif typ == 2 and val & 1:
                    why = 'ARM branch to Thumb ' + name
            elif t in (10, 30):
                if shn != 0 and typ == 2 and not val & 1:
                    why = 'Thumb branch to ARM ' + name
            if why:
                key = why.split(' ')[0:4]
                bad[' '.join(key)] += 1
                if len(examples[' '.join(key)]) < 8:
                    examples[' '.join(key)].append('%s+0x%x -> %s' % (tgt, off, name))
    print('reloc types:', ', '.join('%s=%d' % (NAMES.get(t, t), n) for t, n in types.most_common()))
    leftover = [nm(i) for i in range(shnum) if any(x in nm(i) for x in ('__bug_table', '__ksymtab', '__param', '.modinfo'))]
    print('sections of interest:', leftover)
    alloc = collections.Counter()
    for i, s in enumerate(secs):
        if s[2] & 2:
            alloc['text' if s[2] & 4 else ('data' if s[2] & 1 else 'rodata')] += s[5]
    print('alloc sizes:', dict(alloc), 'total %.1f MB' % (sum(alloc.values()) / 1048576))
    if not bad:
        print('OK: no loader-rejected branch relocations')
    for k, n in bad.items():
        print('BAD %s: %d, e.g.' % (k, n))
        for e in examples[k]:
            print('    ', e)
    return 1 if bad else 0

if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
