#!/usr/bin/env python3
"""Build JC2-local XenosRecomp (with DeclUsage::Fog) and compile all deko3d shader caches."""

from pathlib import Path
import argparse
import ctypes as c
import ctypes.util
import hashlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]


def require_path(cli_val: str | None, env_name: str, label: str) -> Path:
    raw = (cli_val or os.environ.get(env_name, '')).strip()
    if not raw:
        print(f'ERROR: Missing {label}. Pass CLI option or set {env_name}.', file=sys.stderr)
        sys.exit(1)
    p = Path(raw).resolve()
    if not p.exists():
        print(f'ERROR: {label} does not exist: {p}', file=sys.stderr)
        sys.exit(1)
    return p


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while chunk := f.read(65536):
            h.update(chunk)
    return h.hexdigest()


def fnv1a64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def prepare_and_build_xenos_recomp(upstream_root: Path, dxc_root: Path) -> tuple[Path, Path]:
    src_root = ROOT / 'build/xenos-recomp-src'
    build_root = ROOT / 'build/xenos-recomp'
    inc_dir = ROOT / 'build/include'

    xr_src = src_root / 'XenosRecomp'
    up_xr = upstream_root / 'XenosRecomp'
    up_tp = upstream_root / 'thirdparty'
    dxc_so = dxc_root / 'lib/libdxcompiler.so'
    if not dxc_so.exists():
        print(f'ERROR: libdxcompiler.so not found at {dxc_so}', file=sys.stderr)
        sys.exit(1)

    src_root.mkdir(parents=True, exist_ok=True)
    if xr_src.exists():
        shutil.rmtree(xr_src)
    shutil.copytree(up_xr, xr_src)

    tp_link = src_root / 'thirdparty'
    if tp_link.is_symlink() or tp_link.exists():
        if tp_link.is_symlink():
            tp_link.unlink()
        else:
            shutil.rmtree(tp_link)
    tp_link.symlink_to(up_tp, target_is_directory=True)

    # Patch RENUT_VERTEX_INPUT_LOCATIONS to add DeclUsage::Fog (index 0 -> location 23)
    common_h = xr_src / 'shader_common.h'
    common_text = common_h.read_text(encoding='utf-8')
    target_line = '    X(TexCoord, 10, 22)'
    if 'X(Fog,' not in common_text:
        if target_line not in common_text:
            raise AssertionError('Expected RENUT_VERTEX_INPUT_LOCATIONS tail not found in shader_common.h')
        common_text = common_text.replace(
            target_line + '\n',
            target_line + ' \\\n    X(Fog,       0, 23)\n',
            1,
        )
        common_h.write_text(common_text, encoding='utf-8', newline='\n')

    # Patch shader_recompiler.cpp so SQ_PROGRAM_CNTL::param_gen (field8 & 0x40000u) emits iPointCoord
    # even when (fieldC & 0xFF) == 0 (ps_90D92027EE3DCEBD, ps_13E98F1F3817DC9B).
    recomp_cpp = xr_src / 'shader_recompiler.cpp'
    recomp_text = recomp_cpp.read_text(encoding='utf-8')
    old_param_gen = 'if (isPixelShader && (shader->fieldC & 0x6) != 0 && i == ((shader->fieldC >> 8) & 0xFF))'
    new_param_gen = 'if (isPixelShader && ((shader->field8 & 0x40000u) != 0 || (shader->fieldC & 0x6) != 0) && i == ((shader->fieldC >> 8) & 0xFF))'
    if new_param_gen not in recomp_text:
        if old_param_gen not in recomp_text:
            raise AssertionError('Expected param_gen check not found in shader_recompiler.cpp')
        recomp_cpp.write_text(recomp_text.replace(old_param_gen, new_param_gen, 1), encoding='utf-8', newline='\n')

    inc_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(common_h, inc_dir / 'shader_common.h')

    # Generate standalone CMakeLists matching upstream build flags and -UNDEBUG
    cmake_txt = f'''cmake_minimum_required(VERSION 3.20)
project(jc2_xenos_recomp LANGUAGES C CXX)

add_library(Microsoft::DirectXShaderCompiler SHARED IMPORTED GLOBAL)
set_target_properties(Microsoft::DirectXShaderCompiler PROPERTIES
  IMPORTED_LOCATION "{dxc_so.as_posix()}"
  INTERFACE_INCLUDE_DIRECTORIES "{up_tp.as_posix()}/dxc-bin/inc")

set(FMT_DOC OFF CACHE BOOL "" FORCE)
set(FMT_TEST OFF CACHE BOOL "" FORCE)
set(XENOS_RECOMP_RENUT ON CACHE BOOL "" FORCE)

add_subdirectory("${{CMAKE_CURRENT_SOURCE_DIR}}/thirdparty/fmt" "${{CMAKE_BINARY_DIR}}/thirdparty_fmt")
add_subdirectory("${{CMAKE_CURRENT_SOURCE_DIR}}/thirdparty/xxHash/cmake_unofficial" "${{CMAKE_BINARY_DIR}}/thirdparty_xxhash")

file(GLOB JC2_ZSTD_C
  "${{CMAKE_CURRENT_SOURCE_DIR}}/thirdparty/zstd/lib/common/*.c"
  "${{CMAKE_CURRENT_SOURCE_DIR}}/thirdparty/zstd/lib/compress/*.c"
  "${{CMAKE_CURRENT_SOURCE_DIR}}/thirdparty/zstd/lib/decompress/*.c")
add_library(libzstd_static STATIC ${{JC2_ZSTD_C}})
target_compile_definitions(libzstd_static PRIVATE ZSTD_DISABLE_ASM)
target_include_directories(libzstd_static PUBLIC "${{CMAKE_CURRENT_SOURCE_DIR}}/thirdparty/zstd/lib")

add_subdirectory("${{CMAKE_CURRENT_SOURCE_DIR}}/XenosRecomp" "${{CMAKE_BINARY_DIR}}/XenosRecomp")

target_compile_features(XenosRecomp PRIVATE cxx_std_20)
target_compile_definitions(XenosRecomp PRIVATE TIMESHIFT_RECOMP)
target_compile_options(XenosRecomp PRIVATE -UNDEBUG)
'''
    (src_root / 'CMakeLists.txt').write_text(cmake_txt, encoding='utf-8', newline='\n')

    print('Configuring JC2 XenosRecomp with clang++...', flush=True)
    cfg = subprocess.run(
        ['cmake', '-S', str(src_root), '-B', str(build_root), '-DCMAKE_CXX_COMPILER=clang++', '-DCMAKE_BUILD_TYPE=Release'],
        capture_output=True, text=True,
    )
    if cfg.returncode != 0:
        print(cfg.stdout, file=sys.stderr)
        print(cfg.stderr, file=sys.stderr)
        sys.exit(cfg.returncode)

    print('Building XenosRecomp...', flush=True)
    bld = subprocess.run(
        ['cmake', '--build', str(build_root), '--target', 'XenosRecomp', '-j4'],
        capture_output=True, text=True,
    )
    if bld.returncode != 0:
        print(bld.stdout, file=sys.stderr)
        print(bld.stderr, file=sys.stderr)
        sys.exit(bld.returncode)

    exe = build_root / 'XenosRecomp/XenosRecomp'
    if not exe.exists():
        raise AssertionError(f'Missing built XenosRecomp binary: {exe}')
    return exe, common_h


def run_xenos_recomp(exe: Path, common_h: Path, bundle_path: Path) -> tuple[Path, Path, Path]:
    shaders_dir = ROOT / 'build/shaders'
    in_dir = shaders_dir / 'in'
    spirv_dir = shaders_dir / 'spirv'
    hlsl_dir = shaders_dir / 'hlsl'
    cache_cpp = shaders_dir / 'shader_cache.cpp'
    log_path = shaders_dir / 'xenos_all.log'

    for d in (spirv_dir, hlsl_dir):
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True, exist_ok=True)
    in_dir.mkdir(parents=True, exist_ok=True)

    staged = in_dir / bundle_path.name
    if staged.is_symlink() or staged.exists():
        staged.unlink()
    staged.symlink_to(bundle_path)

    env = dict(os.environ)
    env.pop('BANJO_HLSL_OVERRIDE', None)
    env.pop('BANJO_HLSL_DUMP_ONLY', None)
    env['BANJO_DEKO3D_SPIRV_DIR'] = str(spirv_dir)

    print(f'Translating all containers from {bundle_path.name}...', flush=True)
    t0 = time.monotonic()
    res = subprocess.run(
        [str(exe), str(in_dir), str(cache_cpp), str(common_h), str(hlsl_dir)],
        env=env, capture_output=True, text=True,
    )
    log_text = res.stdout + ('\n' + res.stderr if res.stderr else '')
    log_path.write_text(log_text, encoding='utf-8')
    if res.returncode != 0:
        print(f'ERROR: XenosRecomp exited with {res.returncode}. Tail of log:', file=sys.stderr)
        print('\n'.join(log_text.splitlines()[-30:]), file=sys.stderr)
        sys.exit(res.returncode)

    fails = sorted(spirv_dir.glob('*.fail'))
    if fails:
        raise AssertionError(f'XenosRecomp reported DXC deko3d failures: {[f.name for f in fails]}')

    spvs = sorted(spirv_dir.glob('*.spv'))
    vs_cnt = sum(1 for p in spvs if p.name.startswith('vs_'))
    ps_cnt = sum(1 for p in spvs if p.name.startswith('ps_'))
    print(f'XenosRecomp complete in {time.monotonic() - t0:.2f}s: {len(spvs)} SPV ({vs_cnt} VS, {ps_cnt} PS)', flush=True)
    return cache_cpp, spirv_dir, log_path


def compile_deko_shaders(spirv_dir: Path, spirv_cross: Path, deko3d_glsl_py: Path, uam_host: Path) -> tuple[Path, Path, Path]:
    spec = importlib.util.spec_from_file_location('deko3d_glsl', deko3d_glsl_py)
    converter = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(converter)

    out = ROOT / 'build/shaders/deko'
    for sub in ('vk', 'glsl', 'dksh', 'logs'):
        d = out / sub
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True, exist_ok=True)

    rows = []
    started = time.monotonic()
    spvs = sorted(spirv_dir.glob('*.spv'))
    print(f'Compiling {len(spvs)} shaders via spirv-cross -> deko3d_glsl -> uam-host...', flush=True)
    for idx, source in enumerate(spvs, 1):
        stage = 'geom' if source.name.startswith('gs_') else ('vert' if source.name.startswith('vs_') else 'frag')
        stem = source.stem
        vk = out / 'vk' / f'{stem}.glsl'
        glsl = out / 'glsl' / f'{stem}.glsl'
        dksh = out / 'dksh' / f'{stem}.dksh'
        row = dict(shader=source.name, stage=stage, input_sha256=sha256_file(source), success=False)
        try:
            r1 = subprocess.run(
                [str(spirv_cross), str(source), '--version', '460', '--vulkan-semantics', '--relax-nan-checks', '--output', str(vk)],
                capture_output=True, text=True, timeout=30,
            )
            if r1.returncode:
                raise ValueError('SPIRV-Cross: ' + r1.stdout + r1.stderr)
            text, _ = converter.convert(vk.read_text(encoding='utf-8'), stage, converter.DEFAULT_UBO_MAP, 'handle')
            glsl.write_text(text, encoding='utf-8', newline='\n')
            # uam-host is not reentrant: run sequentially one process per shader
            r2 = subprocess.run(
                [str(uam_host), '-s', stage, '-o', str(dksh), str(glsl)],
                capture_output=True, text=True, timeout=30,
            )
            log = r2.stdout + r2.stderr
            (out / 'logs' / f'{stem}.txt').write_text(log, encoding='utf-8')
            if r2.returncode or not dksh.exists():
                raise ValueError('uam: ' + log)
            data = dksh.read_bytes()
            if data[:4] != b'DKSH':
                raise ValueError('Invalid native DKSH magic')
            row.update(success=True, dksh_bytes=len(data), dksh_sha256=hashlib.sha256(data).hexdigest())
        except Exception as err:
            row['error'] = str(err)[:1200]
        rows.append(row)
        if not row['success'] or idx % 100 == 0 or idx == len(spvs):
            status = 'PASS' if row['success'] else row['error'].splitlines()[0]
            print(f'  [{idx}/{len(spvs)}] {stem}: {status}', flush=True)

    passed = sum(r['success'] for r in rows)
    elapsed = time.monotonic() - started
    report = dict(
        success=all(r['success'] for r in rows),
        inputs=len(rows),
        passed=passed,
        elapsed_seconds=round(elapsed, 2),
        rows=rows,
    )
    report_path = out / 'report.json'
    report_path.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'Deko3D shader compilation: {passed}/{len(rows)} PASS in {elapsed:.2f}s', flush=True)
    if not report['success']:
        sys.exit(1)
    return out / 'glsl', out / 'dksh', report_path


def emit_switch_spirv_cache(cache_cpp: Path, out_dir: Path, expected_count: int) -> Path:
    text = cache_cpp.read_text(encoding='utf-8')
    entry_count = int(re.search(r'g_shaderCacheEntryCount\s*=\s*(\d+)', text)[1])
    if entry_count != expected_count:
        raise AssertionError(f'Cache entry count {entry_count} != SPIR-V count {expected_count}')

    keys = re.findall(r'^\s*\{ 0x([0-9A-Fa-f]+),', text.split('};', 1)[0], re.M)
    if len(keys) != entry_count or len(set(keys)) != entry_count:
        raise AssertionError('Duplicate or missing shader keys in shader_cache.cpp')
    if [int(k, 16) for k in keys] != sorted(int(k, 16) for k in keys):
        raise AssertionError('Shader keys are not sorted')

    out_dir.mkdir(parents=True, exist_ok=True)
    zst_path = out_dir / 'spirv_cache.zst'
    for stage in ('Dxil', 'Spirv'):
        match = re.search(r'const uint8_t g_compressed' + stage + r'Cache\[\]\s*=\s*\{(.*?)\};', text, re.S)
        if not match:
            if stage == 'Dxil' and 'g_dxilCache' not in text:
                continue
            raise ValueError(f'Missing {stage} cache array')
        blob = bytes(int(v) for v in match[1].replace('\n', '').split(',') if v.strip())
        count = int(re.search(r'g_' + stage.lower() + r'CacheCompressedSize\s*=\s*(\d+)', text)[1])
        if stage == 'Dxil':
            assert count == 0
            continue
        assert len(blob) == count
        zst_path.write_bytes(blob)
        asm = (
            '__asm__(".section .rodata.jc2_renut_spirv,\\"a\\"\\n"\n'
            '        ".global g_compressedSpirvCache\\n"\n'
            '        ".type g_compressedSpirvCache, %object\\n"\n'
            '        ".balign 16\\n"\n'
            '        "g_compressedSpirvCache:\\n"\n'
            f'        ".incbin \\"{zst_path.as_posix()}\\"\\n"\n'
            '        ".size g_compressedSpirvCache, .-g_compressedSpirvCache\\n"\n'
            '        ".previous\\n");'
        )
        text = text[:match.start()] + asm + text[match.end():]

    (out_dir / 'shader_cache_switch.cpp').write_text(text, encoding='utf-8', newline='\n')
    return zst_path


def emit_bdkg_package(glsl_dir: Path, out_dir: Path, expected_count: int) -> Path:
    library = c.util.find_library('zstd')
    if not library:
        raise RuntimeError('libzstd not found in WSL environment')
    zstd = c.CDLL(library)

    def bind(name, restype, argtypes):
        fn = getattr(zstd, name)
        fn.restype = restype
        fn.argtypes = argtypes
        return fn

    create_c = bind('ZSTD_createCCtx', c.c_void_p, [])
    create_d = bind('ZSTD_createDCtx', c.c_void_p, [])
    free_c = bind('ZSTD_freeCCtx', c.c_size_t, [c.c_void_p])
    free_d = bind('ZSTD_freeDCtx', c.c_size_t, [c.c_void_p])
    bound = bind('ZSTD_compressBound', c.c_size_t, [c.c_size_t])
    compress = bind('ZSTD_compressCCtx', c.c_size_t, [c.c_void_p, c.c_void_p, c.c_size_t, c.c_void_p, c.c_size_t, c.c_int])
    decompress = bind('ZSTD_decompressDCtx', c.c_size_t, [c.c_void_p, c.c_void_p, c.c_size_t, c.c_void_p, c.c_size_t])
    is_error = bind('ZSTD_isError', c.c_uint, [c.c_size_t])
    error_name = bind('ZSTD_getErrorName', c.c_char_p, [c.c_size_t])

    sources = sorted(glsl_dir.glob('*.glsl'), key=lambda p: int(p.stem[3:], 16))
    if len(sources) != expected_count:
        raise AssertionError(f'GLSL count {len(sources)} != {expected_count}')

    enc, dec = create_c(), create_d()
    if not enc or not dec:
        raise MemoryError('zstd context allocation failed')

    entries = []
    payload = bytearray()
    try:
        for path in sources:
            if not re.fullmatch(r'(vs|ps)_[0-9A-F]{16}', path.stem):
                raise ValueError(f'Invalid shader stem: {path.stem}')
            data = path.read_bytes()
            target = c.create_string_buffer(bound(len(data)))
            sz = compress(enc, target, len(target), data, len(data), 3)
            if is_error(sz):
                raise ValueError(error_name(sz).decode())
            frame = target.raw[:sz]
            decoded = c.create_string_buffer(len(data))
            dec_sz = decompress(dec, decoded, len(data), frame, len(frame))
            if is_error(dec_sz) or dec_sz != len(data) or decoded.raw != data:
                raise ValueError(f'Round-trip verify failed for {path.name}')
            mask = [0] * 8
            for m in re.finditer(rb'#define SPIRV_CROSS_CONSTANT_ID_(\d+) ', data):
                ident = int(m[1])
                if 1000 <= ident < 1256:
                    mask[(ident - 1000) // 32] |= 1 << ((ident - 1000) % 32)
            entries.append((int(path.stem[3:], 16), len(payload), len(frame), len(data), 0 if path.stem.startswith('vs_') else 4, *mask))
            payload += frame
            payload += bytes(-len(payload) % 8)
    finally:
        free_c(enc)
        free_d(dec)

    if any(a[0] >= b[0] for a, b in zip(entries, entries[1:])):
        raise ValueError('Duplicate or unsorted GLSL hashes')

    table_off = 32
    data_off = table_off + 56 * len(entries)
    pkg = bytearray(struct.pack('<4s7I', b'BDKG', 1, len(entries), 0, table_off, data_off, 0, 0))
    for e in entries:
        pkg += struct.pack('<Q12I', *e)
    pkg += payload

    pkg_path = out_dir / 'deko3d_glsl.bin'
    tmp_path = pkg_path.with_suffix('.bin.tmp')
    tmp_path.write_bytes(pkg)
    tmp_path.replace(pkg_path)

    cpp = f'''// Generated JC2 deko3d GLSL package. Build data; do not publish.
#include <cstddef>
__asm__(".section .rodata.jc2_deko3d_glsl,\\"a\\"\\n"
        ".global g_deko3dGlslPackage\\n"
        ".type g_deko3dGlslPackage, %object\\n"
        ".balign 16\\n"
        "g_deko3dGlslPackage:\\n"
        ".incbin \\"{pkg_path.as_posix()}\\"\\n"
        ".size g_deko3dGlslPackage, .-g_deko3dGlslPackage\\n"
        ".previous\\n");
extern const size_t g_deko3dGlslPackageSize = {len(pkg)};
'''
    (out_dir / 'deko3d_glsl_switch.cpp').write_text(cpp, encoding='utf-8', newline='\n')
    return pkg_path


def emit_bdkc_cache(glsl_dir: Path, dksh_dir: Path, out_dir: Path, expected_count: int) -> tuple[Path, int, int]:
    dksh_pool = {p.stem.upper(): p for p in dksh_dir.glob('*.dksh')}
    records = {}
    processed = 0
    for p in sorted(glsl_dir.glob('*.glsl')):
        text = p.read_text(encoding='utf-8').replace('\r\n', '\n')
        key = fnv1a64(text.encode('utf-8'))
        stem = p.stem.upper()
        if stem not in dksh_pool:
            raise AssertionError(f'Missing DKSH for {stem}')
        dksh_bytes = dksh_pool[stem].read_bytes()
        assert dksh_bytes[:4] == b'DKSH'
        if key in records:
            if records[key] != dksh_bytes:
                raise AssertionError(f'FNV1a-64 collision with differing DKSH at 0x{key:016X} for {stem}')
            processed += 1
            continue
        records[key] = dksh_bytes
        processed += 1

    if processed != expected_count:
        raise AssertionError(f'BDKC processed GLSL count {processed} != {expected_count}')

    tag = b'uam110-sw8-bnx4\x00'
    header = struct.pack('<4sI16s', b'BDKC', 1, tag)
    assert len(header) == 24
    out_bytes = bytearray(header)
    for key, dksh in records.items():
        out_bytes += struct.pack('<QI', key, len(dksh))
        out_bytes += dksh

    out_path = out_dir / 'deko3d_shaders_f0.bin'
    tmp_path = out_path.with_suffix('.bin.tmp')
    tmp_path.write_bytes(out_bytes)
    tmp_path.replace(out_path)
    return out_path, processed, len(records)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--xenos-upstream')
    ap.add_argument('--dxc-root')
    ap.add_argument('--spirv-cross')
    ap.add_argument('--deko3d-glsl')
    ap.add_argument('--uam-host')
    ap.add_argument('--shader-bundle')
    ap.add_argument('--pack-only', action='store_true', help='Skip XenosRecomp/uam if existing outputs are already present')
    args = ap.parse_args()

    shaders_dir = ROOT / 'build/shaders'
    if args.pack_only:
        cache_cpp = shaders_dir / 'shader_cache.cpp'
        spirv_dir = shaders_dir / 'spirv'
        glsl_dir = shaders_dir / 'deko/glsl'
        dksh_dir = shaders_dir / 'deko/dksh'
        report_path = shaders_dir / 'deko/report.json'
        for p in (cache_cpp, spirv_dir, glsl_dir, dksh_dir, report_path):
            if not p.exists():
                print(f'ERROR: --pack-only requires existing {p}', file=sys.stderr)
                sys.exit(1)
        report = json.loads(report_path.read_text(encoding='utf-8'))
        if not report.get('success') or report.get('passed') != report.get('inputs'):
            print('ERROR: Existing report.json is not 100% passing', file=sys.stderr)
            sys.exit(1)
        spv_count = len(list(spirv_dir.glob('*.spv')))
    else:
        upstream_root = require_path(args.xenos_upstream, 'XENOS_RECOMP_UPSTREAM', 'reblue-XenosRecomp dir')
        dxc_root = require_path(args.dxc_root, 'DXC_ROOT', 'DXC host dir')
        spirv_cross = require_path(args.spirv_cross, 'SPIRV_CROSS_BIN', 'spirv-cross binary')
        deko3d_glsl_py = require_path(args.deko3d_glsl, 'DEKO3D_GLSL_PY', 'deko3d_glsl.py')
        uam_host = require_path(args.uam_host, 'UAM_HOST_BIN', 'patched uam binary')
        bundle_path = require_path(args.shader_bundle, 'JC2_SHADER_BUNDLE', 'Shaders_F.shader_bundle')

        exe, common_h = prepare_and_build_xenos_recomp(upstream_root, dxc_root)
        cache_cpp, spirv_dir, _ = run_xenos_recomp(exe, common_h, bundle_path)
        spv_count = len(list(spirv_dir.glob('*.spv')))
        glsl_dir, dksh_dir, report_path = compile_deko_shaders(spirv_dir, spirv_cross, deko3d_glsl_py, uam_host)

    renut_out = ROOT / 'build/renut-switch'
    zst_path = emit_switch_spirv_cache(cache_cpp, renut_out, spv_count)
    bdkg_path = emit_bdkg_package(glsl_dir, renut_out, spv_count)
    bdkc_path, bdkc_in, bdkc_uniq = emit_bdkc_cache(glsl_dir, dksh_dir, renut_out, spv_count)

    print('\n=== Stage 2A Shader Artifacts ===', flush=True)
    print(f'BDKC deduplicated identical GLSL: {bdkc_in} shaders -> {bdkc_uniq} unique DKSH records', flush=True)
    for p in (zst_path, bdkg_path, bdkc_path, report_path):
        print(f'{p.relative_to(ROOT)}: Size={p.stat().st_size:,} B | SHA256={sha256_file(p).upper()}', flush=True)


if __name__ == '__main__':
    main()
