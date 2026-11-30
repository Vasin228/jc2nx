#!/usr/bin/env python3
"""Generate official ReXGlue vtable/leaf function supplements for Just Cause 2.

Scans decrypted XEX2 images (default.xex and PathEngine.dll) for .rdata code
pointers outside .pdata that were missed by static CFG discovery, invokes the
official ReXGlue codegen in a temporary staging directory, and emits
`generated/<module>/jc2_vtable_supplement.cpp` registering all newly discovered
functions without regenerating or invalidating existing guest objects.
"""

from __future__ import annotations

import argparse
import bisect
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

RETAIL_XEX_KEY_HEX = '20B185A59D28FDC340583FBB0896BF91'
DEFAULT_HINTS = (
    0x82CBAA48,
    0x82AFEAC4,
    0x82B06BD8,
    0x828DC778,
    0x82B06CF0,
)


def decrypt_and_expand_xex(xex_path: Path) -> bytearray:
    data = xex_path.read_bytes()
    magic, _, pe_off, _, sec_off, hdr_cnt = struct.unpack('>4sIIIII', data[:24])
    if magic != b'XEX2':
        raise RuntimeError(f'{xex_path} is not an XEX2 file')

    file_fmt_off = None
    for i in range(hdr_cnt):
        key, val = struct.unpack('>II', data[24 + i * 8 : 32 + i * 8])
        if key == 0x000003FF:
            file_fmt_off = val
            break
    if file_fmt_off is None:
        raise RuntimeError(f'{xex_path}: FileFormatInfo header missing')

    enc_key = data[sec_off + 0x150 : sec_off + 0x160]
    sess_key = subprocess.check_output(
        ['openssl', 'enc', '-aes-128-cbc', '-d', '-nopad', '-K', RETAIL_XEX_KEY_HEX, '-iv', '00' * 16],
        input=enc_key,
    )

    fmt_size, enc_type, comp_type = struct.unpack('>IHH', data[file_fmt_off : file_fmt_off + 8])
    if enc_type != 1 or comp_type != 1:
        raise RuntimeError(f'{xex_path}: unsupported encryption/compression ({enc_type}/{comp_type})')

    blocks = [
        struct.unpack('>II', data[off : off + 8])
        for off in range(file_fmt_off + 8, file_fmt_off + fmt_size, 8)
    ]
    payload = subprocess.check_output(
        ['openssl', 'enc', '-aes-128-cbc', '-d', '-nopad', '-K', sess_key.hex(), '-iv', '00' * 16],
        input=data[pe_off:],
    )

    out = bytearray()
    pos = 0
    for data_sz, zero_sz in blocks:
        out.extend(payload[pos : pos + data_sz])
        out.extend(b'\x00' * zero_sz)
        pos += data_sz
    if out[:2] != b'MZ':
        raise RuntimeError(f'{xex_path}: decrypted image is not MZ/PE')
    return out


def find_missing_rdata_funcs(pe: bytearray, known_addrs: set[int]) -> list[int]:
    pe_hdr = struct.unpack('<I', pe[0x3C:0x40])[0]
    num_sec = struct.unpack('<H', pe[pe_hdr + 6 : pe_hdr + 8])[0]
    opt_sz = struct.unpack('<H', pe[pe_hdr + 20 : pe_hdr + 22])[0]
    img_base = struct.unpack('<I', pe[pe_hdr + 24 + 28 : pe_hdr + 24 + 32])[0]
    sec_tbl = pe_hdr + 24 + opt_sz

    secs: dict[str, tuple[int, int]] = {}
    for i in range(num_sec):
        s = pe[sec_tbl + i * 40 : sec_tbl + (i + 1) * 40]
        name = s[:8].rstrip(b'\x00').decode('latin1')
        vsize, vaddr = struct.unpack('<II', s[8:16])
        secs[name] = (vaddr, vsize)

    text_off, text_sz = secs['.text']
    rdata_off, rdata_sz = secs['.rdata']
    pdata_off, pdata_sz = secs['.pdata']

    pdata_ranges: list[tuple[int, int]] = []
    for off in range(pdata_off, pdata_off + pdata_sz, 8):
        begin_va, info = struct.unpack('>II', pe[off : off + 8])
        if begin_va:
            words = (info >> 8) & 0x3FFFFF
            pdata_ranges.append((begin_va, begin_va + words * 4))
    pdata_ranges.sort()
    pdata_starts = [r[0] for r in pdata_ranges]

    def in_pdata(va: int) -> bool:
        i = bisect.bisect_right(pdata_starts, va) - 1
        return i >= 0 and pdata_ranges[i][0] <= va < pdata_ranges[i][1]

    text_lo = img_base + text_off
    text_hi = text_lo + text_sz
    missing: set[int] = set()
    for off in range(rdata_off, rdata_off + rdata_sz - 3, 4):
        val = struct.unpack('>I', pe[off : off + 4])[0]
        if text_lo <= val < text_hi and (val & 3) == 0 and val not in known_addrs and not in_pdata(val):
            missing.add(val)
    return sorted(missing)


def load_known_addrs(gen_dir: Path) -> set[int]:
    addrs: set[int] = set()
    for fname in ('jc2_init.cpp', 'jc2_register.cpp'):
        p = gen_dir / fname
        if p.exists():
            txt = p.read_text(encoding='utf-8', errors='ignore')
            addrs.update(int(m.group(1), 16) for m in re.finditer(r'0x([0-9a-fA-F]+)', txt))
    return addrs


def extract_new_functions(regen_dir: Path, existing_addrs: set[int]) -> list[tuple[int, str, str]]:
    func_map: dict[int, str] = {}
    for fname in ('jc2_init.cpp', 'jc2_register.cpp'):
        p = regen_dir / fname
        if not p.exists():
            continue
        txt = p.read_text(encoding='utf-8', errors='ignore')
        for m in re.finditer(r'(?:SetFunction\(\s*|\{\s*)0x([0-9a-fA-F]+)\s*,\s*([A-Za-z_][A-Za-z0-9_]*)', txt):
            addr = int(m.group(1), 16)
            name = m.group(2)
            if addr not in existing_addrs:
                func_map[addr] = name

    needed_names = {name: addr for addr, name in func_map.items()}
    extracted: list[tuple[int, str, str]] = []
    seen_names: set[str] = set()

    for cpp in sorted(regen_dir.glob('jc2_recomp.*.cpp'), key=lambda p: int(p.stem.split('.')[-1])):
        txt = cpp.read_text(encoding='utf-8', errors='ignore')
        pos = 0
        for m in re.finditer(r'DEFINE_REX_FUNC\(([A-Za-z_][A-Za-z0-9_]*)\)\s*\{', txt):
            name = m.group(1)
            if name not in needed_names or name in seen_names:
                continue
            start = m.start()
            depth = 0
            end = m.end() - 1
            n = len(txt)
            while end < n:
                ch = txt[end]
                if ch == '{':
                    depth += 1
                elif ch == '}':
                    depth -= 1
                    if depth == 0:
                        end += 1
                        break
                end += 1
            seen_names.add(name)
            extracted.append((needed_names[name], name, txt[start:end]))

    missing_bodies = sorted(name for name in needed_names if name not in seen_names)
    if missing_bodies:
        raise RuntimeError(f'Failed to extract {len(missing_bodies)} function bodies: {missing_bodies[:10]}')

    extracted.sort(key=lambda item: item[0])
    return extracted


def apply_pathengine_prefixes(gen_pe: Path, body: str) -> str:
    funcs_h = (gen_pe / 'jc2_funcs.h').read_text(encoding='utf-8', errors='ignore')
    prefixed = set(re.findall(r'DECLARE_REX_FUNC\(pe_([A-Za-z0-9_]+)\)', funcs_h))
    if not prefixed:
        return body
    for sym in sorted(prefixed, key=len, reverse=True):
        body = re.sub(rf'\b{re.escape(sym)}\s*\(', f'pe_{sym}(', body)
    return body


def emit_supplement_cpp(
    out_path: Path,
    fn_name: str,
    extracted: list[tuple[int, str, str]],
    pe_funcs_dir: Path | None = None,
) -> None:
    lines = [
        '// Auto-generated by tools/gen_vtable_supplement.py — DO NOT COMMIT',
        '#include "jc2_init.h"',
        '#include <rex/system/function_dispatcher.h>',
        '',
    ]
    for _, name, _ in extracted:
        lines.append(f'DECLARE_REX_FUNC({name});')
    lines.append('')
    for _, _, body in extracted:
        if pe_funcs_dir is not None:
            body = apply_pathengine_prefixes(pe_funcs_dir, body)
        lines.append(body)
        lines.append('')
    lines.extend([
        f'extern "C" uint32_t {fn_name}(rex::runtime::FunctionDispatcher* fd) {{',
        '  if (!fd) return 0;',
        '  uint32_t registered = 0;',
    ])
    for addr, name, _ in extracted:
        lines.append(f'  if (fd->SetFunction(0x{addr:08X}u, {name})) ++registered;')
    lines.extend([
        '  return registered;',
        '}',
        '',
    ])
    out_path.write_text('\n'.join(lines), encoding='utf-8')


def run_codegen(rexglue: str, manifest_path: Path, label: str) -> None:
    print(f'[vtable] Running rexgluerd codegen for {label}...', flush=True)
    res = subprocess.run([rexglue, 'codegen', str(manifest_path)], text=True, capture_output=True)
    if res.returncode != 0:
        print(res.stdout, file=sys.stderr)
        print(res.stderr, file=sys.stderr)
        raise RuntimeError(f'rexgluerd codegen failed for {label} (exit {res.returncode})')
    print(f'[vtable] {label} codegen completed cleanly', flush=True)


def main() -> int:
    root = Path(__file__).resolve().parents[1]
    default_xex_dir = root.parent / 'jc2-recon' / 'dump360'

    ap = argparse.ArgumentParser()
    ap.add_argument('--xex-dir', type=Path, default=Path(os.environ.get('JC2_XEX_DIR', str(default_xex_dir))))
    ap.add_argument('--rexglue', default=os.environ.get('REXGLUE_BIN', 'rexgluerd'))
    args = ap.parse_args()

    default_xex = args.xex_dir / 'default.xex'
    pathengine_dll = args.xex_dir / 'PathEngine.dll'
    if not pathengine_dll.exists():
        pathengine_dll = args.xex_dir / 'pathengine.dll'
    if not default_xex.exists() or not pathengine_dll.exists():
        print(f'ERROR: missing XEX inputs in {args.xex_dir}', file=sys.stderr)
        return 1

    gen_def = root / 'generated' / 'default'
    gen_pe = root / 'generated' / 'pathengine'
    existing_def = load_known_addrs(gen_def)
    existing_pe = load_known_addrs(gen_pe)

    missing_def = find_missing_rdata_funcs(decrypt_and_expand_xex(default_xex), existing_def)
    missing_pe = find_missing_rdata_funcs(decrypt_and_expand_xex(pathengine_dll), existing_pe)
    print(f'[vtable] Discovered missing .rdata functions: default={len(missing_def)}, pathengine={len(missing_pe)}', flush=True)

    stage = Path('/tmp/jc2_vtable_regen')
    if stage.exists():
        shutil.rmtree(stage)

    try:
        # 1. Default.xex supplement
        def_stage = stage / 'default'
        def_out = def_stage / 'out'
        def_out.mkdir(parents=True, exist_ok=True)
        def_hints = sorted(set(DEFAULT_HINTS) | set(missing_def))
        def_manifest = [
            '[project]',
            'name = "jc2"',
            'sdk_version = "0.10.0"',
            f'game_root = "{args.xex_dir}"',
            '',
            '[entrypoint]',
            f'file_path = "{default_xex}"',
            f'out_directory_path = "{def_out}"',
            'includes = []',
            '',
        ]
        for addr in def_hints:
            def_manifest.append(f'[entrypoint.functions."0x{addr:08X}"]')
        (def_stage / 'manifest.toml').write_text('\n'.join(def_manifest) + '\n', encoding='utf-8')
        run_codegen(args.rexglue, def_stage / 'manifest.toml', 'default.xex')
        extracted_def = extract_new_functions(def_out, existing_def)
        emit_supplement_cpp(gen_def / 'jc2_vtable_supplement.cpp', 'Jc2RegisterDefaultVtableSupplement', extracted_def)
        print(f'[vtable] Emitted {gen_def / "jc2_vtable_supplement.cpp"} ({len(extracted_def)} functions)', flush=True)

        # 2. PathEngine.dll supplement
        pe_stage = stage / 'pathengine'
        pe_out = pe_stage / 'out'
        pe_out.mkdir(parents=True, exist_ok=True)
        pe_manifest = [
            '[project]',
            'name = "jc2"',
            'sdk_version = "0.10.0"',
            f'game_root = "{args.xex_dir}"',
            '',
            '[entrypoint]',
            f'file_path = "{pathengine_dll}"',
            f'out_directory_path = "{pe_out}"',
            'includes = []',
            '',
        ]
        for addr in missing_pe:
            pe_manifest.append(f'[entrypoint.functions."0x{addr:08X}"]')
        (pe_stage / 'manifest.toml').write_text('\n'.join(pe_manifest) + '\n', encoding='utf-8')
        run_codegen(args.rexglue, pe_stage / 'manifest.toml', 'PathEngine.dll')
        extracted_pe = extract_new_functions(pe_out, existing_pe)
        emit_supplement_cpp(
            gen_pe / 'jc2_vtable_supplement.cpp',
            'Jc2RegisterPathEngineVtableSupplement',
            extracted_pe,
            pe_funcs_dir=gen_pe,
        )
        print(f'[vtable] Emitted {gen_pe / "jc2_vtable_supplement.cpp"} ({len(extracted_pe)} functions)', flush=True)
    finally:
        if stage.exists():
            shutil.rmtree(stage, ignore_errors=True)

    return 0


if __name__ == '__main__':
    raise SystemExit(main())
