"""Prepare the 4.19 wl blob (wl.o_saved-63178-arm) for linking into the 7.4 Thumb-2 shim module.

Outputs (into <out>/):
  remove_sections.txt   sections to drop (4.19 module metadata, bug table)
  weaken.txt            every global defined in a glue object (closed + GPL glue); our strong
                        definitions override them, the rest stays as dead weak code
  redef.txt             objcopy --redefine-syms list:
                          call targets that will be Thumb  -> __wlv_<sym>  (ARM->Thumb veneer)
                          data imports used only by dead glue -> __wld_<sym> (dummy storage)
  wl_veneers.S          ARM-state veneers. A target reached by the core goes to the real symbol
                        (or its shim remap); one reached only by dead glue goes to wlshim_unreachable
  wl_dead_data.c        dummy storage for glue-only data imports
  wl_entries.S/.h       Thumb->ARM entry veneers for the glue->core API (wlc_attach, ...)
  core_needs.txt        the symbols the shim + rebuilt hnd + kernel must provide, by class
Usage: python -I prep_blob.py <blob.o> <objranges.tsv> <glue_to_core_api.txt> <out_dir> [funcs.tsv]
Reloc sites are attributed by the containing function symbol (funcs.tsv: name, section, off, size,
object); objranges.tsv is the fallback for sites outside any sized function.
"""
import struct, sys, os, collections, builtins

def open(path, mode='r', *a, **k):         # text files are written LF-only: the VM reads them
    if 'b' not in mode and ('w' in mode or 'a' in mode):
        k.setdefault('newline', '\n')
    return builtins.open(path, mode, *a, **k)

GLUE_GPL = {'wldev_common.c', 'wl_cfg80211.c', 'wl_cfgp2p.c', 'wl_core.c', 'wl_feature.c', 'wl_linux_mon.c'}
def group(obj):
    if obj in GLUE_GPL: return 'GLUE'
    if obj.startswith('wl_') or obj == 'wl.mod.c': return 'GLUE'
    return 'CORE'          # includes the blob's own hnddma* / bcmiov / bcm_app_utils

REMOVE = ['__bug_table', '.modinfo', '__param', '___ksymtab+wl_pktfwd_lut',
          '___ksymtab+wl_pktfwd_pktlist_context', '__ksymtab_strings', '.comment']
# core imports that the shim provides under another name
REMAP = {
    'printk': 'wlshim_printk',              # 7.4 only exports _printk
    'skb_push': 'bskb_push', 'skb_pull': 'bskb_pull', 'skb_put': 'bskb_put',
    '___pskb_trim': 'bskb___pskb_trim',
    '__alloc_skb': 'wlshim_alloc_skb_nl',   # csimon netlink: real skb, returns NULL in M1
    '__stack_chk_fail': 'wlshim_stack_chk_fail',
    'strncpy': 'wlshim_strncpy', 'jiffies_to_msecs': 'wlshim_jiffies_to_msecs',
}
DATA_REMAP = {'__stack_chk_guard': 'wlshim_stack_chk_guard', 'gbpm_g': 'wlshim_gbpm_g'}
CALL = {1, 28, 29}

def load(path):
    d = open(path, 'rb').read()
    shoff, = struct.unpack_from('<I', d, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 0x2e)
    secs = [struct.unpack_from('<10I', d, shoff + i * shentsize) for i in range(shnum)]
    st = secs[shstrndx]
    secname = lambda i: d[st[4] + secs[i][0]:d.index(b'\0', st[4] + secs[i][0])].decode()
    symtab = [s for s in secs if s[1] == 2][0]; strtab = secs[symtab[6]]
    syms = []
    for i in range(symtab[5] // 16):
        n, val, sz, info, oth, shn = struct.unpack_from('<IIIBBH', d, symtab[4] + i * 16)
        syms.append(dict(name=d[strtab[4] + n:d.index(b'\0', strtab[4] + n)].decode(), val=val, size=sz,
                         bind=info >> 4, type=info & 0xf, shn=shn,
                         sec=secname(shn) if 0 < shn < len(secs) else None))
    relocs = []   # (target section name, offset, type, sym index)
    for s in secs:
        if s[1] != 9: continue
        tgt = secname(s[7])
        for k in range(s[5] // 8):
            off, info = struct.unpack_from('<II', d, s[4] + k * 8)
            relocs.append((tgt, off, info & 0xff, info >> 8))
    return syms, relocs

def main():
    blob, ranges, apifile, out = sys.argv[1:5]
    os.makedirs(out, exist_ok=True)
    rng = collections.defaultdict(list)
    for l in open(ranges):
        obj, sec, lo, hi = l.rstrip('\n').split('\t'); rng[sec].append((int(lo, 16), int(hi, 16), obj))
    def obj_at(sec, off):
        for lo, hi, o in rng.get(sec, ()):
            if lo <= off < hi: return o
        return None
    syms, relocs = load(blob)
    fobj = {}
    if len(sys.argv) > 5:
        for l in open(sys.argv[5]):
            f = l.rstrip('\n').split('\t')
            if len(f) >= 5: fobj[f[0]] = f[4]
    funcs = collections.defaultdict(list)
    for s in syms:
        if s['type'] == 2 and s['size'] and s['sec']:
            funcs[s['sec']].append((s['val'], s['val'] + s['size'], s['name']))
    for v in funcs.values(): v.sort()
    import bisect
    fkeys = {k: [a for a, _, _ in v] for k, v in funcs.items()}
    def obj_at2(sec, off):
        v = funcs.get(sec)
        if v:
            i = bisect.bisect_right(fkeys[sec], off) - 1
            if i >= 0 and v[i][0] <= off < v[i][1] and v[i][2] in fobj:
                return fobj[v[i][2]]
        return obj_at(sec, off)
    # globals defined in glue objects
    glue_defs = set()
    for s in syms:
        if s['bind'] in (1, 2) and s['shn'] and s['type'] in (1, 2) and s['sec']:
            o = fobj.get(s['name']) or obj_at(s['sec'], s['val'])
            if o and group(o) == 'GLUE': glue_defs.add(s['name'])
            if s['sec'] in ('.init.text', '.exit.text'): glue_defs.add(s['name'])
    glue_defs |= {'init_module', 'cleanup_module'} & {s['name'] for s in syms}
    # who references what
    use = collections.defaultdict(lambda: {'CORE_CALL': 0, 'CORE_DATA': 0, 'GLUE_CALL': 0, 'GLUE_DATA': 0})
    unknown_site = 0
    for sec, off, typ, si in relocs:
        s = syms[si]
        if not s['name'] or s['type'] == 3: continue
        o = obj_at2(sec, off)
        if o is None:
            if sec.startswith('.text') or sec in ('.init.text', '.exit.text'): unknown_site += 1
            g = 'GLUE'          # .data/.rodata/__param/... references: treat as glue (conservative)
        else:
            g = group(o)
        use[s['name']]['%s_%s' % (g, 'CALL' if typ in CALL else 'DATA')] += 1
    undefined = {s['name'] for s in syms if s['shn'] == 0 and s['name']}
    blob_funcs = {s['name'] for s in syms if s['type'] == 2 and s['shn']}
    api_all = [l.split()[0] for l in open(apifile) if l.strip() and not l.startswith('#')]
    api = [n for n in api_all if n in blob_funcs]      # data symbols need no entry veneer
    api_data = [n for n in api_all if n not in blob_funcs]
    core_to_glue = sorted(n for n in glue_defs if use[n]['CORE_CALL'])
    redef, ven, dead_data, needs = [], [], [], collections.defaultdict(list)
    for n in sorted(undefined):
        u = use[n]
        if u['CORE_CALL'] or u['GLUE_CALL']:
            redef.append((n, '__wlv_' + n))
            if u['CORE_CALL']:
                tgt = REMAP.get(n, n); ven.append((n, tgt, True))
                needs['call:' + ('shim' if n in REMAP else 'kernel/hnd/shim')].append(tgt)
            else:
                ven.append((n, None, False))
            if u['CORE_DATA'] or u['GLUE_DATA']:
                needs['WARN call+data'].append(n)
        elif n in DATA_REMAP:
            redef.append((n, DATA_REMAP[n])); needs['data:shim'].append(DATA_REMAP[n])
        elif u['CORE_DATA']:
            if False:
                redef.append((n, DATA_REMAP[n])); needs['data:shim'].append(DATA_REMAP[n])
            else:
                needs['data:kernel'].append(n)
        elif u['GLUE_DATA']:
            redef.append((n, '__wld_' + n)); dead_data.append(n)
    for n in core_to_glue:
        redef.append((n, '__wlv_' + n)); ven.append((n, n, True)); needs['call:glue (implement)'].append(n)
    open(os.path.join(out, 'remove_sections.txt'), 'w').write('\n'.join(REMOVE) + '\n')
    open(os.path.join(out, 'weaken.txt'), 'w').write('\n'.join(sorted(glue_defs)) + '\n')
    open(os.path.join(out, 'redef.txt'), 'w').write(''.join('%s %s\n' % r for r in redef))
    with open(os.path.join(out, 'wl_veneers.S'), 'w') as f:
        f.write('/* generated by prep_blob.py */\n\t.syntax unified\n\t.arm\n'
                '\t.section .text.wl_veneers,"ax",%progbits\n\t.align 2\n')
        for n, tgt, live in ven:
            f.write('\t.global __wlv_%s\n\t.type __wlv_%s, %%function\n__wlv_%s:\n' % (n, n, n))
            if live:
                f.write('\tldr\tip, =%s\n\tbx\tip\n' % tgt)
            else:   # dead glue only: report and return 0
                f.write('\tadr\tr0, 1f\n\tldr\tip, =wlshim_unreachable\n\tbx\tip\n1:\t.asciz "%s"\n' % n)
            f.write('\t.ltorg\n\t.align 2\n')
    with open(os.path.join(out, 'wl_dead_data.c'), 'w') as f:
        f.write('/* generated by prep_blob.py: storage for data imports of dead glue code */\n'
                '#include <linux/compiler.h>\n')
        for n in dead_data:
            f.write('char __wld_%s[256] __aligned(8);\n' % n)
    with open(os.path.join(out, 'wl_entries.S'), 'w') as f:
        f.write('/* generated by prep_blob.py: Thumb->ARM entries into the blob */\n\t.syntax unified\n'
                '\t.thumb\n\t.section .text.wl_entries,"ax",%progbits\n\t.align 2\n')
        for n in api:
            f.write('\t.global __wlt_%s\n\t.type __wlt_%s, %%function\n\t.thumb_func\n__wlt_%s:\n'
                    '\tldr\tip, =%s\n\tbx\tip\n\t.ltorg\n\t.align 2\n' % (n, n, n, n))
    with open(os.path.join(out, 'wl_entries.h'), 'w') as f:
        f.write('/* generated by prep_blob.py: route glue calls into the ARM blob via Thumb->ARM veneers */\n'
                '#pragma once\n' + ''.join('#define %s __wlt_%s\n' % (n, n) for n in api))
    with open(os.path.join(out, 'core_needs.txt'), 'w') as f:
        for k in sorted(needs):
            f.write('## %s (%d)\n%s\n\n' % (k, len(needs[k]), ' '.join(sorted(set(needs[k])))))
    print('api data (no veneer): %s' % ' '.join(api_data))
    print('glue defs weakened %d, redefs %d (veneers %d live %d, dead-data %d), core->glue %d, api %d, '
          'unmapped text sites %d' % (len(glue_defs), len(redef), len(ven), sum(1 for v in ven if v[2]),
                                      len(dead_data), len(core_to_glue), len(api), unknown_site))
    for k in sorted(needs): print(' ', k, len(set(needs[k])))

if __name__ == '__main__':
    main()
