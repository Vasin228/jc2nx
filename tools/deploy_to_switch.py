#!/usr/bin/env python3
"""Deploy jc2.nro, shaders, config, and optional game assets via sys-autopilot-plus or DBI FTP."""

import argparse
import ftplib
import hashlib
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NRO_PATH = ROOT / 'build/app-switch/jc2.nro'
TOML_PATH = ROOT / 'jc2.toml'
DKSH_PATH = ROOT / 'build/renut-switch/deko3d_shaders_f0.bin'


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while chunk := f.read(1048576):
            h.update(chunk)
    return h.hexdigest()


def curl_upload(local_path: Path, base: str, remote_path: str, timeout_s: int = 600):
    encoded = urllib.parse.quote(remote_path, safe='/')
    url = f'{base}/files?path={encoded}'
    t0 = time.time()
    res = subprocess.run(
        ['curl', '-sS', '--fail-with-body', '-H', 'Expect:', '--max-time', str(timeout_s), '-T', str(local_path), url],
        capture_output=True,
        text=True,
    )
    dt = max(0.01, time.time() - t0)
    if res.returncode != 0:
        print(f'ERROR uploading {local_path} -> {remote_path}: {res.stderr or res.stdout}', file=sys.stderr)
        sys.exit(2)
    mb_s = (local_path.stat().st_size / dt) / (1024 * 1024)
    print(f'{local_path.name} -> {remote_path}: {res.stdout.strip()} ({dt:.2f}s, {mb_s:.2f} MB/s, 100% Transfer complete)', flush=True)


def verify_remote_hash(base: str, remote_path: str, local_path: Path):
    local_sha = sha256_file(local_path)
    size_bytes = local_path.stat().st_size
    encoded = urllib.parse.quote(remote_path, safe='/')
    with urllib.request.urlopen(f'{base}/files/hash?path={encoded}', timeout=60) as resp:
        info = json.loads(resp.read().decode('utf-8'))
    remote_sha = info.get('hash', '')
    if remote_sha.lower() != local_sha.lower() or info.get('size') != size_bytes:
        print(f'ERROR: Verification mismatch on {remote_path}! local={local_sha} ({size_bytes}) remote={info}', file=sys.stderr)
        sys.exit(3)
    print(f'Verified {remote_path}: SHA256={remote_sha.upper()} size={size_bytes} (100% match)', flush=True)


def list_remote_dir(base: str, remote_dir: str) -> dict[str, int]:
    encoded = urllib.parse.quote(remote_dir, safe='/')
    try:
        with urllib.request.urlopen(f'{base}/files?path={encoded}', timeout=15) as resp:
            info = json.loads(resp.read().decode('utf-8'))
        return {e['name']: int(e.get('size', -1)) for e in info.get('entries', []) if e.get('type') == 'file'}
    except urllib.error.HTTPError:
        return {}


def upload_autopilot(ip: str, port: int, game_data: Path | None, assets_only: bool = False, force_shaders: bool = False):
    base = f'http://{ip}:{port}'
    if not assets_only:
        targets: list[tuple[Path, str, bool]] = []
        if TOML_PATH.exists():
            targets.append((TOML_PATH, '/switch/jc2/jc2.toml', False))
        if DKSH_PATH.exists():
            targets.append((DKSH_PATH, '/switch/jc2/deko3d_shaders_f0.bin', True))
        targets.append((NRO_PATH, '/switch/jc2/jc2.nro', True))

        for local_path, remote_path, check_hash in targets:
            if check_hash:
                existing = list_remote_dir(base, str(Path(remote_path).parent).replace('\\', '/'))
                remote_size = existing.get(local_path.name, -1)
                local_size = local_path.stat().st_size
                if remote_path.endswith('deko3d_shaders_f0.bin') and not force_shaders and remote_size >= local_size:
                    print(f'Preserving warm {remote_path} (remote={remote_size} >= local={local_size})', flush=True)
                    continue
                if remote_size == local_size:
                    encoded = urllib.parse.quote(remote_path, safe='/')
                    with urllib.request.urlopen(f'{base}/files/hash?path={encoded}', timeout=60) as resp:
                        info = json.loads(resp.read().decode('utf-8'))
                    if info.get('hash', '').lower() == sha256_file(local_path).lower():
                        print(f'Unchanged {remote_path} (SHA256 match, skipped upload)', flush=True)
                        continue
            curl_upload(local_path, base, remote_path, timeout_s=600)
            if check_hash:
                verify_remote_hash(base, remote_path, local_path)

    if game_data:
        for subdir in ('archives_xenon', 'sound'):
            src_dir = game_data / subdir
            if not src_dir.exists():
                continue
            for file_path in sorted(p for p in src_dir.rglob('*') if p.is_file()):
                rel = file_path.relative_to(game_data).as_posix()
                remote_file = f'/switch/jc2/game/{rel}'
                remote_parent = f'/switch/jc2/game/{Path(rel).parent.as_posix()}'
                existing = list_remote_dir(base, remote_parent)
                if existing.get(file_path.name) == file_path.stat().st_size:
                    print(f'Skip existing {remote_file} ({file_path.stat().st_size:,} bytes)', flush=True)
                    continue
                curl_upload(file_path, base, remote_file, timeout_s=900)


def upload_ftp(ip: str, port: int):
    local_sha = sha256_file(NRO_PATH)
    size_bytes = NRO_PATH.stat().st_size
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

    for p in (TOML_PATH, DKSH_PATH, NRO_PATH):
        if not p.exists():
            continue
        t0 = time.time()
        with open(p, 'rb') as f:
            ftp.storbinary(f'STOR {p.name}', f, blocksize=1024 * 1024)
        dt = max(0.01, time.time() - t0)
        print(f'Uploaded {p.name} in {dt:.2f}s - Transfer complete: 100%')

    hasher = hashlib.sha256()
    ftp.retrbinary('RETR jc2.nro', hasher.update, blocksize=1024 * 1024)
    remote_sha = hasher.hexdigest()
    ftp.quit()

    if remote_sha.lower() != local_sha.lower():
        print(f'ERROR: SHA256 mismatch! local={local_sha} remote={remote_sha}', file=sys.stderr)
        sys.exit(3)
    print(f'Verified readback SHA256={remote_sha.upper()} size={size_bytes} (100% match)')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--ip', default=os.environ.get('SWITCH_IP', '').strip(), help='Switch LAN IP (or set SWITCH_IP)')
    ap.add_argument('--mode', choices=('autopilot', 'ftp'), default='autopilot')
    ap.add_argument('--port', type=int, default=0)
    ap.add_argument('--game-data', type=Path, default=None, help='Optional JC2 game directory to sync archives_xenon/ + sound/')
    ap.add_argument('--assets-only', action='store_true', help='Only sync --game-data assets without uploading NRO')
    ap.add_argument('--force-shaders', action='store_true', help='Overwrite Switch deko3d_shaders_f0.bin even if remote is larger')
    args = ap.parse_args()

    if not args.ip:
        print('ERROR: Switch IP required via --ip <address> or SWITCH_IP env var.', file=sys.stderr)
        sys.exit(1)

    if not args.assets_only:
        if not NRO_PATH.exists():
            print(f'ERROR: Missing binary {NRO_PATH}', file=sys.stderr)
            sys.exit(1)
        local_sha = sha256_file(NRO_PATH)
        size_bytes = NRO_PATH.stat().st_size
        print(f'Local jc2.nro: {size_bytes:,} bytes | SHA256={local_sha.upper()}', flush=True)

    if args.mode == 'autopilot':
        upload_autopilot(args.ip, args.port or 4150, args.game_data, args.assets_only, args.force_shaders)
    else:
        upload_ftp(args.ip, args.port or 5000)


if __name__ == '__main__':
    main()
