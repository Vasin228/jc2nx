#!/usr/bin/env python3
"""Apply proven sa2-nx ARM64 guest-codegen optimization passes to jc2-nx generated trees."""

from pathlib import Path
import os
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SA2_TOOLS = Path(
    os.environ.get('SA2_TOOLS_DIR', '').strip()
    or str(ROOT.parent / 'timeshift-nx/upstream/sa2-nx/tools')
)
GEN_DEFAULT = ROOT / 'generated/default'
GEN_PE = ROOT / 'generated/pathengine'
HOOKED_LIST = ROOT / 'build/jc2_hooked_symbols.txt'


def strip_cpp_comments(text: str) -> str:
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    text = re.sub(r'//[^\n]*', ' ', text)
    return re.sub(r'__imp__sub_[0-9A-Fa-f]{8}', ' ', text)


def collect_hooked_symbols() -> list[str]:
    names: set[str] = set()
    scan_paths: list[Path] = []
    for folder in (ROOT / 'adapter', ROOT / 'src'):
        if folder.is_dir():
            scan_paths.extend(sorted(folder.rglob('*.cpp')))
            scan_paths.extend(sorted(folder.rglob('*.h')))
    build_script = ROOT / 'tools/build_switch_app.py'
    if build_script.is_file():
        scan_paths.append(build_script)

    for p in scan_paths:
        raw = p.read_text(encoding='utf-8', errors='ignore')
        if p.suffix in ('.cpp', '.h'):
            for m in re.findall(r'REX_EXTERN\((sub_[0-9A-Fa-f]{8})\)', raw):
                names.add('sub_' + m[4:].upper())
            cleaned = strip_cpp_comments(raw)
        else:
            cleaned = raw
        for m in re.findall(r'(?<![0-9A-Fa-f])(82[0-9A-Fa-f]{6}|88[0-9A-Fa-f]{6})(?![0-9A-Fa-f])', cleaned):
            names.add('sub_' + m.upper())

    return sorted(names)


def run_pass(script_name: str, *args: str) -> None:
    script = SA2_TOOLS / script_name
    if not script.is_file():
        raise FileNotFoundError(f'Missing pass script: {script}')
    print(f'>>> {script_name} {" ".join(args)}', flush=True)
    res = subprocess.run([sys.executable, str(script), *args], cwd=str(SA2_TOOLS.parent))
    if res.returncode != 0:
        sys.exit(f'ERROR: {script_name} exited with code {res.returncode}')


def main() -> int:
    if not SA2_TOOLS.is_dir():
        print(f'ERROR: SA2_TOOLS_DIR not found: {SA2_TOOLS}', file=sys.stderr)
        return 1

    hooked = collect_hooked_symbols()
    HOOKED_LIST.parent.mkdir(parents=True, exist_ok=True)
    HOOKED_LIST.write_text('\n'.join(hooked) + '\n', encoding='utf-8', newline='\n')
    print(f'Wrote {len(hooked)} hooked symbols to {HOOKED_LIST}', flush=True)
    if len(hooked) < 55:
        print(f'ERROR: expected >= 55 hooked symbols, found only {len(hooked)}', file=sys.stderr)
        return 1

    trees = [t for t in (GEN_DEFAULT, GEN_PE) if t.is_dir()]
    pchs = [str(t / 'jc2_pch.h') for t in trees]

    run_pass('pch_no_volatile.py', *pchs)
    run_pass('loop_barriers.py', *[str(t) for t in trees])
    run_pass('pch_cold_traps.py', *pchs)

    for t in trees:
        run_pass('direct_calls.py', '--redo', '--gen', str(t), '--hooked-list', str(HOOKED_LIST))
    for t in trees:
        run_pass('guest_cas.py', '--gen', str(t))
        run_pass('vec_byteswap.py', '--gen', str(t))
        run_pass('pch_neon_shuffles.py', str(t / 'jc2_pch.h'))
    for t in trees:
        run_pass('float_loads.py', '--gen', str(t))
        run_pass('frame_traffic.py', '--gen', str(t))
    for t in trees:
        run_pass('loop_locals.py', '--gen', str(t))
    for t in trees:
        run_pass('leaf_locals.py', '--gen', str(t))

    # Game-tree-only passes (same set as sa2-nx post_codegen.py)
    run_pass('fp_sign_ops.py', '--gen', str(GEN_DEFAULT))
    run_pass('single_floats.py', '--gen', str(GEN_DEFAULT))

    print('All codegen optimization passes completed cleanly.', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
