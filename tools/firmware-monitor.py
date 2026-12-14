#!/usr/bin/env python3
"""Monitor official RAX50v2 releases for BCM6715 firmware updates."""
import argparse
import ast
import hashlib
import html
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from datetime import datetime, timezone

ROOT = Path(__file__).resolve().parent.parent
STATE = ROOT / 'tools/firmware-state.json'
SUPPORT = 'https://support.netgear.com/support/product/rax50v2'
GPL = 'https://www.downloads.netgear.com/files/GDC/2649_GPLv1.html'
DOWNLOAD = 'https://www.downloads.netgear.com/files/GDC/RAX50/RAX50v2-V{}.zip'
BASELINE_SOURCE = ROOT / 'tools/wififw.py'
STATE_SCHEMA = 2
BLOB = 'etc/wlan/dhd/6715b0/rtecdc.bin'
NVRAM = 'etc/wlan/nvram/RAX50v2.nvm'
VERSION = r'\d+(?:\.\d+){3}'


def run(*args, capture=False):
    executable = shutil.which(str(args[0]))
    if executable is None:
        raise RuntimeError(f'Required executable not found: {args[0]} (on Windows, use WSL)')
    return subprocess.run([executable, *map(str, args[1:])], cwd=ROOT, check=True,
                          text=True, encoding='utf-8', errors='replace',
                          stdout=subprocess.PIPE if capture else None).stdout


def version_key(value):
    if not re.fullmatch(VERSION, value):
        raise ValueError(f'Invalid version: {value!r}')
    return tuple(map(int, value.split('.')))


def repository_baseline():
    """Read constants without importing or executing the repository extractor."""
    source = BASELINE_SOURCE.read_text(encoding='utf-8')
    tree = ast.parse(source, filename=str(BASELINE_SOURCE))
    values = {}
    for node in tree.body:
        if isinstance(node, ast.Assign):
            for target in node.targets:
                if isinstance(target, ast.Name) and target.id in ('FW_SHA', 'TXT_SHA'):
                    values[target.id] = ast.literal_eval(node.value)
    for name in ('FW_SHA', 'TXT_SHA'):
        if not isinstance(values.get(name), str) or not re.fullmatch(r'[a-fA-F0-9]{64}', values[name]):
            raise ValueError(f'Missing or invalid {name} in {BASELINE_SOURCE}')
    versions = set(re.findall(r'tested stock firmware V(' + VERSION + r')\b', source, re.I))
    if len(versions) != 1:
        raise ValueError(f'Expected one tested stock firmware version in {BASELINE_SOURCE}; found {versions}')
    return dict(netgear_version=versions.pop(), wireless={'sha256': values['FW_SHA'].lower()},
                pcie_nvram_sha256=values['TXT_SHA'].lower())


def validate_baseline(expected, inspected):
    for key, want, got in (
        ('Netgear version', expected['netgear_version'], inspected['netgear_version']),
        ('FW_SHA', expected['wireless']['sha256'], inspected['wireless']['sha256']),
        ('TXT_SHA', expected['pcie_nvram_sha256'], inspected['pcie_nvram_sha256']),
    ):
        if want != got:
            raise ValueError(f'Baseline {key} mismatch: expected {want}, got {got}')


def load_state(baseline):
    if not STATE.exists():
        return {}
    state = json.loads(STATE.read_text(encoding='utf-8'))
    if state.get('schema') != STATE_SCHEMA or state.get('repository_baseline') != baseline:
        print('Ignoring cache: schema or repository baseline changed')
        return {}
    return state


def fetch(url, target=None):
    args = ['curl', '--fail', '--silent', '--show-error', '--location',
            '--proto', '=https', '--proto-redir', '=https', '--retry', '2',
            '--connect-timeout', '20', '--max-time', '240',
            '--user-agent', 'RAX50v2-firmware-monitor/1.0']
    if target is not None:
        run(*args, '--max-filesize', str(256 * 1024 * 1024), '-o', target, url)
        return None
    return run(*args, '--max-filesize', str(16 * 1024 * 1024), url, capture=True)


def visible_text(page):
    return html.unescape(re.sub(r'<[^>]*>', ' ', page))


def support_versions(page):
    page = html.unescape(page).replace(r'\/', '/')
    text = visible_text(page)
    # Match explicit product filenames/titles and the support page's release labels.
    found = set(re.findall(r'RAX50v2[-_\s]+V?(' + VERSION + r')\b', page, re.I))
    found.update(re.findall(r'Firmware\s+Version\s+V?(' + VERSION + r')\b', text, re.I))
    return found


def gpl_versions(page):
    # The GPL index is shared by hundreds of models. Only use the RAX50v2 row.
    text = visible_text(page)
    match = re.search(r'\bRAX50v2\s+For\s+Firmware\s+Version\s+'
                      r'((?:V?' + VERSION + r'\s*,?\s*)+)', text, re.I)
    return set(re.findall(VERSION, match.group(1))) if match else set()


def discover_latest():
    versions = set()
    for url, parser in ((SUPPORT, support_versions), (GPL, gpl_versions)):
        try:
            found = parser(fetch(url))
            if not found:
                raise ValueError('No release versions found')
            print(f'{url}: {", ".join(sorted(found, key=version_key))}', flush=True)
            versions.update(found)
        except (ValueError, subprocess.CalledProcessError) as exc:
            print(f'Warning: {url}: {exc}', file=sys.stderr)
    if not versions:
        raise RuntimeError('Neither Netgear source yielded a release version')
    return max(versions, key=version_key)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def blob_metadata(data):
    # Broadcom banners usually contain "version x.x.x.x (rNNN) FWID ...".
    # Avoid mistaking an unrelated dotted number in the binary for its version.
    banners = []
    for item in re.findall(rb'[\x20-\x7e]{8,}', data):
        line = item.decode('ascii')
        match = re.search(r'\bversion\s*[:=]?\s*(' + VERSION + r')\b', line, re.I)
        if match and len(line) <= 2048:
            banners.append((match.group(1), line))
    strong = [x for x in banners if re.search(r'\bFWID\b|\(r\d+\)|\bwl\d*:', x[1], re.I)]
    candidates = strong or banners
    versions = {x[0] for x in candidates}
    if len(versions) != 1:
        raise ValueError(f'Expected one Broadcom version; found {sorted(versions)}')
    version = versions.pop()
    banner = max((line for v, line in candidates if v == version),
                 key=lambda line: ('FWID' in line.upper(), len(line)))
    fwid = re.search(r'\bFWID\s*[:=]?\s*([0-9a-f]+-[0-9a-f]+)', banner, re.I)
    revision = re.search(r'\(r(\d+)\)', banner, re.I)
    date = re.search(r'\b(?:Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec)\s+'
                     r'\d{1,2}\s+\d{4}(?:\s+\d{2}:\d{2}:\d{2})?', banner)
    return dict(version=version, sha256=sha256(data), size=len(data),
                fwid=fwid.group(1) if fwid else None,
                revision=revision.group(1) if revision else None,
                build_date=date.group(0) if date else None)


def inspect_release(version):
    url = DOWNLOAD.format(version)
    print(f'Inspecting Netgear V{version}: {url}', flush=True)
    with tempfile.TemporaryDirectory(prefix='rax50v2-monitor-') as temp:
        work = Path(temp)
        archive = work / 'stock.zip'
        fetch(url, archive)
        chk = work / 'stock.chk'
        with zipfile.ZipFile(archive) as z:
            members = [i for i in z.infolist() if re.fullmatch(
                r'RAX50v2-V' + re.escape(version) + r'(?:_[\d.]+)?\.chk',
                Path(i.filename).name, re.I)]
            if len(members) != 1:
                raise ValueError(f'Expected one matching .chk; found {len(members)}')
            if members[0].file_size > 256 * 1024 * 1024:
                raise ValueError('Unexpected .chk size')
            # Use a fixed filename rather than extracting paths from the ZIP.
            with z.open(members[0]) as src, chk.open('wb') as dst:
                shutil.copyfileobj(src, dst)
        stock = work / 'stock'
        rootfs = work / 'rootfs'
        run(sys.executable, ROOT / 'tools/rax50img.py', 'split', chk, stock)
        run('unsquashfs', '-q', '-n', '-d', rootfs,
            stock / 'vol_0_rootfs_ubifs.bin', BLOB, NVRAM)
        data = (rootfs / BLOB).read_bytes()
        nvm = (rootfs / NVRAM).read_bytes()
        wireless = blob_metadata(data)
        # Detect changes to the PCIe radio calibration, not unrelated NVRAM entries.
        pci_nvram = ''.join(e[2:] + '\n' for e in nvm.decode('latin1').split('\0')
                            if e.startswith('1:') and not e.startswith('1:devpath')).encode('utf-8')
        if not pci_nvram:
            raise ValueError('No PCIe NVRAM entries found')
        return dict(netgear_version=version, download_url=url,
                    wireless=wireless, nvram_sha256=sha256(nvm),
                    pcie_nvram_sha256=sha256(pci_nvram))


def changes(old, new):
    a, b = old['wireless'], new['wireless']
    result = []
    if a['sha256'] != b['sha256'] and version_key(b['version']) > version_key(a['version']):
        result.append('Newer BCM6715 wireless firmware version')
    elif a['version'] == b['version'] and a['sha256'] != b['sha256']:
        result.append('Wireless firmware binary changed without version increment')
    if old['pcie_nvram_sha256'] != new['pcie_nvram_sha256']:
        result.append('PCIe radio NVRAM changed')
    return result


def create_issue(old, new, reasons):
    repo = os.environ['GITHUB_REPOSITORY']
    a, b = old['wireless'], new['wireless']
    title = f"RAX50v2 V{new['netgear_version']}: BCM6715 {b['version']} update"
    # Include closed issues and paginate to avoid duplicate reports on retries.
    pages = json.loads(run('gh', 'api', '--paginate', '--slurp',
                           f'repos/{repo}/issues?state=all&per_page=100', capture=True))
    if any(i.get('title') == title and 'pull_request' not in i for p in pages for i in p):
        print(f'Issue already exists: {title}')
        return
    rows = [('Netgear version', old['netgear_version'], new['netgear_version'])]
    for key in ('version', 'fwid', 'revision', 'build_date', 'size', 'sha256'):
        rows.append((key, a.get(key), b.get(key)))
    rows.append(('PCIe NVRAM SHA-256', old['pcie_nvram_sha256'], new['pcie_nvram_sha256']))
    body = '\n'.join(['Automatically detected in the official Netgear firmware.', '',
                      *['- ' + reason for reason in reasons], '',
                      '| Component | Previous | New |', '|---|---|---|',
                      *[f'| {k} | `{v1}` | `{v2}` |' for k, v1, v2 in rows], '',
                      f"Download: {new['download_url']}", '',
                      'Compatibility with the OpenWrt driver has not been tested.'])
    run('gh', 'issue', 'create', '--repo', repo, '--title', title, '--body', body)


def save_state(state):
    state = dict(state, checked_at=datetime.now(timezone.utc).isoformat())
    tmp = STATE.with_suffix('.json.tmp')
    tmp.write_text(json.dumps(state, indent=2, sort_keys=True) + '\n', encoding='utf-8')
    tmp.replace(STATE)
    run('git', 'add', str(STATE.relative_to(ROOT)))
    run('git', '-c', 'user.name=github-actions[bot]', '-c',
        'user.email=41898282+github-actions[bot]@users.noreply.github.com',
        'commit', '-m', f"Track Netgear firmware V{state['last_inspected']['netgear_version']}",
        '--', str(STATE.relative_to(ROOT)))
    run('git', 'push', 'origin', 'HEAD')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dry-run', action='store_true', help='Inspect only; no issue or Git changes')
    parser.add_argument('--version', type=version_key, help='Use an explicit Netgear release')
    parser.add_argument('--force', action='store_true', help='Reinspect even a cached or baseline release')
    args = parser.parse_args()
    baseline = repository_baseline()
    supported = baseline['netgear_version']
    print(f'Repository baseline: Netgear V{supported} (from {BASELINE_SOURCE.name})', flush=True)
    latest = '.'.join(map(str, args.version)) if args.version else discover_latest()
    state = load_state(baseline)
    last = state.get('last_inspected')
    if version_key(latest) < version_key(supported):
        print(f'No newer Netgear release: V{latest} (supported V{supported})')
        return
    if latest == supported:
        if args.force:
            current = inspect_release(latest)
            validate_baseline(baseline, current)
            print(json.dumps(current, indent=2))
            print('Baseline verified against both repository hashes')
        else:
            print(f'No newer Netgear release: V{latest} (supported V{supported})')
        return
    if last and version_key(latest) < version_key(last['netgear_version']) and not args.dry_run:
        print(f'V{latest} is older than the cached release; refusing to move state backwards')
        return
    if last and latest == last['netgear_version'] and not args.force:
        print(f'Already inspected Netgear V{latest} for this repository baseline')
        return

    new = inspect_release(latest)
    print(json.dumps(new, indent=2))
    wireless_changed = baseline['wireless']['sha256'] != new['wireless']['sha256']
    nvram_changed = baseline['pcie_nvram_sha256'] != new['pcie_nvram_sha256']
    old = state.get('baseline_metadata')
    reasons = []
    if wireless_changed or nvram_changed:
        # Only retrieve the historical release if hashes differ and the issue
        # requires a verified old version or other baseline metadata.
        if old is None:
            old = inspect_release(supported)
        validate_baseline(baseline, old)
        reasons = changes(old, new)
        if wireless_changed and version_key(new['wireless']['version']) < version_key(old['wireless']['version']):
            print('Wireless firmware version decreased; not reporting it as a newer version')
    print('; '.join(reasons) if reasons else 'No reportable wireless update')
    if args.dry_run:
        return
    if reasons:
        create_issue(old, new, reasons)
    new_state = dict(schema=STATE_SCHEMA, repository_baseline=baseline,
                     baseline_metadata=old, last_inspected=new)
    # A forced recheck must not produce an unnecessary daily commit.
    if all(state.get(k) == v for k, v in new_state.items()):
        print('Cache is already current')
        return
    save_state(new_state)


if __name__ == '__main__':
    try:
        main()
    except Exception as exc:
        print(f'Firmware monitor failed: {exc}', file=sys.stderr)
        sys.exit(1)
