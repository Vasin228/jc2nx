#!/usr/bin/env python3
"""Build and audit the Just Cause 2 Switch binary (jc2.elf / jc2.nro)."""

from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
_default_build_root = (
    (Path.home() / '.cache' / 'jc2-nx-build')
    if os.name == 'posix' and str(ROOT).startswith('/mnt/')
    else (ROOT / 'build')
)
BUILD_ROOT = Path(os.environ.get('JC2_BUILD_ROOT', '').strip() or str(_default_build_root))
BUILD_CORE = BUILD_ROOT / 'core-switch'
BUILD_APP = BUILD_ROOT / 'app-switch'
BUILD_OBJ = BUILD_APP / 'obj'
OUT_APP = ROOT / 'build/app-switch'

DEVKITPRO = Path(os.environ.get('DEVKITPRO', '/opt/devkitpro'))
os.environ['DEVKITPRO'] = str(DEVKITPRO)
os.environ['DEVKITA64'] = str(DEVKITPRO / 'devkitA64')
AARCH64_CXX = DEVKITPRO / 'devkitA64/bin/aarch64-none-elf-g++'
AARCH64_NM = DEVKITPRO / 'devkitA64/bin/aarch64-none-elf-nm'
ELF2NRO = DEVKITPRO / 'tools/bin/elf2nro'
NACPTOOL = DEVKITPRO / 'tools/bin/nacptool'

DEFAULT_ICON = DEVKITPRO / 'libnx/default_icon.jpg'
APP_NACP = BUILD_APP / 'jc2.nacp'
NRO_TITLE = 'Just Cause 2'
NRO_AUTHOR = 'vasin228'
NRO_VERSION = os.environ.get('JC2_NRO_VERSION', 'p058-lsfg')[:15]
GUEST_OPT = os.environ.get('JC2_GUEST_OPT', '-O3')
MAX_WORKERS = int(os.environ.get('JC2_JOBS', str(os.cpu_count() or 8)))
DEBUG_INFO = os.environ.get('JC2_DEBUG_INFO', '0') == '1'
NINJA_BIN = shutil.which('ninja')
CCACHE_BIN = shutil.which('ccache')

# Top 17 active guest recomp units profiled from p058_prof_jc2.log (excludes pure wait/idle stubs).
HOT_GUEST_UNITS = {
    'jc2_recomp.0.cpp', 'jc2_recomp.2.cpp', 'jc2_recomp.24.cpp', 'jc2_recomp.28.cpp',
    'jc2_recomp.39.cpp', 'jc2_recomp.40.cpp', 'jc2_recomp.71.cpp', 'jc2_recomp.87.cpp',
    'jc2_recomp.111.cpp', 'jc2_recomp.113.cpp', 'jc2_recomp.140.cpp', 'jc2_recomp.150.cpp',
    'jc2_recomp.155.cpp', 'jc2_recomp.158.cpp', 'jc2_recomp.164.cpp', 'jc2_recomp.178.cpp',
    'jc2_recomp.204.cpp',
}

REQUIRED_JC2_HOOKS = {
    # Lifecycle / ring
    'sub_821BA370', 'sub_821B9DC8', 'sub_821B8F38', 'sub_821B93E0', 'sub_821B9610', 'sub_821B9758',
    # Command buffers
    'sub_821BBA38', 'sub_821BC0C0', 'sub_821BC498', 'sub_821BBF90',
    # Shader / resource capture & destroy
    'sub_821C5368', 'sub_821C4A40', 'sub_821C4E68', 'sub_821C61E0',
    # Draw / Clear / Resolve
    'sub_82C76C38', 'sub_82C77028', 'sub_82C76B98', 'sub_82C761E8', 'sub_82C76680',
    'sub_821D88F0', 'sub_821CFDE8',
    # Tiling
    'sub_821C7500', 'sub_821C7B60', 'sub_821C7390',
    # Fence query / wait
    'sub_821B9518', 'sub_821B8418', 'sub_821B9CA0', 'sub_821C3168',
    # Callback & presentation
    'sub_821B9700', 'sub_821BAC58', 'sub_821BA828',
    # Fast HLE CRT, input, spinlock, offline poll & constant setters
    'sub_82998650', 'sub_82997CF0', 'sub_821C4780', 'sub_821C4858',
    'sub_82C73258', 'sub_82C73268', 'sub_829AF250', 'sub_8233CFA0',
    # Stage 2 D3D9 state setters + marks
    'sub_821BA040',
    'sub_821C4E50', 'sub_821BF328', 'sub_821BF208', 'sub_821C2838',
    'sub_821C4A78', 'sub_821C4C80', 'sub_821BF730', 'sub_821BFA38',
    'sub_821C00F0', 'sub_821BFAC8', 'sub_821BFE18', 'sub_821BDB10', 'sub_821BD570',
    # RenderView pass & reflection dispatchers
    'sub_82897320', 'sub_8284E748',
}


def resolve_paths():
    sdk_dir_env = os.environ.get('REXGLUE_SDK_DIR', '').strip()
    sdk_dir = Path(sdk_dir_env) if sdk_dir_env else (ROOT / 'sdk')
    if not sdk_dir.exists():
        print(f'ERROR: ReXGlue SDK directory not found ({sdk_dir}). Set REXGLUE_SDK_DIR.', file=sys.stderr)
        sys.exit(1)

    sdk_out_env = os.environ.get('REXGLUE_SDK_OUT', '').strip()
    sdk_out = Path(sdk_out_env) if sdk_out_env else (sdk_dir / 'out/switch-arm64')
    if not sdk_out.exists():
        print(f'ERROR: ReXGlue Switch SDK libs not found ({sdk_out}). Set REXGLUE_SDK_OUT.', file=sys.stderr)
        sys.exit(1)

    up_env = os.environ.get('RENUT_UPSTREAM_DIR', '').strip()
    renut_up = Path(up_env) if up_env else (ROOT.parent / 'timeshift-nx/upstream/sa2-nx/app').resolve()
    if not (renut_up / 'src/renut_engine/gpu').exists():
        print(f'ERROR: ReNut upstream not found ({renut_up}). Set RENUT_UPSTREAM_DIR.', file=sys.stderr)
        sys.exit(1)

    gen_inc_env = os.environ.get('REXGLUE_SDK_GEN_INCLUDE', '').strip()
    gen_inc = Path(gen_inc_env) if gen_inc_env else (sdk_out.parent / 'build/dev/include')

    app_src_env = os.environ.get('REXGLUE_SWITCH_APP_SRC', '').strip()
    app_src = Path(app_src_env) if app_src_env else (sdk_dir / 'src/ui/switch/rex_app_switch.cpp')
    if not app_src.exists():
        print(f'ERROR: rex_app_switch.cpp not found ({app_src}). Set REXGLUE_SWITCH_APP_SRC.', file=sys.stderr)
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

    return sdk_dir, sdk_out, renut_up, gen_inc, app_src, extra_objs


def build_core_and_adapters(sdk_dir: Path, renut_up: Path, force: bool, pgo: str = 'off', pgo_dir: str = ''):
    BUILD_CORE.mkdir(parents=True, exist_ok=True)
    cache = BUILD_CORE / 'CMakeCache.txt'
    want_gen = 'Ninja' if NINJA_BIN else 'Unix Makefiles'
    need_cfg = force or not cache.exists()
    if not need_cfg:
        txt = cache.read_text(encoding='utf-8', errors='ignore')
        m_gen = re.search(r'^CMAKE_GENERATOR:INTERNAL=(.+)$', txt, re.M)
        m_pgo = re.search(r'^JC2_PGO:STRING=(.+)$', txt, re.M)
        m_pgodir = re.search(r'^JC2_PGO_DIR:PATH=(.*)$', txt, re.M)
        cur_pgo = m_pgo.group(1).strip() if m_pgo else 'off'
        cur_pgodir = m_pgodir.group(1).strip() if m_pgodir else ''
        if (not m_gen or m_gen.group(1).strip() != want_gen or
                cur_pgo != pgo or (pgo == 'use' and cur_pgodir != pgo_dir)):
            print(f'CMake config changed (gen={want_gen}, pgo={pgo}) -> reconfiguring...', flush=True)
            shutil.rmtree(BUILD_CORE / 'CMakeFiles', ignore_errors=True)
            cache.unlink(missing_ok=True)
            need_cfg = True
    use_ccache = bool(CCACHE_BIN) and pgo == 'off'
    if need_cfg:
        cfg_cmd = [
            'cmake',
            '-G', want_gen,
            '-S', str(ROOT / 'integration'),
            '-B', str(BUILD_CORE),
            f'-DCMAKE_TOOLCHAIN_FILE={DEVKITPRO}/cmake/Switch.cmake',
            '-DCMAKE_BUILD_TYPE=Release',
            '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON',
            f'-DRENUT_UPSTREAM_DIR={renut_up}',
            f'-DREXGLUE_SDK_DIR={sdk_dir}',
            f'-DREXGLUE_SDK_THIRDPARTY={sdk_dir}/thirdparty',
            f'-DJC2_PGO={pgo}',
        ]
        if pgo_dir:
            cfg_cmd.append(f'-DJC2_PGO_DIR={pgo_dir}')
        if use_ccache:
            cfg_cmd.extend([
                f'-DCMAKE_C_COMPILER_LAUNCHER={CCACHE_BIN}',
                f'-DCMAKE_CXX_COMPILER_LAUNCHER={CCACHE_BIN}',
            ])
        if not DEBUG_INFO:
            cfg_cmd.extend([
                '-DCMAKE_C_FLAGS_RELEASE=-O2 -g0 -DNDEBUG',
                '-DCMAKE_CXX_FLAGS_RELEASE=-O2 -g0 -DNDEBUG',
            ])
        print(f'Configuring ReNut/deko3d integration ({want_gen}, pgo={pgo}, ccache={use_ccache}, debug={DEBUG_INFO}, build={BUILD_ROOT})...', flush=True)
        res = subprocess.run(cfg_cmd, capture_output=True, text=True)
        if res.returncode != 0:
            print(res.stdout, file=sys.stderr)
            print(res.stderr, file=sys.stderr)
            sys.exit(1)

    targets = [
        'plume', 'plume_uam_local',
        'jc2_renut_zstd', 'jc2_renut_smolv', 'jc2_renut_xxhash',
        'jc2_renut_core', 'jc2_renut_tuning', 'jc2_renut_pgo', 'jc2_lsfg', 'jc2_renut_resource_hooks',
        'jc2_renut_device_calls', 'jc2_renut_draw_hooks', 'jc2_renut_tiling',
        'jc2_renut_sources', 'jc2_renut_lifecycle', 'jc2_renut_sdk_tiling',
        'jc2_renut_fence_query', 'jc2_renut_fence_wait', 'jc2_renut_device_cleanup',
        'jc2_renut_callback_hooks', 'jc2_renut_presentation_hooks',
    ]
    print(f'Building ReNut/deko3d core & JC2 adapters (-j{MAX_WORKERS})...', flush=True)
    t0 = time.time()
    bld_cmd = ['cmake', '--build', str(BUILD_CORE), f'-j{MAX_WORKERS}', '--target', *targets]
    res = subprocess.run(bld_cmd, capture_output=True, text=True)
    if res.returncode != 0:
        print(res.stdout, file=sys.stderr)
        print(res.stderr, file=sys.stderr)
        sys.exit(1)
    print(f'Built CMake targets in {time.time() - t0:.2f}s', flush=True)


def collect_cmake_objects() -> list[Path]:
    cmds = json.loads((BUILD_CORE / 'compile_commands.json').read_text(encoding='utf-8'))
    cmake_targets = [
        ('jc2_renut_core', 27),
        ('jc2_renut_tuning', 1),
        ('jc2_renut_pgo', 1),
        ('jc2_lsfg', 4),
        ('jc2_renut_resource_hooks', 4),
        ('jc2_renut_device_calls', 2),
        ('jc2_renut_draw_hooks', 3),
        ('jc2_renut_tiling', 2),
        ('jc2_renut_sources', 2),
        ('jc2_renut_lifecycle', 4),
        ('jc2_renut_sdk_tiling', 2),
        ('jc2_renut_fence_query', 1),
        ('jc2_renut_fence_wait', 2),
        ('jc2_renut_device_cleanup', 2),
        ('jc2_renut_callback_hooks', 1),
        ('jc2_renut_presentation_hooks', 1),
    ]
    objs: list[Path] = []
    for target, expected in cmake_targets:
        entries = [e for e in cmds if f'CMakeFiles/{target}.dir/' in e['command']]
        if len(entries) != expected:
            raise AssertionError(f'{target}: expected {expected} objects, got {len(entries)}')
        for e in entries:
            m = re.search(r' -o (\S+) -c ', e['command'])
            if not m:
                raise AssertionError(f'Missing -o in CMake command: {e["command"]}')
            p = Path(e['directory']) / m[1]
            if not p.exists():
                raise AssertionError(f'Missing compiled CMake object: {p}')
            objs.append(p)

    uam_local = BUILD_CORE / 'plume/uam_local.o'
    if not uam_local.exists():
        raise AssertionError(f'Missing {uam_local}')
    objs.append(uam_local)
    return objs


def build_common_flags(sdk_dir: Path, renut_up: Path, gen_inc: Path) -> list[str]:
    flags = [
        str(AARCH64_CXX),
        '-march=armv8-a+crc+crypto', '-mtune=cortex-a57', '-mtp=soft',
        '-ftls-model=local-exec', '-ffunction-sections', '-fdata-sections',
        '-D__SWITCH__', '-DNDEBUG', '-std=gnu++23', '-fPIE',
        '-fno-math-errno', '-ffp-contract=off', '-fno-strict-aliasing',
        '-DFMT_HEADER_ONLY', '-DNX',
        '-DRENUT_RECOMP', '-DTIMESHIFT_RECOMP',
        '-DTIMESHIFT_DEV_BUILD=0', '-DTIMESHIFT_DETAILED_TELEMETRY=0',
        '-DREXGLUE_PLATFORM_SWITCH=1', '-DSA2_SWITCH_NO_NVK=1',
        '-DSPDLOG_FMT_EXTERNAL', '-DVK_USE_PLATFORM_VI_NN',
        f'-I{ROOT}/integration/include',
        f'-I{ROOT}/build/include',
        f'-I{ROOT}/adapter',
        f'-I{sdk_dir}/include',
    ]
    if gen_inc.exists():
        flags.append(f'-I{gen_inc}')
    flags.extend([
        f'-I{renut_up}/src',
        f'-I{renut_up}/src/renut_engine/sa2_compat',
        f'-I{renut_up}/thirdparty/plume',
        f'-I{renut_up}/thirdparty/plume/contrib/Vulkan-Headers/include',
        f'-I{renut_up}/thirdparty/reblue-XenosRecomp/XenosRecomp',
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


def collect_compile_jobs(smoke_only: bool, app_src: Path, pgo: str = 'off', pgo_dir: str = '', guest_pgo: bool = False):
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

    guest_flags = [GUEST_OPT, '-fomit-frame-pointer', '-fno-rtti', '-Wno-unused-value']
    guest_pgo_flags = []
    if guest_pgo and pgo == 'generate':
        guest_pgo_flags = ['-fprofile-generate', '-fno-profile-values', '-fprofile-update=single', '-fprofile-info-section=gcov_info']
    elif guest_pgo and pgo == 'use':
        guest_pgo_flags = ['-fprofile-use', '-fprofile-correction', '-fno-profile-values', '-fprofile-partial-training', '-Wno-coverage-mismatch']
    guest_obj_sub = f'default_pgo_{pgo}' if (guest_pgo and pgo != 'off') else 'default'
    for src in sorted(gen_def.glob('jc2_recomp.*.cpp'), key=lambda p: int(p.stem.split('.')[-1])):
        if guest_pgo_flags and src.name in HOT_GUEST_UNITS:
            jobs.append((src, BUILD_OBJ / guest_obj_sub / f'{src.stem}.o', [*guest_flags, *guest_pgo_flags, *def_inc]))
        else:
            jobs.append((src, BUILD_OBJ / 'default' / f'{src.stem}.o', [*guest_flags, *def_inc]))
    if (gen_def / 'jc2_vtable_supplement.cpp').exists():
        jobs.append((gen_def / 'jc2_vtable_supplement.cpp', BUILD_OBJ / 'default/jc2_vtable_supplement.o', [*guest_flags, *def_inc]))

    for src in sorted(gen_pe.glob('jc2_recomp.*.cpp'), key=lambda p: int(p.stem.split('.')[-1])):
        jobs.append((src, BUILD_OBJ / 'pathengine' / f'{src.stem}.o', [*guest_flags, *pe_inc]))
    if (gen_pe / 'jc2_vtable_supplement.cpp').exists():
        jobs.append((gen_pe / 'jc2_vtable_supplement.cpp', BUILD_OBJ / 'pathengine/jc2_vtable_supplement.o', [*guest_flags, *pe_inc]))

    return jobs


def compile_job(common_flags: list[str], src: Path, obj: Path, extra_flags: list[str], force: bool) -> tuple[bool, str]:
    obj.parent.mkdir(parents=True, exist_ok=True)
    if not force and obj.exists() and obj.stat().st_mtime >= src.stat().st_mtime:
        return True, f'skip:{obj.name}'
    use_ccache = bool(CCACHE_BIN) and not any(
        f.startswith(('-fprofile-generate', '-fprofile-use=')) for f in extra_flags
    )
    cmd = ([CCACHE_BIN] if use_ccache else []) + [*common_flags, *extra_flags, '-c', str(src), '-o', str(obj)]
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


def detect_wrap_flags(archives_and_objs: list[Path]) -> list[str]:
    defined = set()
    for p in archives_and_objs:
        if not p.exists():
            continue
        res = subprocess.run([str(AARCH64_NM), '--defined-only', str(p)], capture_output=True, text=True)
        if res.returncode == 0:
            for line in res.stdout.splitlines():
                parts = line.split()
                if parts:
                    defined.add(parts[-1])
    wrap_candidates = (
        'nvGpuChannelKickoff', 'nvioctlChannel_SubmitGpfifo',
        '__imp__NtCreateEvent', '__imp__NtSetEvent', '__imp__NtClearEvent',
        '__imp__NtCreateSemaphore', '__imp__NtReleaseSemaphore',
        '__imp__NtWaitForSingleObjectEx', '__imp__NtWaitForMultipleObjectsEx',
        '__imp__NtClose',
        '__imp__XAudioSubmitRenderDriverFrame', '__imp__XMAEnableContext',
    )
    wraps = []
    for sym in wrap_candidates:
        if f'__wrap_{sym}' in defined:
            wraps.append(f'-Wl,--wrap={sym}')
    return wraps


def audit_elf(elf_path: Path, map_path: Path):
    res = subprocess.run([str(AARCH64_NM), '--defined-only', str(elf_path)], capture_output=True, text=True, check=True)
    strong_subs = set()
    all_subs = set()
    for line in res.stdout.splitlines():
        parts = line.split()
        if len(parts) < 3:
            continue
        sym_type, sym_name = parts[1], parts[2]
        if re.fullmatch(r'(?:sub_|__imp__sub_|renut_native_sub_|__wrap_)[0-9A-Za-z_]+', sym_name):
            all_subs.add(sym_name)
            if sym_type == 'T':
                strong_subs.add(sym_name)

    missing_or_weak = sorted(h for h in REQUIRED_JC2_HOOKS if h not in strong_subs)
    if missing_or_weak:
        raise AssertionError(f'Missing or non-strong JC2 hooks: {missing_or_weak}')

    foreign = sorted(
        s for s in all_subs
        if s.startswith(('sub_00', 'sub_02', 'renut_native_sub_00', 'renut_native_sub_02'))
    )
    if foreign:
        raise AssertionError(f'Found foreign TimeShift/SA2/Banjo hooks: {foreign[:10]}')

    map_text = map_path.read_text(encoding='utf-8', errors='replace')
    cur_obj = ''
    origins = {}
    for ln in map_text.splitlines():
        m_obj = re.match(r'^(?:\s+|\s\S+\s+)0x[0-9a-fA-F]+\s+0x[0-9a-fA-F]+\s+(.+)$', ln)
        if m_obj:
            cur_obj = m_obj.group(1).strip()
            continue
        m_sym = re.match(r'^\s+0x[0-9a-fA-F]+\s+([^\s]+)$', ln)
        if m_sym:
            sym = m_sym.group(1)
            if sym in REQUIRED_JC2_HOOKS:
                origins[sym] = cur_obj

    bad_origins = [(s, o) for s, o in origins.items() if not o or 'jc2_recomp.' in o]
    if bad_origins:
        raise AssertionError(f'JC2 hooks resolved to guest recomp instead of adapter: {bad_origins[:5]}')
    missing_map = sorted(h for h in REQUIRED_JC2_HOOKS if h not in origins)
    if missing_map:
        raise AssertionError(f'JC2 hooks missing from linker map: {missing_map[:5]}')

    def_syms = sum(1 for s in all_subs if s.startswith('sub_82'))
    pe_syms = sum(1 for s in all_subs if s.startswith('sub_88'))
    print(f'ELF & linker-map audit PASS: {len(REQUIRED_JC2_HOOKS)} strong JC2 hooks verified, '
          f'0 foreign hooks, {def_syms} default funcs, {pe_syms} pathengine funcs')


def link_and_package(sdk_out: Path, extra_objs: list[Path], objects: list[Path], pgo: str = 'off'):
    for p in objects:
        b = p.read_bytes()
        if b[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<H', b, 18)[0] != 183:
            raise AssertionError(f'Not AArch64 ELF: {p}')

    elf_path = BUILD_APP / 'jc2.elf'
    map_path = BUILD_APP / 'jc2.map'
    nro_path = BUILD_APP / 'jc2.nro'

    plume_a = BUILD_CORE / 'plume/libplume.a'
    fast_hooks_objs = [p for p in objects if 'fast_hooks' in p.name]
    wrap_flags = detect_wrap_flags([plume_a, *extra_objs, *fast_hooks_objs])

    link_cmd = [
        str(AARCH64_CXX),
        '-march=armv8-a+crc+crypto', '-mtune=cortex-a57', '-mtp=soft',
        '-ftls-model=local-exec', '-ffunction-sections', '-fdata-sections',
        '-D__SWITCH__', '-O2', '-DNDEBUG',
        f'-L{DEVKITPRO}/libnx/lib', f'-L{DEVKITPRO}/portlibs/switch/lib',
        '-fPIE', f'-specs={DEVKITPRO}/libnx/switch.specs',
        f'-Wl,-Map,{map_path}',
        '-Wl,--gc-sections',
        *wrap_flags,
        *map(str, objects),
        '-Wl,--start-group',
        str(plume_a),
        str(BUILD_CORE / 'libjc2_renut_zstd.a'),
        str(BUILD_CORE / 'libjc2_renut_smolv.a'),
        str(BUILD_CORE / 'libjc2_renut_xxhash.a'),
        str(BUILD_ROOT / 'lsfg-libs/liblsfg_deko3d.a'),
        str(BUILD_ROOT / 'lsfg-libs/libspirv_cross.a'),
        str(sdk_out / 'librexruntimerd.a'),
        str(sdk_out / 'librexui_vk.a'),
        str(sdk_out / 'libaes128rd.a'),
        str(sdk_out / 'libmspackrd.a'),
        str(sdk_out / 'libo1heaprd.a'),
        str(sdk_out / 'libspdlogrd.a'),
        str(sdk_out / 'libfmtrd.a'),
        str(sdk_out / 'libxxhashrd.a'),
        *map(str, extra_objs),
        '-ldeko3d',
        '-lavcodec',
        '-ldav1d',
        '-lswresample',
        '-lavutil',
        '-lz',
        '-lnx',
        '-lm',
        *(['-lgcov'] if pgo == 'generate' else []),
        '-Wl,--end-group',
        '-o', str(elf_path),
    ]

    print(f'Linking jc2.elf ({len(objects)} objects, wraps={wrap_flags})...', flush=True)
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

    audit_elf(elf_path, map_path)

    if OUT_APP.resolve() != BUILD_APP.resolve():
        OUT_APP.mkdir(parents=True, exist_ok=True)
        out_elf = OUT_APP / 'jc2.elf'
        out_nro = OUT_APP / 'jc2.nro'
        shutil.copy2(elf_path, out_elf)
        shutil.copy2(nro_path, out_nro)
        artifacts = (out_elf, out_nro)
    else:
        artifacts = (elf_path, nro_path)

    for p in artifacts:
        st = p.stat()
        ts = time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(st.st_mtime))
        print(f'ARTIFACT {p.name}: LastWriteTime={ts} | Size={st.st_size} bytes | SHA256={sha256_file(p).upper()}')


def verify_switch_pch_headers():
    for pch in (ROOT / 'generated/default/jc2_pch.h', ROOT / 'generated/pathengine/jc2_pch.h'):
        if not pch.exists():
            continue
        lines = pch.read_text(encoding='utf-8', errors='ignore').splitlines()
        for i, line in enumerate(lines):
            if 'REX_PHYS_HOST_OFFSET' in line and i > 0:
                cond = lines[i - 1]
                if 'REX_PLATFORM_SWITCH' in cond or '__SWITCH__' in cond:
                    raise AssertionError(
                        f'{pch}: Switch double-shift bug in {cond!r} (xmemory already maps 0xE0000000 at +0x1000)')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--smoke', action='store_true')
    ap.add_argument('--force', action='store_true')
    ap.add_argument('--pgo', choices=('off', 'generate', 'use'), default='off')
    ap.add_argument('--pgo-dir', default='')
    ap.add_argument('--guest-pgo', action='store_true', help='Also apply PGO to the 17 hottest jc2_recomp.*.cpp units')
    args = ap.parse_args()

    verify_switch_pch_headers()
    sdk_dir, sdk_out, renut_up, gen_inc, app_src, extra_objs = resolve_paths()
    build_core_and_adapters(sdk_dir, renut_up, args.force, pgo=args.pgo, pgo_dir=args.pgo_dir)

    common_flags = build_common_flags(sdk_dir, renut_up, gen_inc)
    BUILD_APP.mkdir(parents=True, exist_ok=True)
    jobs = collect_compile_jobs(args.smoke, app_src, pgo=args.pgo, pgo_dir=args.pgo_dir, guest_pgo=args.guest_pgo)
    print(f'JC2 Switch compile: {len(jobs)} units (opt={GUEST_OPT}, workers={MAX_WORKERS}, '
          f'ccache={bool(CCACHE_BIN)}, pgo={args.pgo}, guest_pgo={args.guest_pgo}, build={BUILD_ROOT}, smoke={args.smoke})')
    run_compile(common_flags, jobs, args.force)
    if args.smoke:
        print('Smoke compile PASSED.')
        return

    cmake_objs = collect_cmake_objects()
    all_objs = [obj for _, obj, _ in jobs] + cmake_objs
    link_and_package(sdk_out, extra_objs, all_objs, pgo=args.pgo)


if __name__ == '__main__':
    main()
