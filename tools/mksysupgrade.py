"""Build a RAX50v2 sysupgrade image (OpenWrt-style tar) for rax-sysupgrade.
   mksysupgrade.py <bootfs> <root squashfs> <version> <out.tar>
Contents: sysupgrade-rax50v2/CONTROL (BOARD, VERSION, MD5_bootfs, MD5_root), bootfs (CFE
filestruct_full.bin volume: stock cferam, DTBs, vmlinux.lz), root (SquashFS for the rootfs volume)."""
import hashlib, io, sys, tarfile

bootfs, root, version, out = sys.argv[1:5]
files = {'bootfs': open(bootfs, 'rb').read(), 'root': open(root, 'rb').read()}
assert files['root'][:4] == b'hsqs', 'root is not SquashFS'
control = 'BOARD=rax50v2\nVERSION=%s\n' % version
control += ''.join('MD5_%s=%s\n' % (k, hashlib.md5(v).hexdigest()) for k, v in files.items())
with tarfile.open(out, 'w', format=tarfile.USTAR_FORMAT) as t:
    for name, data in [('CONTROL', control.encode())] + list(files.items()):
        ti = tarfile.TarInfo('sysupgrade-rax50v2/' + name)
        ti.size, ti.mode, ti.mtime = len(data), 0o644, 0
        t.addfile(ti, io.BytesIO(data))
print(control, end='')
