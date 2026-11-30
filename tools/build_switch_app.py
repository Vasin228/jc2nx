#!/usr/bin/env python3
"""Build and audit the Just Cause 2 Switch binary (jc2.elf / jc2.nro)."""

from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
import argparse
import hashlib
import os
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
BUILD_APP = ROOT / 'build/app-switch'
BUILD_OBJ = BUILD_APP / 'obj'

DEVKITPRO = Path(os.environ.get('DEVKITPRO', '/opt/devkitpro'))
os.environ['DEVKITPRO'] = str(DEVKITPRO)
os.environ['DEVKITA64'] = str(DEVKITPRO / 'devkitA64')
AARCH64_CXX = DEVKITPRO / 'devkitA64/bin/aarch64-none-elf-g++'
AARCH64_NM = DEVKITPRO / 'devkitA64/bin/aarch64-none-elf-nm'
ELF2NRO = DEVKITPRO / 'tools/bin/elf2nro'
NACPTOOL = DEVKITPRO / 'tools/bin/nacptool'


def resolve_sdk_paths():
    sdk_dir_env = os.environ.get('REXGLUE_SDK_DIR', '').strip()
    sdk_dir = Path(sdk_dir_env) if sdk_dir_env else (ROOT / 'sdk')
    if not sdk_dir.exists():
        print(
            f'ERROR: ReXGlue SDK directory not found ({sdk_dir}). '
            'Set REXGLUE_SDK_DIR=/path/to/rexglue-sdk.',
            file=sys.stderr,
        )
        sys.exit(1)

    sdk_out_env = os.environ.get('REXGLUE_SDK_OUT', '').strip()
    sdk_out = Path(sdk_out_env) if sdk_out_env else (sdk_dir / 'out/switch-arm64')
    if not sdk_out.exists():
        print(
            f'ERROR: ReXGlue Switch SDK libs not found ({sdk_out}). '
            'Set REXGLUE_SDK_OUT=/path/to/switch-arm64.',
            file=sys.stderr,
        )
        sys.exit(1)

    gen_inc_env = os.environ.get('REXGLUE_SDK_GEN_INCLUDE', '').strip()
    gen_inc = Path(gen_inc_env) if gen_inc_env else (sdk_out.parent / 'build/dev/include')

    app_src_env = os.environ.get('REXGLUE_SWITCH_APP_SRC', '').strip()
    app_src = Path(app_src_env) if app_src_env else (sdk_dir / 'src/ui/switch/rex_app_switch.cpp')
    if not app_src.exists():
        print(
            f'ERROR: rex_app_switch.cpp not found ({app_src}). '
            'Set REXGLUE_SWITCH_APP_SRC=/path/to/rex_app_switch.cpp.',
            file=sys.stderr,
        )
        sys.exit(1)

    extra_objs = []
    for var in ('NVK_COMPAT_OBJ', 'XMA_ZERO_DELAY_OBJ'):
        val = os.environ.get(var, '').strip()
        if val:
            p = Path(val)
            if not p.exists():
                print(f'ERROR: {var} does not exist: {p}', file=sys.stderr)
                sys.exit(1)
            extra_objs.append(p)

    return sdk_dir, sdk_out, gen_inc, app_src, extra_objs


DEFAULT_ICON = DEVKITPRO / 'libnx/default_icon.jpg'
APP_NACP = BUILD_APP / 'jc2.nacp'
NRO_TITLE = 'Just Cause 2'
NRO_AUTHOR = 'vasin228'
NRO_VERSION = os.environ.get('JC2_NRO_VERSION', 'p001-boot')[:15]
GUEST_OPT = os.environ.get('JC2_GUEST_OPT', '-O1')
MAX_WORKERS = int(os.environ.get('JC2_JOBS', '4'))


def build_common_flags(sdk_dir: Path, gen_inc: Path) -> list[str]:
    flags = [
        str(AARCH64_CXX),
        '-march=armv8-a+crc+crypto', '-mtune=cortex-a57', '-mtp=soft',
        '-ftls-model=local-exec', '-ffunction-sections', '-fdata-sections',
        '-D__SWITCH__', '-DNDEBUG', '-std=gnu++23', '-fPIE',
        '-DFMT_HEADER_ONLY', '-DNX',
        '-DREXGLUE_PLATFORM_SWITCH=1', '-DSA2_SWITCH_NO_NVK=1',
        '-DSPDLOG_FMT_EXTERNAL', '-DVK_USE_PLATFORM_VI_NN',
        f'-I{sdk_dir}/include',
    ]
    if gen_inc.exists():
        flags.append(f'-I{gen_inc}')
    flags.extend([
        f'-I{sdk_dir}/src/core',
        f'-I{sdk_dir}/thirdparty/simde',
        f'-I{sdk_dir}/thirdparty/fmt/include',
        f'-I{sdk_dir}/thirdparty/spdlog/include',
        f'-I{sdk_dir}/thirdparty/imgui',
        f'-I{sdk_dir}/thirdparty/o1heap/o1heap',
        f'-I{DEVKITPRO}/portlibs/switch/include',
        '-isystem', f'{DEVKITPRO}/libnx/include',
    ])
    return flags


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while chunk := f.read(65536):
            h.update(chunk)
    return h.hexdigest()


def collect_compile_jobs(smoke_only: bool, app_src: Path):
    gen_def = ROOT / 'generated/default'
    gen_pe = ROOT / 'generated/pathengine'

    def_inc = [f'-I{gen_def}']
    pe_inc = [f'-I{gen_pe}']

    if smoke_only:
        return [
            (ROOT / 'src/jc2_app.cpp', BUILD_OBJ / 'app/jc2_app.o', ['-O2', *def_inc]),
            (gen_pe / 'jc2_recomp.0.cpp', BUILD_OBJ / 'pathengine/jc2_recomp.0.o', [GUEST_OPT, *pe_inc]),
        ]

    jobs = [
        (ROOT / 'src/jc2_main_switch.cpp', BUILD_OBJ / 'app/jc2_main_switch.o', ['-O2', *def_inc]),
        (ROOT / 'src/jc2_app.cpp', BUILD_OBJ / 'app/jc2_app.o', ['-O2', *def_inc]),
        (app_src, BUILD_OBJ / 'app/rex_app_switch.o', ['-O2']),
        (gen_def / 'jc2_init.cpp', BUILD_OBJ / 'default/jc2_init.o', ['-O1', *def_inc]),
        (gen_def / 'jc2_register.cpp', BUILD_OBJ / 'default/jc2_register.o', ['-O1', *def_inc]),
        (gen_pe / 'jc2_register.cpp', BUILD_OBJ / 'pathengine/jc2_register.o', ['-O1', *pe_inc]),
    ]

    for src in sorted(gen_def.glob('jc2_recomp.*.cpp'), key=lambda p: int(p.stem.split('.')[-1])):
        jobs.append((src, BUILD_OBJ / 'default' / f'{src.stem}.o', [GUEST_OPT, *def_inc]))

    for src in sorted(gen_pe.glob('jc2_recomp.*.cpp'), key=lambda p: int(p.stem.split('.')[-1])):
        jobs.append((src, BUILD_OBJ / 'pathengine' / f'{src.stem}.o', [GUEST_OPT, *pe_inc]))

    return jobs


def compile_job(common_flags: list[str], src: Path, obj: Path, extra_flags: list[str], force: bool) -> tuple[bool, str]:
    obj.parent.mkdir(parents=True, exist_ok=True)
    if not force and obj.exists() and obj.stat().st_mtime >= src.stat().st_mtime:
        return True, f'skip:{obj.name}'
    cmd = [*common_flags, *extra_flags, '-c', str(src), '-o', str(obj)]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0 or not obj.exists():
        return False, f'FAIL {src}:\n{res.stdout}\n{res.stderr}'
    return True, f'ok:{obj.name}'


def run_compile(common_flags: list[str], jobs, force: bool):
    t0 = time.time()
    total = len(jobs)
    done = 0
    compiled = 0
    skipped = 0
    with ThreadPoolExecutor(max_workers=MAX_WORKERS) as pool:
        futs = {pool.submit(compile_job, common_flags, src, obj, flags, force): (src, obj) for src, obj, flags in jobs}
        for fut in as_completed(futs):
            ok, msg = fut.result()
            done += 1
            if not ok:
                print(msg, file=sys.stderr)
                pool.shutdown(wait=False, cancel_futures=True)
                sys.exit(1)
            if msg.startswith('skip:'):
                skipped += 1
            else:
                compiled += 1
            if done % 20 == 0 or done == total:
                print(f'Compile progress: {done}/{total} (compiled={compiled}, skipped={skipped}, {time.time() - t0:.1f}s)', flush=True)


def link_and_package(sdk_out: Path, extra_objs: list[Path], objects: list[Path]):
    for p in objects:
        b = p.read_bytes()
        if b[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<H', b, 18)[0] != 183:
            raise AssertionError(f'Not AArch64 ELF: {p}')

    elf_path = BUILD_APP / 'jc2.elf'
    map_path = BUILD_APP / 'jc2.map'
    nro_path = BUILD_APP / 'jc2.nro'

    link_cmd = [
        str(AARCH64_CXX),
        '-march=armv8-a+crc+crypto', '-mtune=cortex-a57', '-mtp=soft',
        '-ftls-model=local-exec', '-ffunction-sections', '-fdata-sections',
        '-D__SWITCH__', '-O2', '-DNDEBUG',
        f'-L{DEVKITPRO}/libnx/lib', f'-L{DEVKITPRO}/portlibs/switch/lib',
        '-fPIE', f'-specs={DEVKITPRO}/libnx/switch.specs',
        f'-Wl,-Map,{map_path}',
        '-Wl,--gc-sections',
        *map(str, objects),
        '-Wl,--start-group',
        str(sdk_out / 'librexruntimerd.a'),
        str(sdk_out / 'librexui_vk.a'),
        str(sdk_out / 'libaes128rd.a'),
        str(sdk_out / 'libmspackrd.a'),
        str(sdk_out / 'libo1heaprd.a'),
        str(sdk_out / 'libspdlogrd.a'),
        str(sdk_out / 'libfmtrd.a'),
        str(sdk_out / 'libxxhashrd.a'),
        *map(str, extra_objs),
        '-lavcodec',
        '-ldav1d',
        '-lswresample',
        '-lavutil',
        '-lz',
        '-lnx',
        '-lm',
        '-Wl,--end-group',
        '-o', str(elf_path),
    ]

    print('Linking jc2.elf...', flush=True)
    t0 = time.time()
    res = subprocess.run(link_cmd, capture_output=True, text=True)
    if res.returncode != 0:
        print('Link failed!', file=sys.stderr)
        print(res.stdout, file=sys.stderr)
        print(res.stderr, file=sys.stderr)
        sys.exit(1)
    print(f'Linked jc2.elf in {time.time() - t0:.2f}s ({elf_path.stat().st_size:,} bytes)', flush=True)

    nacp_cmd = [str(NACPTOOL), '--create', NRO_TITLE, NRO_AUTHOR, NRO_VERSION, str(APP_NACP)]
    res = subprocess.run(nacp_cmd, capture_output=True, text=True)
    if res.returncode != 0 or not APP_NACP.exists():
        print('nacptool failed:', res.stderr, file=sys.stderr)
        sys.exit(1)

    nro_cmd = [str(ELF2NRO), str(elf_path), str(nro_path), f'--nacp={APP_NACP}', f'--icon={DEFAULT_ICON}']
    res = subprocess.run(nro_cmd, capture_output=True, text=True)
    if res.returncode != 0 or not nro_path.exists():
        print('elf2nro failed:', res.stderr, file=sys.stderr)
        sys.exit(1)

    elf_hdr = elf_path.read_bytes()[:20]
    assert elf_hdr[:6] == b'\x7fELF\x02\x01' and struct.unpack_from('<H', elf_hdr, 18)[0] == 183

    nm_res = subprocess.run([str(AARCH64_NM), '--defined-only', str(elf_path)], capture_output=True, text=True, check=True)
    def_syms = sum(1 for l in nm_res.stdout.splitlines() if ' sub_82' in l)
    pe_syms = sum(1 for l in nm_res.stdout.splitlines() if ' sub_88' in l)
    print(f'ELF symbol audit: {def_syms} default guest funcs (0x82*), {pe_syms} pathengine guest funcs (0x88*)')

    for p in (elf_path, nro_path):
        st = p.stat()
        ts = time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(st.st_mtime))
        print(f'ARTIFACT {p.name}: LastWriteTime={ts} | Size={st.st_size} bytes | SHA256={sha256_file(p).upper()}')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--smoke', action='store_true')
    ap.add_argument('--force', action='store_true')
    args = ap.parse_args()

    sdk_dir, sdk_out, gen_inc, app_src, extra_objs = resolve_sdk_paths()
    common_flags = build_common_flags(sdk_dir, gen_inc)

    BUILD_APP.mkdir(parents=True, exist_ok=True)
    jobs = collect_compile_jobs(args.smoke, app_src)
    print(f'JC2 Switch build: {len(jobs)} units (opt={GUEST_OPT}, workers={MAX_WORKERS}, smoke={args.smoke})')
    run_compile(common_flags, jobs, args.force)
    if args.smoke:
        print('Smoke compile PASSED.')
        return
    link_and_package(sdk_out, extra_objs, [obj for _, obj, _ in jobs])


if __name__ == '__main__':
    main()
