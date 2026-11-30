#!/usr/bin/env python3
"""Deploy jc2.nro and jc2.toml to Nintendo Switch via sys-autopilot-plus REST or DBI FTP."""

import argparse
import ftplib
import hashlib
import json
import os
import sys
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NRO_PATH = ROOT / 'build/app-switch/jc2.nro'
TOML_PATH = ROOT / 'jc2.toml'


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while chunk := f.read(65536):
            h.update(chunk)
    return h.hexdigest()


def upload_autopilot(ip: str, port: int, local_sha: str, size_bytes: int):
    base = f'http://{ip}:{port}'
    for local_path, remote_path in ((TOML_PATH, '/switch/jc2/jc2.toml'), (NRO_PATH, '/switch/jc2/jc2.nro')):
        if not local_path.exists():
            continue
        data = local_path.read_bytes()
        req = urllib.request.Request(
            f'{base}/files?path={remote_path}',
            data=data,
            method='PUT',
            headers={'Content-Type': 'application/octet-stream'},
        )
        t0 = time.time()
        with urllib.request.urlopen(req, timeout=180) as resp:
            body = resp.read().decode('utf-8', 'replace').strip()
        dt = max(0.01, time.time() - t0)
        print(f'{local_path.name} -> {remote_path}: {body} ({dt:.2f}s, 100% Transfer complete)')

    with urllib.request.urlopen(f'{base}/files/hash?path=/switch/jc2/jc2.nro', timeout=30) as resp:
        info = json.loads(resp.read().decode('utf-8'))
    remote_sha = info.get('hash', '')
    if remote_sha.lower() != local_sha.lower() or info.get('size') != size_bytes:
        print(f'ERROR: Verification mismatch! local={local_sha} remote={info}', file=sys.stderr)
        sys.exit(3)
    print(f'Verified SHA256={remote_sha.upper()} size={size_bytes} (100% match)')


def upload_ftp(ip: str, port: int, local_sha: str, size_bytes: int):
    ftp = ftplib.FTP()
    ftp.connect(ip, port, timeout=5)
    ftp.login()
    print(f'Connected to DBI FTP at {ip}:{port}')

    for folder in ('/switch', '/switch/jc2', '/switch/jc2/game', '/switch/jc2/user', '/switch/jc2/cache'):
        try:
            ftp.mkd(folder)
        except Exception:
            pass
    ftp.cwd('/switch/jc2')

    if TOML_PATH.exists():
        with open(TOML_PATH, 'rb') as f:
            ftp.storbinary('STOR jc2.toml', f)
        print('Uploaded jc2.toml - Transfer complete: 100%')

    t0 = time.time()
    with open(NRO_PATH, 'rb') as f:
        ftp.storbinary('STOR jc2.nro', f, blocksize=1024 * 1024)
    dt = max(0.01, time.time() - t0)
    print(f'Uploaded jc2.nro in {dt:.2f}s ({(size_bytes / dt) / (1024 * 1024):.2f} MB/s) - Transfer complete: 100%')

    hasher = hashlib.sha256()
    ftp.retrbinary('RETR jc2.nro', hasher.update, blocksize=1024 * 1024)
    remote_sha = hasher.hexdigest()
    ftp.quit()

    if remote_sha.lower() != local_sha.lower():
        print(f'ERROR: SHA256 mismatch! local={local_sha} remote={remote_sha}', file=sys.stderr)
        sys.exit(3)
    print(f'Verified readback SHA256={remote_sha.upper()} (100% match)')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--ip', default=os.environ.get('SWITCH_IP', '').strip(), help='Switch LAN IP (or set SWITCH_IP)')
    ap.add_argument('--mode', choices=('autopilot', 'ftp'), default='autopilot')
    ap.add_argument('--port', type=int, default=0)
    args = ap.parse_args()

    if not args.ip:
        print('ERROR: Switch IP required via --ip <address> or SWITCH_IP env var.', file=sys.stderr)
        sys.exit(1)

    if not NRO_PATH.exists():
        print(f'ERROR: Missing binary {NRO_PATH}', file=sys.stderr)
        sys.exit(1)

    local_sha = sha256_file(NRO_PATH)
    size_bytes = NRO_PATH.stat().st_size
    print(f'Local jc2.nro: {size_bytes:,} bytes | SHA256={local_sha.upper()}')

    if args.mode == 'autopilot':
        upload_autopilot(args.ip, args.port or 4150, local_sha, size_bytes)
    else:
        upload_ftp(args.ip, args.port or 5000, local_sha, size_bytes)


if __name__ == '__main__':
    main()
