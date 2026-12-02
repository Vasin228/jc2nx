#!/usr/bin/env python3
"""Offline-precompile Just Cause 2 Deko3D shader variants into BDKC v1 cache.

Computes exact FNV-1a 64 variant keys matching plume_deko3d::loadVariant() for:
  - All 651 pixel shaders across alpha_func (903 in {0, 5, 7, 8}) x early_z (909 in {0, 1})
  - All 156 vertex shaders across tess (904 in {0, 1}) x output masks (905)
Reuses any matching entries from existing BDKC caches (--merge) and compiles all
missing variants in parallel via uam-host.
"""

from collections import Counter
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
import argparse
import hashlib
import os
import re
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_GLSL_DIR = ROOT / 'build/shaders/deko/glsl'
DEFAULT_LIST = ROOT / 'build/switch_warm/pipeline_list.bin'
DEFAULT_OUT = ROOT / 'build/renut-switch/deko3d_shaders_f0.bin'
DEFAULT_MERGE = [
    ROOT / 'build/renut-switch/deko3d_shaders_f0.bin',
    ROOT / 'build/switch_warm/deko3d_shaders_f0.bin',
]
DEFAULT_UAM = Path(
    os.environ.get('UAM_HOST_BIN', '').strip()
    or str(ROOT.parent / 'timeshift-nx/build/uam-host/uam')
)

BDKC_TAG = b'uam110-sw8-bnx4\0'
DEFINE_RE = re.compile(r'#define SPIRV_CROSS_CONSTANT_ID_(\d+) (\S+)')
LOC_IN_RE = re.compile(r'^layout\(location = (\d+)\) in ', re.M)
LOC_OUT_RE = re.compile(r'^layout\(location = (\d+)\) out ', re.M)


def fnv1a64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def c_strtoul(text: str) -> int:
    m = re.match(r'\s*(0[xX][0-9a-fA-F]+|0[0-7]*|[1-9][0-9]*)', text)
    if not m:
        return 0
    return int(m.group(1), 0) & 0xFFFFFFFF


def parse_spec_defaults(glsl: str) -> list[tuple[int, int]]:
    return sorted({int(m.group(1)): c_strtoul(m.group(2)) for m in DEFINE_RE.finditer(glsl)}.items())


def location_mask(glsl: str, regex: re.Pattern[str]) -> int:
    mask = 0
    for m in regex.finditer(glsl):
        loc = int(m.group(1))
        if loc < 32:
            mask |= 1 << loc
    return mask


def make_variant_bytes(glsl: str, defaults: list[tuple[int, int]], spec: dict[int, int]) -> bytes:
    defines = ''
    for cid, default_val in defaults:
        if cid in spec and spec[cid] != default_val:
            defines += f'#define SPIRV_CROSS_CONSTANT_ID_{cid} {spec[cid]}u\n'
    if not defines:
        return glsl.encode('utf-8')
    nl = glsl.find('\n')
    if nl < 0:
        return glsl.encode('utf-8')
    return (glsl[:nl + 1] + defines + glsl[nl + 1:]).encode('utf-8')


def read_bdkc(path: Path) -> dict[int, bytes]:
    entries: dict[int, bytes] = {}
    if not path.is_file():
        return entries
    data = path.read_bytes()
    if len(data) < 24 or data[:4] != b'BDKC' or data[8:24] != BDKC_TAG:
        print(f'WARN: skipping incompatible cache {path}', file=sys.stderr)
        return entries
    at = 24
    while at + 16 <= len(data):
        key, size = struct.unpack_from('<QI', data, at)
        if size < 64 or at + 12 + size > len(data) or data[at + 12:at + 16] != b'DKSH':
            print(f'WARN: truncated record at {at} in {path}, keeping {len(entries)} entries', file=sys.stderr)
            break
        entries[key] = data[at + 12:at + 12 + size]
        at += 12 + size
    return entries


def read_pipeline_list_vs_masks(list_path: Path, ps_ins: dict[str, int]) -> dict[str, set[int]]:
    vs_masks: dict[str, set[int]] = {}
    if not list_path.is_file():
        return vs_masks
    data = list_path.read_bytes()
    if len(data) < 16:
        return vs_masks
    magic, version, key_size, _streams = struct.unpack_from('<4sIII', data, 0)
    if magic != b'RNPL' or version not in (3, 4):
        print(f'WARN: ignoring unrecognized pipeline list {list_path}', file=sys.stderr)
        return vs_masks
    at = 16
    while at + 4 <= len(data):
        (size,) = struct.unpack_from('<I', data, at)
        at += 4
        if at + size > len(data) or size < key_size:
            break
        vs, ps = struct.unpack_from('<QQ', data, at)
        at += size
        vh = f'{vs:016X}'
        ph = f'{ps:016X}'
        vs_masks.setdefault(vh, set()).add(ps_ins.get(ph, 0) if ps else 0)
    return vs_masks


def dksh_scratch_size(dksh: bytes) -> int:
    if len(dksh) < 24 or dksh[:4] != b'DKSH':
        return 0
    prog_off = struct.unpack_from('<I', dksh, 16)[0]
    if prog_off + 24 > len(dksh):
        return 0
    return struct.unpack_from('<I', dksh, prog_off + 20)[0]


def compile_variant(uam_bin: str, key: int, stage: str, src_bytes: bytes) -> tuple[int, bytes | None, str]:
    with tempfile.TemporaryDirectory() as tmp:
        src_path = os.path.join(tmp, 'v.glsl')
        out_path = os.path.join(tmp, 'v.dksh')
        with open(src_path, 'wb') as f:
            f.write(src_bytes)
        res = subprocess.run([uam_bin, '-s', stage, '-o', out_path, src_path], capture_output=True, text=True)
        if res.returncode != 0 or not os.path.isfile(out_path):
            return key, None, (res.stdout + res.stderr).strip()[:300]
        dksh = Path(out_path).read_bytes()
        if len(dksh) < 64 or dksh[:4] != b'DKSH':
            return key, None, 'invalid DKSH output'
        return key, dksh, ''


def main() -> int:
    ap = argparse.ArgumentParser(description='Precompile JC2 Deko3D shader variants into BDKC v1 cache.')
    ap.add_argument('--glsl', type=Path, default=DEFAULT_GLSL_DIR)
    ap.add_argument('--list', type=Path, default=DEFAULT_LIST)
    ap.add_argument('--merge', type=Path, action='append', default=[])
    ap.add_argument('--out', type=Path, default=DEFAULT_OUT)
    ap.add_argument('--uam', type=Path, default=DEFAULT_UAM)
    ap.add_argument('--top-vs-masks', type=int, default=12)
    ap.add_argument('--jobs', type=int, default=max(1, os.cpu_count() or 8))
    ap.add_argument('--dry-run', action='store_true')
    args = ap.parse_args()

    if not args.glsl.is_dir():
        print(f'ERROR: GLSL directory not found: {args.glsl}', file=sys.stderr)
        return 1
    if not args.dry_run and not args.uam.is_file():
        print(f'ERROR: uam binary not found: {args.uam}', file=sys.stderr)
        return 1

    merge_paths = args.merge if args.merge else DEFAULT_MERGE
    cache: dict[int, bytes] = {}
    for mp in merge_paths:
        loaded = read_bdkc(mp)
        if loaded:
            cache.update(loaded)
            print(f'Merged {len(loaded)} entries from {mp}')

    vs_files = sorted(args.glsl.glob('vs_*.glsl'))
    ps_files = sorted(args.glsl.glob('ps_*.glsl'))
    print(f'Loaded shader sources: {len(vs_files)} VS, {len(ps_files)} PS ({len(vs_files) + len(ps_files)} total)')

    variants: dict[int, tuple[str, bytes]] = {}
    ps_ins: dict[str, int] = {}

    for p in ps_files:
        h = p.stem[3:].upper()
        txt = p.read_bytes().decode('utf-8')
        defs = parse_spec_defaults(txt)
        ps_ins[h] = location_mask(txt, LOC_IN_RE)
        for af in (0, 5, 7, 8):
            for ez in (0, 1):
                src = make_variant_bytes(txt, defs, {903: af, 909: ez})
                k = fnv1a64(src)
                if k not in variants:
                    variants[k] = ('frag', src)

    pl_vs_masks = read_pipeline_list_vs_masks(args.list, ps_ins)
    top_masks = {m for m, _ in Counter(ps_ins.values()).most_common(args.top_vs_masks)} | {0}

    for p in vs_files:
        h = p.stem[3:].upper()
        txt = p.read_bytes().decode('utf-8')
        defs = parse_spec_defaults(txt)
        outs = location_mask(txt, LOC_OUT_RE)
        candidate_ins = pl_vs_masks.get(h, set()) | top_masks
        for t904 in (0, 1):
            src_def = make_variant_bytes(txt, defs, {904: t904})
            k_def = fnv1a64(src_def)
            if k_def not in variants:
                variants[k_def] = ('vert', src_def)
            for pin in candidate_ins:
                m = pin & outs
                spec = {904: t904, 905: m if m != outs else 0xFFFFFFFF}
                src = make_variant_bytes(txt, defs, spec)
                k = fnv1a64(src)
                if k not in variants:
                    variants[k] = ('vert', src)

    missing = [(k, st, src) for k, (st, src) in variants.items() if k not in cache]
    reused = len(variants) - len(missing)
    print(f'Target variants: {len(variants)} unique keys (reused={reused}, to_compile={len(missing)})')

    if args.dry_run:
        return 0

    t0 = time.time()
    compiled = 0
    failed = 0
    failures: list[str] = []
    uam_bin = str(args.uam)

    if missing:
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            futs = [pool.submit(compile_variant, uam_bin, k, st, src) for k, st, src in missing]
            for idx, fut in enumerate(as_completed(futs), 1):
                key, dksh, err = fut.result()
                if dksh is not None:
                    cache[key] = dksh
                    compiled += 1
                else:
                    failed += 1
                    if len(failures) < 10:
                        failures.append(f'0x{key:016X}: {err}')
                if idx % 500 == 0 or idx == len(missing):
                    dt = time.time() - t0
                    print(f'Compile progress: {idx}/{len(missing)} (ok={compiled}, fail={failed}, {dt:.1f}s)', flush=True)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    tmp_out = args.out.with_suffix('.bin.tmp')
    max_scratch = 0
    with open(tmp_out, 'wb') as f:
        f.write(struct.pack('<4sI16s', b'BDKC', 1, BDKC_TAG))
        for key in sorted(cache):
            dksh = cache[key]
            max_scratch = max(max_scratch, dksh_scratch_size(dksh))
            f.write(struct.pack('<QI', key, len(dksh)))
            f.write(dksh)
    tmp_out.replace(args.out)

    raw_bytes = args.out.read_bytes()
    sha256 = hashlib.sha256(raw_bytes).hexdigest().upper()
    print(
        f'Wrote {args.out}: {len(cache)} entries (reused={reused}, compiled={compiled}, failed={failed}, '
        f'max_scratch={max_scratch}), {len(raw_bytes)} bytes, SHA256={sha256}'
    )
    if failures:
        print('First compile failures:', file=sys.stderr)
        for line in failures:
            print(f'  {line}', file=sys.stderr)
    return 0 if failed == 0 else 2


if __name__ == '__main__':
    raise SystemExit(main())
