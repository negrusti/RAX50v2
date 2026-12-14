"""Make the BCM6715 (5 GHz) firmware files for brcmfmac from the stock firmware's root filesystem.

  wififw.py <extracted stock rootfs> <out dir>

The firmware is Broadcom's, shipped by Netgear; it is not redistributed here. From the stock rootfs:
  etc/wlan/dhd/6715b0/rtecdc.bin  -> brcmfmac6715-pcie.bin (unchanged)
  etc/wlan/nvram/RAX50v2.nvm      -> brcmfmac6715-pcie.txt: the "1:" entries (the PCIe radio,
                                     devpath pcie/1/1) in their order, prefix removed, one per line
"""
import hashlib
import os
import sys

FW_SHA = 'a708e72471f3e12098867d661c702926f1f4533b58d10849ca515f566f518106'
TXT_SHA = '68aa4fb7bc24dc05aa2d84ce8524a04af56a4b9146db12c6827b3c83061851b6'

root, out = sys.argv[1:3]
fw = open(os.path.join(root, 'etc/wlan/dhd/6715b0/rtecdc.bin'), 'rb').read()
nvm = open(os.path.join(root, 'etc/wlan/nvram/RAX50v2.nvm'), 'rb').read().decode('latin1')
txt = ''.join(e[2:] + '\n' for e in nvm.split('\0')
              if e.startswith('1:') and not e.startswith('1:devpath')).encode()
for name, data, want in (('brcmfmac6715-pcie.bin', fw, FW_SHA), ('brcmfmac6715-pcie.txt', txt, TXT_SHA)):
    got = hashlib.sha256(data).hexdigest()
    if got != want:
        sys.exit('%s: sha256 %s, expected %s (tested stock firmware V1.1.7.40)' % (name, got, want))
    with open(os.path.join(out, name), 'wb') as f:
        f.write(data)
    print(name, len(data), 'bytes')
