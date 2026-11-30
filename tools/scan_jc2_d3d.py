#!/usr/bin/env python3
"""Scan JC2 recompiled PowerPC C++ sources to build and verify the D3D9 (XDK 2.0.9328) map."""

from pathlib import Path
import argparse
import hashlib
import json
import os
import re
import sys

ROOT = Path(__file__).resolve().parents[1]

FUNC_RE = re.compile(r'DEFINE_REX_FUNC\((sub_[0-9A-Fa-f]+)\)\s*\{(.*?)\n\}', re.S)
INSN_RE = re.compile(r'^\s*//\s+(.+?)\s*$')

# Verified XDK 2.0.9328 D3DDevice / global anchors in generated/default
DEVICE_FIELD_SPECS = [
    ('device_bytes', 24320, '821BA370', 'li r3,24320'),
    ('device_alignment', 128, '821BA370', 'li r4,128'),
    ('vd_global_device_slot_xam', 0x820006B0, '821C3A40', 'lwz r11,1712(r11)'),
    ('vd_global_device_slot_title', 0x820006B4, '821C3A40', 'lwz r11,1716(r11)'),
    ('ring', 48, '821B8088', 'stw r11,48(r31)'),
    ('ring_limit', 52, '821B8088', 'stw r10,52(r31)'),
    ('ring_guarantee', 56, '821B8088', 'stw r11,56(r31)'),
    ('blocker_poll_field', 10888, '821B9CA0', 'lwz r11,10888(r29)'),
    ('fence_completion', 10896, '821B9CA0', 'lwz r11,10896(r29)'),
    ('presentation_scratch', 10900, '821B9758', 'lwz r10,10900(r31)'),
    ('fence_tag', 10908, '821B9758', 'stw r24,10908(r31)'),
    ('swap_fence_tag', 10928, '821BAC58', 'stw r30,10928(r31)'),
    ('flags', 10940, '821BA370', 'stb r11,10940(r31)'),
    ('flags1', 10941, '821B8088', 'stb r11,10941(r31)'),
    ('flags2', 10942, '821C3A40', 'stb r11,10942(r31)'),
    ('blocker_mode', 11008, '821B9CA0', 'lwz r11,11008(r29)'),
    ('vertex_declaration', 11992, '821C4E50', 'stw r4,11992(r3)'),
    ('index_buffer', 12612, '821BF328', 'lwz r30,12612(r3)'),
    ('render_targets', 12616, '821BDB10', 'lwz r11,12616(r3)'),
    ('depth_stencil', 12632, '821BD570', 'lwz r11,12632(r3)'),
    ('stream_sources', 12636, '821C58A8', 'addi r9,r4,12636'),
    ('stream_strides', 12704, '82C761E8', 'stb r10,12704(r3)'),
    ('textures', 12720, '821C2838', 'addi r11,r4,3180'),
    ('viewport', 12824, '821BF730', 'stfs f31,12824(r31)'),
    ('scissor_rect', 12852, '821BFA38', 'stw r11,12852(r3)'),
    ('pixel_shader', 12868, '821C4A78', 'lwz r31,12868(r3)'),
    ('vertex_shader', 12872, '821C4C80', 'lwz r31,12872(r30)'),
    ('predication', 12884, '821C7390', 'stw r4,12884(r31)'),
    ('tile_count', 12924, '821C7500', 'stw r5,12924(r3)'),
    ('tile_rectangles', 12928, '821C7500', 'addi r10,r3,12924'),
    ('legacy_segment_count', 13408, '821B8418', 'lwz r11,13408(r3)'),
    ('inline_ring_end', 13652, '82C761D8', 'lwz r11,13652(r3)'),
    ('command_buffer', 13724, '821B9258', 'lwz r11,13724(r3)'),
    ('presentation_parameters', 13752, '821C3538', 'addi r3,r29,13752'),
    ('presentation_interval', 13804, '821BE6B8', 'stw r4,13804(r3)'),
    ('auto_depth', 15032, '821C3538', 'stw r4,15032(r29)'),
    ('auto_front', 15036, '821C3538', 'stw r3,15036(r29)'),
    ('auto_back', 15040, '821C3538', 'stw r5,15040(r29)'),
    ('ring_flags_tail', 15128, '821B9758', 'lwz r9,15128(r31)'),
    ('present_fence_tag', 15148, '821BAC58', 'stw r30,15148(r31)'),
    ('critical_section0', 15152, '821C3A40', 'addi r3,r3,15152'),
    ('critical_section1', 15180, '821C3A40', 'addi r3,r31,15180'),
    ('gamma_ramp', 15212, '821BAC58', 'addi r26,r31,15212'),
    ('swap_count', 16768, '821BAC58', 'stw r11,16768(r31)'),
    ('side_buffer', 16936, '821B8088', 'addi r11,r31,16936'),
    ('hardware_sentinel0', 21768, '821C3A40', 'stw r11,21768(r31)'),
    ('hardware_sentinel1', 21772, '821C3A40', 'stw r11,21772(r31)'),
    ('performance_frequency', 21796, '821C3A40', 'stfs f13,21796(r31)'),
    ('behavior_flags', 24192, '821BA370', 'stw r30,24192(r31)'),
]

# Verified XDK 2.0.9328 function roles
HOOK_SPECS = [
    # Lifecycle & Device Init
    ('Direct3D_CreateDevice', '821BA370', 'lifecycle', 'r3 adapter, r4 device_type, r5 reserved, r6 behavior_flags, r7 presentation_parameters, r8 out_device', 'li r3,24320'),
    ('CDevice_Initialize', '821C3A40', 'lifecycle', 'r3 device, r4 presentation_parameters', '__imp__VdIsHSIOTrainingSucceeded'),
    ('CDevice_InitializeEngines', '821C3938', 'lifecycle', 'r3 device', '__imp__VdInitializeEngines'),
    ('InitializeRingBuffer', '821B9758', 'lifecycle', 'r3 device, r4 ring_params', '__imp__VdInitializeRingBuffer'),
    ('InitializePresentation', '821C3538', 'lifecycle', 'r3 device, r4 presentation_parameters', '__imp__VdQueryVideoMode'),
    ('InitializeApiState', '821D5C10', 'lifecycle', 'r3 device', 'std r9,12000(r3)'),
    ('ReleaseDevice', '821B9DC8', 'lifecycle', 'r3 device -> refcount/free', 'lwz r11,60(r3)'),
    ('CDevice_Shutdown', '821C3D28', 'lifecycle', 'r3 device', '__imp__VdShutdownEngines'),

    # Ring & Fence
    ('KickOff', '821B93E0', 'ring', 'r3 device -> returns ring cursor', 'lwz r11,10908(r31)'),
    ('KickOffSegment', '821B9258', 'ring', 'r3 device', 'lwz r11,13724(r3)'),
    ('NewRingSegment', '821B8E58', 'ring', 'r3 device, r4 dword_request', '__imp__KfAcquireSpinLock'),
    ('BeginRingBig', '821B9610', 'ring', 'r3 device, r4 dword_count -> ring cursor', 'cmplw cr6,r11,r10'),
    ('RingBufferDeviceAllocate', '821B8D68', 'ring', 'r3 device, r4 flags, r5 byte_size_ptr, r6 alignment', 'lwz r7,15128(r3)'),
    ('AllocateInlineData', '821B8F38', 'ring', 'r3 device, r4 dword_count, r5 alignment', 'lwz r11,13408(r3)'),
    ('BlockOnFence', '821B8418', 'fence', 'r3 device, r4 fence, r5 blocker_type, r6 context_ptr, r7 no_kick_flag', 'lwz r11,10896(r3)'),
    ('CBlocker_Check', '821B9CA0', 'fence', 'r3 blocker -> returns non-zero on progress/timeout', 'lwz r11,10888(r29)'),
    ('CBlocker_WatchdogDiag', '821C3168', 'fence', 'r3 device -> 5000ms GPU hang dump', '__imp__DbgPrint'),
    ('IsFencePending', '821B9518', 'fence', 'r3 fence (uses VdGlobalDevice)', 'lwz r11,1712(r11)'),
    ('InsertFence', '821B94E0', 'fence', 'r3 device -> returns fence', 'stw r31,10928(r3)'),
    ('InsertCallback', '821B9700', 'callback', 'r3 device, r4 type, r5 callback, r6 context', 'sub_821B9018(ctx, base)'),
    ('BlockUntilIdle', '821B9688', 'fence', 'r3 device', 'li r10,1480'),

    # Presentation
    ('Swap', '821BAC58', 'present', 'r3 device, r4 front_texture, r5 presentation_parameters', '__imp__VdSwap'),
    ('SynchronizeToPresentationInterval', '821BA828', 'present', 'r3 device, r4 immediate_flag', 'lwz r11,13804(r31)'),

    # Draw, Clear, Resolve, Tiling
    ('DrawVertices', '82C76C38', 'draw', 'r3 device, r4 primitive, r5 start_vertex, r6 vertex_count', 'ld r4,0(r3)'),
    ('DrawIndexedVertices', '82C77028', 'draw', 'r3 device, r4 primitive, r5 base_vertex, r6 start_index, r7 index_count', 'ld r4,0(r3)'),
    ('BeginVertices', '82C761E8', 'draw', 'r3 device, r4 primitive, r5 vertex_count, r6 stride -> writable vertex ptr', 'stb r10,12704(r3)'),
    ('DrawIndexedVerticesUP', '82C76B98', 'draw', 'r3 device, r4 prim, r5 min_vtx, r6 num_vtx, r7 prim_count, r8 idx_data, r9 idx_fmt, r10 vtx_data, sp+84 stride', 'stw r11,84(r1)'),
    ('ClearF', '821D88F0', 'clear', 'r3 device, r4 flags, r5 rect, r6 color_vec, f1 depth, r8 stencil', 'lwz r11,12620(r3)'),
    ('Clear', '821D8A18', 'clear', 'r3 device, r4 count, r5 rects, r6 flags, r7 color_argb, f1 depth, r9 stencil', 'sub_821D88F0(ctx, base)'),
    ('Resolve', '821CFDE8', 'resolve', 'r3 device, r4 flags, r5 src_rect, r6 texture, r7 dst_pt, r8 level, r9 slice, r10 clear_color, f1 depth, sp+92 stencil, sp+100 params', 'lwz r6,460(r1)'),
    ('BeginTiling', '821C7500', 'tiling', 'r3 device, r4 flags, r5 tile_count, r6 rects, r7 clear_color, f1 depth, r9 stencil', 'stw r5,12924(r3)'),
    ('EndTiling', '821C7B60', 'tiling', 'r3 device, r4 resolve_flags, r5 rects, r6 dst_tex, r7 clear_color, f1 depth, r9 stencil, r10 params', 'sub_821CFDE8(ctx, base)'),
    ('SetPredication', '821C7390', 'tiling', 'r3 device, r4 tile_mask', 'stw r4,12884(r31)'),

    # Shaders, Declarations, Resource Cleanup, State Setters
    ('XGRegisterVertexShader', '821C5368', 'shader', 'r3 vertex_shader, r4 physical_part', 'stw r30,32(r31)'),
    ('XGSetVertexShaderHeader', '821C5328', 'shader', 'r3 vertex_shader_hdr, r4 byte_size?, r5 src_container', 'li r5,872'),
    ('XGRegisterPixelShader', '821C4A40', 'shader', 'r3 pixel_shader, r4 physical_part', 'stw r4,24(r3)'),
    ('XGSetPixelShaderHeader', '821C52F0', 'shader', 'r3 pixel_shader_hdr, r4 ?, r5 src_container', 'sub_82C71EE8(ctx, base)'),
    ('XGSetVertexDeclaration', '821C4E68', 'shader', 'r3 elements, r4 out_decl', 'cmplwi cr6,r11,255'),
    ('D3DResource_Destroy', '821C61E0', 'resource', 'r3 resource -> blocks and frees D3D object', 'clrlwi r10,r11,28'),
    ('D3DResource_Release', '821C6748', 'resource', 'r3 resource -> atomic dec ref, calls D3DResource_Destroy on 0', 'sub_821C61E0(ctx, base)'),
    ('SetVertexDeclaration', '821C4E50', 'state', 'r3 device, r4 decl', 'stw r4,11992(r3)'),
    ('SetIndices', '821BF328', 'state', 'r3 device, r4 index_buffer', 'lwz r30,12612(r3)'),
    ('SetStreamSource', '821BF208', 'state', 'r3 device, r4 stream, r5 vb, r6 offset, r7 stride', 'addi r11,r29,3159'),
    ('SetTexture', '821C2838', 'state', 'r3 device, r4 sampler, r5 tex', 'addi r11,r4,3180'),
    ('SetPixelShader', '821C4A78', 'state', 'r3 device, r4 pixel_shader', 'lwz r31,12868(r3)'),
    ('SetVertexShader', '821C4C80', 'state', 'r3 device, r4 vertex_shader', 'lwz r31,12872(r30)'),
    ('SetViewport', '821BF730', 'state', 'r3 device, f1..f6 viewport', 'stfs f31,12824(r31)'),
    ('SetScissorRect', '821BFA38', 'state', 'r3 device, r4 rect', 'stw r11,12852(r3)'),
]

STRIPPED_OR_UNMAPPED = {
    'DrawVerticesUP': 'Not linked into JC2; JC2 uses BeginVertices (0x82C761E8), DrawVertices (0x82C76C38), DrawIndexedVertices (0x82C77028), and DrawIndexedVerticesUP (0x82C76B98).',
    'D3DDevice_CreatePixelShader': 'JC2 constructs shaders from ADF bundle via XGSetPixelShaderHeader (0x821C52F0) + XGRegisterPixelShader (0x821C4A40).',
    'D3DDevice_CreateVertexDeclaration': 'JC2 builds declarations via XGSetVertexDeclaration (0x821C4E68) in sub_82891718.',
}


def load_functions(gen_dir: Path) -> dict[str, tuple[str, list[str], str]]:
    funcs: dict[str, tuple[str, list[str], str]] = {}
    for p in sorted(gen_dir.glob('jc2_recomp.*.cpp'), key=lambda q: int(q.stem.split('.')[-1])):
        txt = p.read_text(encoding='utf-8', errors='replace')
        for m in FUNC_RE.finditer(txt):
            sym, body = m.group(1), m.group(2)
            insns = [im.group(1) for ln in body.splitlines() if (im := INSN_RE.match(ln))]
            funcs[sym] = (p.name, insns, body)
    return funcs


def build_profile(gen_dir: Path) -> dict:
    funcs = load_functions(gen_dir)
    if not funcs:
        raise RuntimeError(f'No recompiled functions found in {gen_dir}')

    fields = []
    for name, value, addr_hex, expected in DEVICE_FIELD_SPECS:
        sym = f'sub_{addr_hex}'
        if sym not in funcs:
            raise AssertionError(f'Missing evidence function {sym} for field {name}')
        fname, insns, body = funcs[sym]
        if expected not in insns and expected not in body:
            raise AssertionError(f'Field {name}: "{expected}" not found in {sym} ({fname})')
        fields.append({
            'name': name,
            'value': value,
            'evidence_function': f'0x{addr_hex}',
            'source_file': fname,
            'evidence_instruction': expected,
            'runtime_verified': False,
        })

    hooks = []
    for role, addr_hex, cat, abi, evidence in HOOK_SPECS:
        sym = f'sub_{addr_hex}'
        if sym not in funcs:
            raise AssertionError(f'Missing hook function {sym} for {role}')
        fname, insns, body = funcs[sym]
        if evidence not in insns and evidence not in body:
            raise AssertionError(f'Hook {role} ({sym}): "{evidence}" not found in {fname}')
        hooks.append({
            'role': role,
            'category': cat,
            'address': f'0x{addr_hex}',
            'symbol': sym,
            'source_file': fname,
            'abi': abi,
            'evidence_instruction': evidence,
            'instruction_count': len(insns),
            'source_sha256': hashlib.sha256(body.encode('utf-8')).hexdigest(),
            'status': 'verified_static',
            'runtime_verified': False,
        })

    for role, resolution in STRIPPED_OR_UNMAPPED.items():
        hooks.append({
            'role': role,
            'category': 'unmapped',
            'address': None,
            'status': 'not_present_in_binary',
            'resolution': resolution,
            'runtime_verified': False,
        })

    return {
        'schema_version': 1,
        'title': 'Just Cause 2 (534307E7)',
        'xdk_version': '2.0.9328',
        'verification_scope': 'Static audit against recompiled PowerPC C++ sources in generated/default; runtime hooks pending Stage 2B.',
        'total_functions_scanned': len(funcs),
        'device_fields': fields,
        'hooks': hooks,
    }


def verify_profile(gen_dir: Path, profile_path: Path) -> None:
    profile = json.loads(profile_path.read_text(encoding='utf-8'))
    funcs = load_functions(gen_dir)

    for fld in profile['device_fields']:
        sym = 'sub_' + fld['evidence_function'].removeprefix('0x')
        if sym not in funcs:
            raise AssertionError(f'Missing field evidence function {sym}')
        _, insns, body = funcs[sym]
        ev = fld['evidence_instruction']
        if ev not in insns and ev not in body:
            raise AssertionError(f'Field anchor mismatch for {fld["name"]} in {sym}: {ev}')

    for hk in profile['hooks']:
        if hk.get('status') != 'verified_static':
            continue
        sym = hk['symbol']
        if sym not in funcs:
            raise AssertionError(f'Missing hook {sym} ({hk["role"]})')
        _, insns, body = funcs[sym]
        ev = hk['evidence_instruction']
        if ev not in insns and ev not in body:
            raise AssertionError(f'Hook evidence mismatch for {hk["role"]} ({sym}): {ev}')
        if len(insns) != hk['instruction_count']:
            raise AssertionError(f'Hook instruction count mismatch for {hk["role"]} ({sym})')
        if hashlib.sha256(body.encode('utf-8')).hexdigest() != hk['source_sha256']:
            raise AssertionError(f'Hook source hash mismatch for {hk["role"]} ({sym})')

    verified_hooks = sum(1 for h in profile['hooks'] if h.get('status') == 'verified_static')
    unmapped_hooks = sum(1 for h in profile['hooks'] if h.get('status') != 'verified_static')
    print(f'VERIFY PASS: {len(profile["device_fields"])} device fields, {verified_hooks} verified hooks ({unmapped_hooks} documented unmapped), 0 mismatches.')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--generated-dir', type=Path, default=Path(os.environ.get('JC2_GENERATED_DIR', str(ROOT / 'generated/default'))))
    ap.add_argument('--profile', type=Path, default=ROOT / 'adapter/jc2_d3d9328_profile.json')
    ap.add_argument('--write', action='store_true', help='Generate and write profile JSON')
    ap.add_argument('--verify', action='store_true', help='Verify profile JSON against generated sources')
    args = ap.parse_args()

    if not args.write and not args.verify:
        args.write = True
        args.verify = True

    gen_dir = args.generated_dir.resolve()
    if not gen_dir.exists():
        print(f'ERROR: generated dir not found: {gen_dir}', file=sys.stderr)
        sys.exit(1)

    if args.write:
        args.profile.parent.mkdir(parents=True, exist_ok=True)
        prof = build_profile(gen_dir)
        args.profile.write_text(json.dumps(prof, indent=2) + '\n', encoding='utf-8', newline='\n')
        print(f'Wrote {args.profile} ({len(prof["device_fields"])} fields, {len(prof["hooks"])} hooks)')

    if args.verify:
        verify_profile(gen_dir, args.profile)


if __name__ == '__main__':
    main()
