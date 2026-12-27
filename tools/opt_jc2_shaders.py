#!/usr/bin/env python3
"""Optimize JC2 Deko3D GLSL shaders (including vs_7E0105608F89A307 loop transform),
compile all 807 DKSH binaries via uam-host, and repackage BDKG/BDKC caches.
"""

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
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DEKO_DIR = ROOT / 'build/shaders/deko'
GLSL_DIR = DEKO_DIR / 'glsl'
GLSL_RAW_DIR = DEKO_DIR / 'glsl_raw'
GLSL_PREOPT_DIR = DEKO_DIR / 'glsl_preopt'
DKSH_DIR = DEKO_DIR / 'dksh'
LOGS_DIR = DEKO_DIR / 'logs'

RENUT_UPSTREAM = Path(os.environ.get('RENUT_UPSTREAM_DIR', str(ROOT.parent / 'timeshift-nx/upstream/sa2-nx/app')))
GLSL_OPT_PY = RENUT_UPSTREAM.parent / 'tools/deko3d_glsl_opt.py' if (RENUT_UPSTREAM.parent / 'tools/deko3d_glsl_opt.py').exists() else ROOT.parent / 'timeshift-nx/upstream/sa2-nx/tools/deko3d_glsl_opt.py'
UAM_HOST = Path(os.environ.get('UAM_HOST_BIN', str(ROOT.parent / 'timeshift-nx/build/uam-host/uam')))

# Deliberately omit scale1, fragscale, and nullps so resolution scaling stays enabled.
OPT_PASSES = (
    'alpha,tess,bonerow,vszero,vsout,pszero,pred,predmul,sext,bool01,sel,'
    'alphamask,earlyhoist,ifmerge,dowhile,selsame,deadcomp,guardsel,lightbranch,'
    'txq,earlyz,gpr32,bonesel,aw4'
)


def dksh_stats(path: Path) -> tuple[int, int, int, int]:
    data = path.read_bytes()
    magic, _hdr_sz, _ctrl_sz, code_sz, prog_off, _num_prog = struct.unpack_from('<4sIIIII', data, 0)
    if magic != b'DKSH':
        raise ValueError(f'Invalid DKSH magic in {path}')
    _ptype, _entry, ngprs, _cb_off, _cb_sz, scratch = struct.unpack_from('<IIIIII', data, prog_off)
    return len(data), code_sz, ngprs, scratch


_SWZ_RE = re.compile(r'^\.[xyzw]{1,4}')
_UBO_V_RHS_RE = re.compile(
    r'^(?:vec4\()?\s*g_UboVertex\.v\[(\d+)u\](?:\.[xyzw]{1,4})?\)?(?:\.[xyzw]{1,4})?$'
)


def _find_matching_paren(s: str, open_idx: int) -> int:
    depth = 0
    for i in range(open_idx, len(s)):
        c = s[i]
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
            if depth == 0:
                return i
    return -1


def _extract_ubo_v_idx(expr: str) -> int | None:
    depth = 0
    mul_idx = -1
    for i, c in enumerate(expr):
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
        elif c == '*' and depth == 0:
            mul_idx = i
    if mul_idx < 0:
        return None
    rhs = expr[mul_idx + 1:].strip()
    m = _UBO_V_RHS_RE.match(rhs)
    return int(m.group(1)) if m else None


def _swap_fma_in_expr(line: str) -> tuple[str, int]:
    swaps = 0
    i = 0
    while i < len(line):
        if line[i] != '(':
            i += 1
            continue
        c1 = _find_matching_paren(line, i)
        if c1 < 0:
            break
        sw1 = _SWZ_RE.match(line[c1 + 1:])
        end1 = c1 + 1 + (len(sw1.group(0)) if sw1 else 0)
        m_plus = re.match(r'\s*\+\s*\(', line[end1:])
        if m_plus:
            open2 = end1 + m_plus.end() - 1
            c2 = _find_matching_paren(line, open2)
            if c2 > 0:
                sw2 = _SWZ_RE.match(line[c2 + 1:])
                end2 = c2 + 1 + (len(sw2.group(0)) if sw2 else 0)
                k1 = _extract_ubo_v_idx(line[i + 1:c1])
                k2 = _extract_ubo_v_idx(line[open2 + 1:c2])
                if k1 is not None and k2 is not None and k2 == k1 + 1:
                    t1 = line[i:end1]
                    t2 = line[open2:end2]
                    line = line[:i] + t2 + line[end1:open2] + t1 + line[end2:]
                    swaps += 1
                    i += 1
                    continue
        i += 1
    return line, swaps


def fix_vs_fma_invariance(text: str) -> tuple[str, int]:
    """Swap ((A * M[k]) + (B * M[k+1])) -> ((B * M[k+1]) + (A * M[k])) on vec3/vec4 lines
    so Mesa st_glsl_to_tgsi emits MUL(B, c[k+1]) + MAD(A, c[k]) matching Xenos FMA order.
    """
    replaced = 0
    out_lines: list[str] = []
    for line in text.splitlines(keepends=True):
        s = line.lstrip()
        if s.startswith('vec4 ') or s.startswith('vec3 '):
            line, n = _swap_fma_in_expr(line)
            replaced += n
        out_lines.append(line)
    return ''.join(out_lines), replaced


PS_DOT_DIV0_RE = re.compile(
    r'clamp\(1\.0 / (dot\(vec4\([^()]+\)(?:\.[xyzw]{1,4})?, [^(),]+\)), ([^(),]+), ([^()]+)\)'
)


def fix_ps_water_div0(text: str) -> tuple[str, int]:
    """Guard 1.0 / dot(vec4(...), w) against zero-denominator FLT_MAX/INF blowups."""
    return PS_DOT_DIV0_RE.subn(r'clamp(1.0 / max(\1, 1e-4), \2, \3)', text)


_SCALE4_RE = re.compile(r'(\(\w+ == 4u\),\s*)3\.0,')
_SCALE6_RE = re.compile(r'(\(\w+ == 6u\),\s*)6\.0,')


def patch_handheld_res_scales(text: str) -> tuple[str, int]:
    """Repurpose renutTextureScale codes 4 (3.0 -> 0.5 = 360p) and 6 (6.0 -> 0.625 = 450p)."""
    text, n4 = _SCALE4_RE.subn(r'\g<1>0.5,', text)
    text, n6 = _SCALE6_RE.subn(r'\g<1>0.625,', text)
    return text, n4 + n6


_SHADOW_PCF4_RE = re.compile(
    r'^(?P<indent>[ \t]*)float (?P<var>_\d+) = (?P<expr>clamp\(\(clamp\([^\n]*texture\(dk_tex_b6,[^\n]+\) \* g_UboPixel\.v\[54u\]\.z\) \+ g_UboPixel\.v\[54u\]\.w, 0\.0, 1\.0\));$',
    re.M,
)


def patch_shadow_off_fast(text: str) -> tuple[str, int]:
    """Skip 4-tap PCF dk_tex_b6 shadow reads via uniform g_UboShared.v[84u].z when Shadows=Off."""
    if 'g_UboShared.v[84u].z' in text:
        return text, 0

    def repl(m: re.Match[str]) -> str:
        ind = m.group('indent')
        var = m.group('var')
        expr = m.group('expr')
        return (
            f'{ind}float {var};\n'
            f'{ind}if (g_UboShared.v[84u].z != 0u)\n'
            f'{ind}{{\n'
            f'{ind}    {var} = clamp(g_UboPixel.v[54u].z + g_UboPixel.v[54u].w, 0.0, 1.0);\n'
            f'{ind}}}\n'
            f'{ind}else\n'
            f'{ind}{{\n'
            f'{ind}    {var} = {expr};\n'
            f'{ind}}}'
        )

    return _SHADOW_PCF4_RE.subn(repl, text)


_D15_BLUR_LINE_RE = re.compile(
    r'^(?P<indent>[ \t]*)vec3 (?P<var>_\d+) = (?P<expr>\(\(\(texture\(dk_tex_b4, [^\n]+\)\.xyz);$',
    re.M,
)


def patch_postfx_d15_bypass(stem: str, text: str) -> tuple[str, int]:
    """In ps_D15CBE5C115C4519, bypass dk_tex_b4 640x360 blur sample when g_UboShared.v[84u].w != 0."""
    if stem != 'ps_D15CBE5C115C4519' or 'g_UboShared.v[84u].w' in text:
        return text, 0

    def repl(m: re.Match[str]) -> str:
        ind = m.group('indent')
        var = m.group('var')
        expr = m.group('expr')
        return (
            f'{ind}vec3 {var};\n'
            f'{ind}if (g_UboShared.v[84u].w != 0u)\n'
            f'{ind}{{\n'
            f'{ind}    {var} = _163;\n'
            f'{ind}}}\n'
            f'{ind}else\n'
            f'{ind}{{\n'
            f'{ind}    {var} = {expr};\n'
            f'{ind}}}'
        )

    return _D15_BLUR_LINE_RE.subn(repl, text)


HORIZON_HDR_PS = {
    'ps_3AFC310977636268', 'ps_B6BBE2869A465EE3',
    'ps_CA9DAB4A01F2E3F9', 'ps_EB58E42EAF497F14',
}


def fix_ps_packed_color_interp(stem: str, text: str) -> tuple[str, int]:
    """Snap packed integer+fraction vertex colors (R*0.5 + floor(B*255)) just below integer boundaries
    so perspective interpolation rounding (e.g. 126.999992) does not wrap fract() to 1.0 (magenta dots).
    """
    if '// jc2-packed-color-snap' in text:
        return text, 0
    guard = (
        '    // jc2-packed-color-snap\n'
        '    vec2 _dk_pzw = DK_IN_in_var_TEXCOORD0.zw;\n'
        '    vec2 _dk_przw = floor(_dk_pzw + vec2(0.5));\n'
        '    _dk_pzw = mix(_dk_pzw, _dk_przw, bvec2((_dk_pzw.x < _dk_przw.x) && ((_dk_przw.x - _dk_pzw.x) < 0.002), '
        '(_dk_pzw.y < _dk_przw.y) && ((_dk_przw.y - _dk_pzw.y) < 0.002)));\n'
    )
    if stem == 'ps_5B5BDD9588E39A86':
        old = (
            '    vec2 _92 = fract(DK_IN_in_var_TEXCOORD0.zw).xy;\n'
            '    vec2 _93 = _92 + _92;\n'
            '    vec4 _94 = vec4(_93.x, _93.y, 0.0, _87.w);\n'
            '    _94.z = g_UboPixel.v[255u].x * floor(DK_IN_in_var_TEXCOORD0.z);\n'
        )
        new = (
            guard
            + '    vec2 _92 = fract(_dk_pzw).xy;\n'
            + '    vec2 _93 = _92 + _92;\n'
            + '    vec4 _94 = vec4(_93.x, _93.y, 0.0, _87.w);\n'
            + '    _94.z = g_UboPixel.v[255u].x * floor(_dk_pzw.x);\n'
        )
        if old not in text:
            raise AssertionError(f'Expected packed color unpack block not found in {stem}')
        return text.replace(old, new, 1), 1
    if stem == 'ps_9A5A86783F41E9F1':
        old = (
            '    vec2 _89 = fract(DK_IN_in_var_TEXCOORD0.zw);\n'
            '    vec4 _90 = vec4(_89.x, _89.y, 0.0, vec4(0.0).w);\n'
            '    _90.z = floor(DK_IN_in_var_TEXCOORD0.z);\n'
        )
        new = (
            guard
            + '    vec2 _89 = fract(_dk_pzw);\n'
            + '    vec4 _90 = vec4(_89.x, _89.y, 0.0, vec4(0.0).w);\n'
            + '    _90.z = floor(_dk_pzw.x);\n'
        )
        if old not in text:
            raise AssertionError(f'Expected packed color unpack block not found in {stem}')
        return text.replace(old, new, 1), 1
    return text, 0


def fix_ps_hdr_sanitize(text: str) -> tuple[str, int]:
    """Guard inversesqrt(abs(...)) and sanitize NaN/INF/negative outputs to [0, 65000] on water PS."""
    if '// jc2-hdr-sanitize' in text:
        return text, 0
    changes = 0
    text, n_rsq = re.subn(r'inversesqrt\(abs\(([^()]+)\)\)', r'inversesqrt(max(abs(\1), 1e-8))', text)
    changes += n_rsq
    sanitize_stmt = (
        '    // jc2-hdr-sanitize\n'
        '    out_var_SV_Target0 = clamp(mix(out_var_SV_Target0, vec4(0.0), bvec4('
        'isnan(out_var_SV_Target0.x) || isinf(out_var_SV_Target0.x), '
        'isnan(out_var_SV_Target0.y) || isinf(out_var_SV_Target0.y), '
        'isnan(out_var_SV_Target0.z) || isinf(out_var_SV_Target0.z), '
        'isnan(out_var_SV_Target0.w) || isinf(out_var_SV_Target0.w))), vec4(0.0), vec4(65000.0));\n'
        '}\n'
    )
    stripped = text.rstrip()
    if stripped.endswith('}'):
        text = stripped[:-1] + sanitize_stmt
        changes += 1
    return text, changes


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while chunk := f.read(65536):
            h.update(chunk)
    return h.hexdigest()


def rewrite_vs_7e0105608f89a307(raw_text: str) -> str:
    lines = raw_text.splitlines()
    if len(lines) < 8900:
        raise AssertionError(f'Expected unoptimized ~8922-line vs_7E0105608F89A307, got {len(lines)} lines')

    assert 'g_UboShared.v[66u]' in lines[181], f'Unexpected L182: {lines[181]}'
    assert lines[188].strip() == 'int _432 = int(floor(_409.x));', f'Unexpected L189: {lines[188]}'
    assert lines[963].strip() == 'vec4 _1157 = vec4(_1123, _1134, _1145, _1156);', f'Unexpected L964: {lines[963]}'
    assert lines[6359].strip() == 'do', f'Unexpected L6360: {lines[6359]}'
    assert lines[6675].strip() == '} while(false);', f'Unexpected L6676: {lines[6675]}'
    assert lines[8881].strip().startswith('vec4 _8251 ='), f'Unexpected L8882: {lines[8881]}'

    helpers = (
        'uint dk_pick_uvec4(uvec4 v, uint i) { return (i == 0u) ? v.x : ((i == 1u) ? v.y : ((i == 2u) ? v.z : v.w)); }\n'
        'float dk_pick_vec4(vec4 v, uint i) { return (i == 0u) ? v.x : ((i == 1u) ? v.y : ((i == 2u) ? v.z : v.w)); }\n'
        'void dk_or_uvec4(inout uvec4 v, uint i, uint bits) {\n'
        '    if (i == 0u) v.x |= bits; else if (i == 1u) v.y |= bits; else if (i == 2u) v.z |= bits; else v.w |= bits;\n'
        '}\n'
        'uvec4 dk_memexp_win(uint i) {\n'
        '    return (i == 0u) ? g_UboShared.v[61u] : ((i == 1u) ? g_UboShared.v[62u] : ((i == 2u) ? g_UboShared.v[63u] : g_UboShared.v[64u]));\n'
        '}\n'
        'uint dk_swap_u32(uint v, uint endian) {\n'
        '    if (endian == 2u) {\n'
        '        uint b = ((v & 16711935u) << 8u) | ((v >> 8u) & 16711935u);\n'
        '        return (b << 16u) | (b >> 16u);\n'
        '    }\n'
        '    if (endian == 1u) return ((v & 16711935u) << 8u) | ((v >> 8u) & 16711935u);\n'
        '    if (endian == 3u) return (v << 16u) | (v >> 16u);\n'
        '    return v;\n'
        '}'
    )

    header = '\n'.join(lines[:181])
    orig_pick = 'uint dk_pick_uvec4(uvec4 v, uint i) { return v[i]; }'
    if orig_pick not in header:
        raise AssertionError('Expected dk_pick_uvec4 definition in header')
    header = header.replace(orig_pick, helpers, 1)

    vfetch_body = '\n'.join(lines[181:964])
    vfetch_body = vfetch_body.replace('g_UboShared.v[66u]', 'g_UboShared.v[slot_idx]')
    vfetch_body = vfetch_body.replace('int _432 = int(floor(_409.x));', 'int _432 = fetch_idx;')
    vfetch_body = re.sub(r'_219\[(_\d+)\]', r'dk_pick_vec4(_219, \1)', vfetch_body)

    memexp_body = '\n'.join(lines[6359:6676])
    memexp_body = memexp_body.replace('uint _6240 = uint(_6227);', 'uint _6240 = uint(_6227) + exp_off;')
    memexp_body = memexp_body.replace('_6215', 'exp_ea')
    memexp_body = memexp_body.replace('_1157', 'exp_val')
    memexp_body = (
        memexp_body
        .replace('_1123', 'exp_val.x')
        .replace('_1134', 'exp_val.y')
        .replace('_1145', 'exp_val.z')
        .replace('_1156', 'exp_val.w')
    )
    # Remove local uvec4 _211[4] array and replace dynamic indexing to eliminate scratch spill.
    arr_line = '        uvec4 _211[4] = uvec4[](g_UboShared.v[61u], g_UboShared.v[62u], g_UboShared.v[63u], g_UboShared.v[64u]);'
    if arr_line not in memexp_body:
        raise AssertionError('Expected _211[4] declaration in memexport block')
    memexp_body = memexp_body.replace(arr_line + '\n', '')
    memexp_body = re.sub(r'_211\[(_\d+)\]', r'dk_memexp_win(\1)', memexp_body)
    memexp_body = re.sub(
        r'^([ \t]*)_209\[(_\d+)\]\s*\|=\s*(.+);$',
        r'\1dk_or_uvec4(_209, \2, \3);',
        memexp_body,
        flags=re.M,
    )
    memexp_body = re.sub(r'_210\[(_\d+)\]', r'dk_pick_vec4(exp_val, \1)', memexp_body)
    memexp_body = re.sub(r'_209\[(_\d+)\]', r'dk_pick_uvec4(_209, \1)', memexp_body)
    memexp_body = re.sub(r'_208\[(_\d+)\]', r'dk_pick_uvec4(_208, \1)', memexp_body)

    tail = '\n'.join(lines[8881:])

    return f"""{header}
    uint dk_c0z = floatBitsToUint(g_UboVertex.v[0u].z);
    bool dk_fast = (g_UboShared.v[66u].w == 0x001A20A3u) &&
                   (g_UboShared.v[67u].w == 0x001A20A3u) &&
                   (g_UboShared.v[68u].w == 0x001A20A3u) &&
                   (g_UboShared.v[69u].w == 0x001A20A3u) &&
                   ((dk_c0z & 0x00073F07u) == 0x00001A01u) &&
                   (g_UboShared.v[66u].x == g_UboShared.v[67u].x) &&
                   (g_UboShared.v[66u].x == g_UboShared.v[68u].x) &&
                   (g_UboShared.v[66u].x == g_UboShared.v[69u].x) &&
                   (g_UboShared.v[66u].z == g_UboShared.v[67u].z) &&
                   (g_UboShared.v[66u].z == g_UboShared.v[68u].z) &&
                   (g_UboShared.v[66u].z == g_UboShared.v[69u].z) &&
                   (g_UboShared.v[62u].y == 0u);
    if (dk_fast)
    {{
        uint dk_f_off = 576u + (g_UboShared.v[66u].x * 4u);
        uint dk_slot_w = dk_pick_uvec4(g_UboShared.v[dk_f_off >> 4u], (dk_f_off >> 2u) & 3u);
        uint dk_src_base = g_UboShared.v[35u].x + (dk_slot_w & 4294967292u);
        uint dk_endian = dk_slot_w & 3u;
        int dk_stride = int(g_UboShared.v[66u].z);
        uint dk_ea_base = (floatBitsToUint(g_UboVertex.v[0u].x) & 1073741823u) * 4u;
        uvec4 dk_win0 = g_UboShared.v[61u];
        uint dk_win0_end = dk_win0.x + dk_win0.y;
        float dk_ea_lim_f = g_UboVertex.v[0u].w - 8388608.0;
        if (dk_ea_lim_f >= 0.0)
        {{
            uint dk_ea_lim = uint(dk_ea_lim_f);
            int dk_fidx0 = int(floor(_409.x));
            int dk_fidx1 = int(floor(_409.y));
            for (uint dk_k = 0u; dk_k < 8u; ++dk_k)
            {{
                uint dk_half = dk_k >> 2u;
                uint dk_j = dk_k & 3u;
                float dk_ey_f = ((dk_half == 0u) ? _377.w : _377.z) + g_UboVertex.v[0u].y - 8388608.0;
                if (dk_ey_f < 0.0) continue;
                uint dk_idx = uint(dk_ey_f) + dk_j;
                if (dk_idx >= dk_ea_lim) continue;
                uint dk_dst_ea = dk_ea_base + (dk_idx * 8u);
                if (dk_dst_ea < dk_win0.x || (dk_dst_ea + 8u) > dk_win0_end) continue;
                int dk_elem_off = (dk_j == 0u) ? int(g_UboShared.v[66u].y) : ((dk_j == 1u) ? int(g_UboShared.v[68u].y) : ((dk_j == 2u) ? int(g_UboShared.v[67u].y) : int(g_UboShared.v[69u].y)));
                int dk_fi = (dk_half == 0u) ? dk_fidx0 : dk_fidx1;
                uint dk_sw = (dk_src_base + (uint((dk_fi * dk_stride) + dk_elem_off) * 4u)) >> 2u;
                uint w0 = dk_swap_u32(g_DkAddressWindow._m0[dk_sw], dk_endian);
                uint w1 = dk_swap_u32(g_DkAddressWindow._m0[dk_sw + 1u], dk_endian);
                uint w2 = dk_swap_u32(g_DkAddressWindow._m0[dk_sw + 2u], dk_endian);
                uint w3 = dk_swap_u32(g_DkAddressWindow._m0[dk_sw + 3u], dk_endian);
                vec4 fv = vec4(float(w0), float(w1), float(w2), float(w3)) * 2.3283064365386962890625e-10;
                uvec4 qv = uvec4(ivec4(roundEven(clamp(fv, 0.0, 1.0) * 65535.0))) & 65535u;
                uint p0 = qv.x | (qv.y << 16u);
                uint p1 = qv.z | (qv.w << 16u);
                uint s0 = ((p0 >> 8u) & 16711935u) | ((p0 << 8u) & 4278255360u);
                uint s1 = ((p1 >> 8u) & 16711935u) | ((p1 << 8u) & 4278255360u);
                uint dk_dw = (dk_win0.z + (dk_dst_ea - dk_win0.x)) >> 2u;
                g_DkMemExport._m0[dk_dw] = s0;
                g_DkMemExport._m0[dk_dw + 1u] = s1;
            }}
        }}
    }}
    else
    {{
    for (uint dk_k = 0u; dk_k < 8u; ++dk_k)
    {{
        uint dk_half = dk_k >> 2u;
        uint dk_j = dk_k & 3u;
        uint slot_idx = (dk_j == 0u) ? 66u : ((dk_j == 1u) ? 68u : ((dk_j == 2u) ? 67u : 69u));
        int fetch_idx = (dk_half == 0u) ? int(floor(_409.x)) : int(floor(_409.y));
        vec4 exp_ea = (((dk_half == 0u) ? _377.wwww : _377.zzzz) * vec4(0.0, 1.0, 0.0, 0.0)) + g_UboVertex.v[0u].xyzw;
        uint exp_off = dk_j;
{vfetch_body}
        vec4 exp_val = _1157;
        float _6227;
        float _6229;
        bool _6232;
{memexp_body}
    }}
    }}
{tail}
"""


def compile_one_uam(glsl_path: Path) -> tuple[str, dict, bool]:
    stem = glsl_path.stem
    stage = 'geom' if stem.startswith('gs_') else ('vert' if stem.startswith('vs_') else 'frag')
    dksh_path = DKSH_DIR / f'{stem}.dksh'
    spv_path = ROOT / 'build/shaders/spirv' / f'{stem}.spv'
    row = dict(shader=f'{stem}.spv', stage=stage, input_sha256=sha256_file(spv_path), success=False)

    res = subprocess.run([str(UAM_HOST), '-s', stage, '-o', str(dksh_path), str(glsl_path)], capture_output=True, text=True)
    log = res.stdout + res.stderr
    fallback_used = False
    if res.returncode != 0 or not dksh_path.exists():
        # Fallback to pre-opt GLSL for that single shader if deko3d_glsl_opt broke syntax.
        pre_path = GLSL_PREOPT_DIR / glsl_path.name
        res2 = subprocess.run([str(UAM_HOST), '-s', stage, '-o', str(dksh_path), str(pre_path)], capture_output=True, text=True)
        if res2.returncode == 0 and dksh_path.exists():
            shutil.copy2(pre_path, glsl_path)
            log = f'[fallback to preopt after opt error: {log.strip()[:300]}]\n' + res2.stdout + res2.stderr
            fallback_used = True
        else:
            row['error'] = f'uam failed: {log[:800]}'
            (LOGS_DIR / f'{stem}.txt').write_text(log, encoding='utf-8')
            return stem, row, False

    (LOGS_DIR / f'{stem}.txt').write_text(log, encoding='utf-8')
    data = dksh_path.read_bytes()
    if data[:4] != b'DKSH':
        row['error'] = 'Invalid DKSH magic'
        return stem, row, False
    row.update(success=True, dksh_bytes=len(data), dksh_sha256=hashlib.sha256(data).hexdigest())
    return stem, row, fallback_used


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--only-7e', action='store_true', help='Rebuild only vs_7E0105608F89A307 and repack BDKG/BDKC')
    parser.add_argument('--fix-fma-only', action='store_true', help='Apply VS FMA invariance fix, recompile modified VS, and repack BDKG/BDKC')
    parser.add_argument('--fix-water-div0-only', action='store_true', help='Apply PS 1.0/dot div0 guard, recompile modified PS, and repack BDKG/BDKC')
    parser.add_argument('--fix-horizon-hdr', action='store_true', help='Sanitize NaN/INF/negative HDR outputs on horizon/post/water PS and repack BDKG/BDKC')
    parser.add_argument('--only-p053', action='store_true', help='Apply p053 shadow-off + postfx GLSL patches, compile DKSH, and repack BDKG/BDKC')
    args = parser.parse_args()

    for req in (GLSL_OPT_PY, UAM_HOST):
        if not req.exists():
            print(f'ERROR: missing required tool: {req}', file=sys.stderr)
            sys.exit(1)

    if args.only_p053:
        modified: list[Path] = []
        sh_cnt = 0
        d15_cnt = 0
        for p in sorted(GLSL_DIR.glob('ps_*.glsl')):
            orig = p.read_text(encoding='utf-8')
            fixed, n1 = patch_shadow_off_fast(orig)
            fixed2, n2 = patch_postfx_d15_bypass(p.stem, fixed)
            if n1 > 0 or n2 > 0:
                p.write_text(fixed2, encoding='utf-8', newline='\n')
                modified.append(p)
                sh_cnt += n1
                d15_cnt += n2
        print(f'p053 GLSL patches: shadow_off={sh_cnt}, postfx_d15={d15_cnt} ({len(modified)} files)', flush=True)
        LOGS_DIR.mkdir(parents=True, exist_ok=True)
        DKSH_DIR.mkdir(parents=True, exist_ok=True)
        rows_by_shader: dict[str, dict] = {}
        for p in modified:
            stem, row, fb = compile_one_uam(p)
            if fb or not row['success']:
                raise AssertionError(f'{stem} failed or fell back: fb={fb} row={row}')
            st = dksh_stats(DKSH_DIR / f'{stem}.dksh')
            if st[3] != 0:
                raise AssertionError(f'{stem} scratch spill after p053 fix: {st[3]}')
            rows_by_shader[row['shader']] = row
        if rows_by_shader:
            rep_path = DEKO_DIR / 'report.json'
            if rep_path.exists():
                rep = json.loads(rep_path.read_text(encoding='utf-8'))
                rep['rows'] = [rows_by_shader.get(r.get('shader', ''), r) for r in rep.get('rows', [])]
                rep_path.write_text(json.dumps(rep, indent=2) + '\n', encoding='utf-8')
            print('Repackaging BDKG / BDKC caches via build_jc2_shaders.py --pack-only...', flush=True)
            subprocess.run(['python3', str(ROOT / 'tools/build_jc2_shaders.py'), '--pack-only'], check=True)
        return

    if args.fix_fma_only:
        vs_files = sorted(GLSL_DIR.glob('vs_*.glsl'))
        modified: list[Path] = []
        total_repls = 0
        for p in vs_files:
            orig = p.read_text(encoding='utf-8')
            fixed, n = fix_vs_fma_invariance(orig)
            if n > 0:
                p.write_text(fixed, encoding='utf-8', newline='\n')
                modified.append(p)
                total_repls += n
        print(f'fix_vs_fma_invariance: {total_repls} replacements across {len(modified)} VS shaders', flush=True)
        if not modified:
            raise AssertionError('Expected VS FMA invariance matches, found 0')
        LOGS_DIR.mkdir(parents=True, exist_ok=True)
        DKSH_DIR.mkdir(parents=True, exist_ok=True)
        rows_by_shader: dict[str, dict] = {}
        for p in modified:
            stem, row, fb = compile_one_uam(p)
            if fb or not row['success']:
                raise AssertionError(f'{stem} failed or fell back: fb={fb} row={row}')
            st = dksh_stats(DKSH_DIR / f'{stem}.dksh')
            if st[3] != 0:
                raise AssertionError(f'{stem} scratch spill after FMA fix: {st[3]}')
            rows_by_shader[row['shader']] = row
        rep_path = DEKO_DIR / 'report.json'
        if rep_path.exists():
            rep = json.loads(rep_path.read_text(encoding='utf-8'))
            rep['rows'] = [rows_by_shader.get(r.get('shader', ''), r) for r in rep.get('rows', [])]
            rep_path.write_text(json.dumps(rep, indent=2) + '\n', encoding='utf-8')
        print('Repackaging BDKG / BDKC caches via build_jc2_shaders.py --pack-only...', flush=True)
        subprocess.run(['python3', str(ROOT / 'tools/build_jc2_shaders.py'), '--pack-only'], check=True)
        return

    if args.fix_horizon_hdr:
        modified: list[Path] = []
        total_repls = 0
        for stem in sorted(HORIZON_HDR_PS):
            p = GLSL_DIR / f'{stem}.glsl'
            if not p.exists():
                continue
            orig = p.read_text(encoding='utf-8')
            fixed, n = fix_ps_hdr_sanitize(orig)
            if n > 0:
                p.write_text(fixed, encoding='utf-8', newline='\n')
                modified.append(p)
                total_repls += n
        print(f'fix_ps_hdr_sanitize: {total_repls} replacements across {len(modified)} PS shaders', flush=True)
        LOGS_DIR.mkdir(parents=True, exist_ok=True)
        DKSH_DIR.mkdir(parents=True, exist_ok=True)
        rows_by_shader: dict[str, dict] = {}
        for p in modified:
            stem, row, fb = compile_one_uam(p)
            if fb or not row['success']:
                raise AssertionError(f'{stem} failed or fell back: fb={fb} row={row}')
            st = dksh_stats(DKSH_DIR / f'{stem}.dksh')
            if st[3] != 0:
                raise AssertionError(f'{stem} scratch spill after HDR sanitize fix: {st[3]}')
            rows_by_shader[row['shader']] = row
        if rows_by_shader:
            rep_path = DEKO_DIR / 'report.json'
            if rep_path.exists():
                rep = json.loads(rep_path.read_text(encoding='utf-8'))
                rep['rows'] = [rows_by_shader.get(r.get('shader', ''), r) for r in rep.get('rows', [])]
                rep_path.write_text(json.dumps(rep, indent=2) + '\n', encoding='utf-8')
            print('Repackaging BDKG / BDKC caches via build_jc2_shaders.py --pack-only...', flush=True)
            subprocess.run(['python3', str(ROOT / 'tools/build_jc2_shaders.py'), '--pack-only'], check=True)
        return

    if args.fix_water_div0_only:
        ps_files = sorted(GLSL_DIR.glob('ps_*.glsl'))
        modified: list[Path] = []
        total_repls = 0
        for p in ps_files:
            orig = p.read_text(encoding='utf-8')
            fixed, n = fix_ps_water_div0(orig)
            if n > 0:
                p.write_text(fixed, encoding='utf-8', newline='\n')
                modified.append(p)
                total_repls += n
        print(f'fix_ps_water_div0: {total_repls} replacements across {len(modified)} PS shaders', flush=True)
        if not modified:
            raise AssertionError('Expected PS 1.0/dot div0 matches, found 0')
        LOGS_DIR.mkdir(parents=True, exist_ok=True)
        DKSH_DIR.mkdir(parents=True, exist_ok=True)
        rows_by_shader: dict[str, dict] = {}
        for p in modified:
            stem, row, fb = compile_one_uam(p)
            if fb or not row['success']:
                raise AssertionError(f'{stem} failed or fell back: fb={fb} row={row}')
            st = dksh_stats(DKSH_DIR / f'{stem}.dksh')
            if st[3] != 0:
                raise AssertionError(f'{stem} scratch spill after water div0 fix: {st[3]}')
            rows_by_shader[row['shader']] = row
        rep_path = DEKO_DIR / 'report.json'
        if rep_path.exists():
            rep = json.loads(rep_path.read_text(encoding='utf-8'))
            rep['rows'] = [rows_by_shader.get(r.get('shader', ''), r) for r in rep.get('rows', [])]
            rep_path.write_text(json.dumps(rep, indent=2) + '\n', encoding='utf-8')
        print('Repackaging BDKG / BDKC caches via build_jc2_shaders.py --pack-only...', flush=True)
        subprocess.run(['python3', str(ROOT / 'tools/build_jc2_shaders.py'), '--pack-only'], check=True)
        return

    if args.only_7e:
        stem = 'vs_7E0105608F89A307'
        target_raw = GLSL_RAW_DIR / f'{stem}.glsl'
        target_pre = GLSL_PREOPT_DIR / f'{stem}.glsl'
        target_out = GLSL_DIR / f'{stem}.glsl'
        if not target_raw.exists():
            print(f'ERROR: missing raw shader {target_raw}', file=sys.stderr)
            sys.exit(1)
        orig_7e = dksh_stats(DKSH_DIR / f'{stem}.dksh') if (DKSH_DIR / f'{stem}.dksh').exists() else None
        raw_text = target_raw.read_text(encoding='utf-8')
        rewritten = rewrite_vs_7e0105608f89a307(raw_text)
        GLSL_PREOPT_DIR.mkdir(parents=True, exist_ok=True)
        target_pre.write_text(rewritten, encoding='utf-8', newline='\n')
        print(f'Rewrote {stem}.glsl: {len(raw_text.splitlines())} -> {len(rewritten.splitlines())} lines', flush=True)
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp_in = Path(tmpdir) / 'in'
            tmp_out = Path(tmpdir) / 'out'
            tmp_in.mkdir()
            tmp_out.mkdir()
            shutil.copy2(target_pre, tmp_in / f'{stem}.glsl')
            opt_res = subprocess.run(
                ['python3', str(GLSL_OPT_PY), '--in', str(tmp_in), '--out', str(tmp_out), '--passes', OPT_PASSES],
                capture_output=True, text=True,
            )
            if opt_res.returncode != 0:
                print(opt_res.stdout, file=sys.stderr)
                print(opt_res.stderr, file=sys.stderr)
                sys.exit(opt_res.returncode)
            print(opt_res.stdout.strip(), flush=True)
            shutil.copy2(tmp_out / f'{stem}.glsl', target_out)
        _s, row, fb = compile_one_uam(target_out)
        if fb or not row['success']:
            raise AssertionError(f'{stem} failed or fell back: fb={fb} row={row}')
        new_7e = dksh_stats(DKSH_DIR / f'{stem}.dksh')
        print(f'{stem} (file, code, gprs, scratch): ORIG={orig_7e} -> NEW={new_7e}', flush=True)
        assert new_7e[1] < 25000, f'{stem} code size too large: {new_7e[1]}'
        assert new_7e[2] <= 48, f'{stem} GPR count too high: {new_7e[2]}'
        assert new_7e[3] == 0, f'{stem} scratch spill: {new_7e[3]}'
        rep_path = DEKO_DIR / 'report.json'
        if rep_path.exists():
            rep = json.loads(rep_path.read_text(encoding='utf-8'))
            rep['rows'] = [row if r.get('shader') == row['shader'] else r for r in rep.get('rows', [])]
            rep_path.write_text(json.dumps(rep, indent=2) + '\n', encoding='utf-8')
        print('Repackaging BDKG / BDKC caches via build_jc2_shaders.py --pack-only...', flush=True)
        subprocess.run(['python3', str(ROOT / 'tools/build_jc2_shaders.py'), '--pack-only'], check=True)
        return

    if not GLSL_RAW_DIR.exists():
        print(f'Backing up raw GLSL {GLSL_DIR} -> {GLSL_RAW_DIR}...', flush=True)
        shutil.copytree(GLSL_DIR, GLSL_RAW_DIR)

    # Record pre-optimization DKSH baseline stats
    orig_7e = dksh_stats(DKSH_DIR / 'vs_7E0105608F89A307.dksh') if (DKSH_DIR / 'vs_7E0105608F89A307.dksh').exists() else None
    orig_total_dksh = sum(p.stat().st_size for p in DKSH_DIR.glob('*.dksh'))
    orig_scratch_cnt = sum(1 for p in DKSH_DIR.glob('*.dksh') if dksh_stats(p)[3] > 0)

    if GLSL_PREOPT_DIR.exists():
        shutil.rmtree(GLSL_PREOPT_DIR)
    shutil.copytree(GLSL_RAW_DIR, GLSL_PREOPT_DIR)

    # Rewrite vs_7E0105608F89A307.glsl into clean 8-iteration loop with 0 dynamic array indexing
    target_7e_raw = (GLSL_RAW_DIR / 'vs_7E0105608F89A307.glsl').read_text(encoding='utf-8')
    target_7e_pre = GLSL_PREOPT_DIR / 'vs_7E0105608F89A307.glsl'
    target_7e_pre.write_text(rewrite_vs_7e0105608f89a307(target_7e_raw), encoding='utf-8', newline='\n')
    print(f'Rewrote vs_7E0105608F89A307.glsl: {len(target_7e_raw.splitlines())} -> {len(target_7e_pre.read_text().splitlines())} lines', flush=True)

    # Run deko3d_glsl_opt.py into clean GLSL_DIR
    if GLSL_DIR.exists():
        shutil.rmtree(GLSL_DIR)
    GLSL_DIR.mkdir(parents=True, exist_ok=True)
    print(f'Running deko3d_glsl_opt.py ({OPT_PASSES})...', flush=True)
    opt_res = subprocess.run(
        ['python3', str(GLSL_OPT_PY), '--in', str(GLSL_PREOPT_DIR), '--out', str(GLSL_DIR), '--passes', OPT_PASSES],
        capture_output=True, text=True,
    )
    if opt_res.returncode != 0:
        print(opt_res.stdout, file=sys.stderr)
        print(opt_res.stderr, file=sys.stderr)
        sys.exit(opt_res.returncode)
    print(opt_res.stdout.strip(), flush=True)

    fma_files = 0
    fma_repls = 0
    for p in sorted(GLSL_DIR.glob('vs_*.glsl')):
        orig = p.read_text(encoding='utf-8')
        fixed, n = fix_vs_fma_invariance(orig)
        if n > 0:
            p.write_text(fixed, encoding='utf-8', newline='\n')
            fma_files += 1
            fma_repls += n
    print(f'fix_vs_fma_invariance: {fma_repls} replacements across {fma_files} VS shaders', flush=True)

    ps_div0_files = 0
    ps_div0_repls = 0
    ps_packed_files = 0
    ps_scale_files = 0
    for p in sorted(GLSL_DIR.glob('ps_*.glsl')):
        orig = p.read_text(encoding='utf-8')
        fixed, n = fix_ps_water_div0(orig)
        if n > 0:
            ps_div0_files += 1
            ps_div0_repls += n
        fixed2, n2 = fix_ps_packed_color_interp(p.stem, fixed)
        if n2 > 0:
            ps_packed_files += 1
            fixed = fixed2
        fixed3, n3 = patch_handheld_res_scales(fixed)
        if n3 > 0:
            ps_scale_files += 1
            fixed = fixed3
        fixed4, n4 = patch_shadow_off_fast(fixed)
        if n4 > 0:
            fixed = fixed4
        fixed5, n5 = patch_postfx_d15_bypass(p.stem, fixed)
        if n5 > 0:
            fixed = fixed5
        if n > 0 or n2 > 0 or n3 > 0 or n4 > 0 or n5 > 0:
            p.write_text(fixed, encoding='utf-8', newline='\n')
    print(f'fix_ps_water_div0: {ps_div0_repls} replacements across {ps_div0_files} PS shaders', flush=True)
    print(f'fix_ps_packed_color_interp: {ps_packed_files} PS shaders patched', flush=True)
    print(f'patch_handheld_res_scales: {ps_scale_files} PS shaders patched (code 4=0.5, code 6=0.625)', flush=True)
    assert ps_packed_files == 2, f'Expected 2 packed-color PS shaders, got {ps_packed_files}'

    glsl_files = sorted(GLSL_DIR.glob('*.glsl'))
    for d in (DKSH_DIR, LOGS_DIR):
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True, exist_ok=True)

    print(f'Compiling {len(glsl_files)} optimized shaders with {UAM_HOST.name} (-j4)...', flush=True)
    t0 = time.monotonic()
    rows_by_stem = {}
    fallbacks = []
    with ThreadPoolExecutor(max_workers=4) as pool:
        futs = [pool.submit(compile_one_uam, p) for p in glsl_files]
        for idx, fut in enumerate(as_completed(futs), 1):
            stem, row, fb = fut.result()
            rows_by_stem[stem] = row
            if fb:
                fallbacks.append(stem)
            if not row['success'] or idx % 200 == 0 or idx == len(glsl_files):
                status = 'PASS' if row['success'] else row.get('error', 'FAIL')[:80]
                print(f'  [{idx}/{len(glsl_files)}] {stem}: {status}', flush=True)

    rows = [rows_by_stem[p.stem] for p in glsl_files]
    passed = sum(1 for r in rows if r['success'])
    elapsed = time.monotonic() - t0
    print(f'uam compile finished in {elapsed:.2f}s: {passed}/{len(rows)} PASS (fallbacks: {len(fallbacks)}: {fallbacks[:10]})', flush=True)
    if fallbacks and len(fallbacks) > 5:
        raise AssertionError(f'Too many opt fallbacks ({len(fallbacks)}): {fallbacks}')
    if passed != len(rows):
        failed = [r for r in rows if not r['success']]
        print(f'First failure: {failed[0]}', file=sys.stderr)
        sys.exit(1)

    new_7e = dksh_stats(DKSH_DIR / 'vs_7E0105608F89A307.dksh')
    all_stats = [dksh_stats(p) for p in DKSH_DIR.glob('*.dksh')]
    new_total_dksh = sum(s[0] for s in all_stats)
    max_scratch = max(s[3] for s in all_stats)
    new_scratch_cnt = sum(1 for s in all_stats if s[3] > 0)
    print(f'vs_7E0105608F89A307 (file, code, gprs, scratch): ORIG={orig_7e} -> NEW={new_7e}', flush=True)
    print(f'Total DKSH bytes: {orig_total_dksh:,} -> {new_total_dksh:,} | shaders with scratch>0: {orig_scratch_cnt} -> {new_scratch_cnt} (max_scratch={max_scratch})', flush=True)

    assert new_7e[1] < 25000, f'vs_7E0105608F89A307 code size still too large: {new_7e[1]}'
    assert new_7e[2] <= 48, f'vs_7E0105608F89A307 GPR count still high: {new_7e[2]}'
    assert new_7e[3] <= 2048, f'vs_7E0105608F89A307 scratch still high: {new_7e[3]}'

    report = dict(
        success=True,
        inputs=len(rows),
        passed=passed,
        elapsed_seconds=round(elapsed, 2),
        opt_passes=OPT_PASSES,
        fallbacks=fallbacks,
        rows=rows,
    )
    (DEKO_DIR / 'report.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')

    print('Repackaging BDKG / BDKC caches via build_jc2_shaders.py --pack-only...', flush=True)
    subprocess.run(['python3', str(ROOT / 'tools/build_jc2_shaders.py'), '--pack-only'], check=True)


if __name__ == '__main__':
    main()
