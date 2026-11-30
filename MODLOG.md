# Just Cause 2 Switch Port (`jc2-nx`) — MODLOG

## Milestone Summary

| Part | Build / Stage | Status | Key Metrics |
|---|---|---|---|
| Part 1 | Stage 1 Boot Diagnostic (`p001-boot`) | Verified on Hardware | `jc2.nro` `100,948,165` B, `3,087` PathEngine funcs wired, 8 guest threads active, 100s uptime, 0 crashes |
| Part 2A | Stage 2A Shader Cache & D3D9 Map | Verified Offline | `807/807` (`100%`) `deko3d` `DKSH` (`4,726,668` B `BDKC` / `799` keys), `49` D3D fields + `48` hooks verified (`0` mismatches) |
| Part 2B | Stage 2B `deko3d` + Command Buffers (`p004-cmdbuf-fix`) | Verified on Hardware | `29` strong JC2 hooks (`0` foreign), `jc2.nro` `108,492,997` B, `799` DKSH + `807` GLSL loaded, `NativeSwap` #60+ active, 0 exceptions |
| Part 2B | Physical Memory Double-Offset Fix (`p005-phys-fix`) | Verified on Hardware | `jc2.nro` `90,577,093` B (`-17.9` MB), `15/15` sampled PS + `2/2` VS `hit=true` (`0` cache misses, `0` CS zero-init), `RenderThread frame #1` (`draws=3`, black frame / stalled swap), 60s uptime, 0 exceptions |
| Part 2B | Title Screen & Live Menu (`p006b-fence-fix`) | Verified on Hardware | `jc2.nro` `90,589,381` B, `NativeSwap` #2,220+ (`~30` FPS), `2,000+` cmdbufs, `15/15` PS + `9/9` VS `hit=true`, crisp Title Screen + Difficulty Menu navigable via gamepad (`START` + `A`), 0 exceptions |
| Part 3 | VTable Supplement, FPS HUD & New Game (`p007-newgame-hud`) | Verified on Hardware | `jc2.nro` `90,601,669` B, `+101` leaf funcs (`72,705` default + `2,987` pathengine), live `FPS 30.0 / GPU 4.2MS` HUD, New Game loading screens (`#3,840` swaps, `31,000+` cmdbufs, `0x828B9B80` fixed; next missing `0x82467CE8`) |

---

## Part 1 — Feasibility Recon & Stage 1 Hardware Boot (`p001-boot`, 2026-11-30)

- **Target binaries**: Xbox 360 build (XDK `2.0.9328`), `default.xex` (`16,101,376` B), `PathEngine.dll` (`1,019,904` B), `Shaders_F.shader_bundle` (`1,462,984` B), `archives_xenon/*.{arc,tab}` (`3,181.5` MB, ~`27,624` entries), `sound/fmod/*.fsb` (`480.2` MB, 5 `FSB4` banks).
- **Static Recompilation (`ReXGlue v0.10.0.0-dev`)**:
  - With 5 `[entrypoint.functions]` hints (`0x82CBAA48`, `0x82AFEAC4`, `0x82B06BD8`, `0x828DC778`, `0x82B06CF0`), both `default.xex` (`28,812` distinct `sub_*`, `214 .cpp`) and `PathEngine.dll` (`2,287` distinct `sub_*`, `16 .cpp`) recompiled cleanly (`466` files written, 1 minor branch warning).
  - Kernel/XAM import audit: `203 / 211` (`96.2%`) imports already implemented in runtime (`XMA*`, `XAudio*`, `Vd*`, `XexLoadImage`, `DbgPrint`/`sprintf`/`_vsnprintf`); remaining `8` are non-critical Xbox Live / Marketplace stubs; `9` offline `NetDll_*` stubs added in `src/jc2_app.cpp` to match `xam_net_switch.cpp`.
- **Shader Pipeline Pre-Check**:
  - `798 / 798` (`100%`) unique non-`Fog` shaders (`147` VS + `651` PS) compiled via `XenosRecomp -> spirv-cross -> deko3d_glsl -> uam` into `~4.0` MB of native `.dksh` binaries.
  - `9` VS (`merged*`) declare `DeclUsage::Fog` (`index 0`) input, which needs 1 entry added to `RENUT_VERTEX_INPUT_LOCATIONS` in Stage 2.
  - Only `1` shader (`0x7E0105608F89A307`) uses `memexport`; `0` shaders use vertex-fetch-from-memory.
- **Static `PathEngine.dll` Integration**:
  - Prefixed 73 colliding helpers (`xstart`, `__save*`/`__rest*`) in `generated/pathengine` with `pe_` (`4,703` replacements across `31` files) and renamed `ReXModule_Register` -> `PathEngine_Register` (0 symbol overlap).
  - Registered `pathengine.dll` (`0x88010000..0x880EC59C`, image `0x88000000..0x88100000`) statically inside `Jc2SwitchApp::OnPostLoadXexImage()`, avoiding POSIX `dlopen`.
- **Hardware Verification (`p001-boot` on Switch)**:
  - `jc2.elf` (`193,632,536` B, `SHA256=648D82D2512F7EEB774F08778FFA34CB0DA97CDC8B10EF874EE51DE793FFE7D1`, `72,612` `sub_82*` + `2,979` `sub_88*`).
  - `jc2.nro` (`100,948,165` B, `SHA256=095BE0EB2E24F37BB8E4A50B13CBE9156BC31BBE6FFCE9DFC1C29BD3980665B5`).
  - Launched under Title Override; ran cleanly for 100s with **0 crashes**:
    - Registered `3,087` `pathengine.dll` functions cleanly.
    - Mapped guest memory arena (`0x120010000` bytes).
    - Probed `game:\archives_xenon\` and `game:\dropzone\separate_files.{arc,tab}`.
    - Passed `NetDll_WSAStartup`, spawned **8** guest threads (`TID 4..11`), and initialized `VdSetGraphicsInterruptCallback` + `VdInitializeRingBuffer` + `VdEnableRingBufferRPtrWriteBack`, parking cleanly in GPU wait loop (`sub_821B9CA0`) as expected in headless Stage 1 mode.
- **Next (Stage 2 — First Frame & Shaders)**:
  - Copy `archives_xenon/` + `sound/` to `sdmc:/switch/jc2/game/`.
  - Map `DeclUsage::Fog` (`0`) and build full 807-shader `.dksh` cache.
  - Scan `default.xex` D3D9 ring/device/draw/present functions and wire `deko3d` (`renut_engine`) renderer.

---

## Part 2A — Stage 2A: Complete 807-Shader `deko3d` Cache & D3D9 `2.0.9328` Map (2026-11-30)

- **Complete Shader Pipeline (`tools/build_jc2_shaders.py`)**:
  - Built JC2-local `XenosRecomp` with `X(Fog, 0, 23)` added to `RENUT_VERTEX_INPUT_LOCATIONS` and `-DTIMESHIFT_RECOMP` enabled (providing `DeclUsage::Fog` interpolator `oFog0`/`iFog0` at varying location `28` while preserving `POINTCOORD` at `23` and `POINTSIZE` at `24`).
  - Translated all 899 containers in `Shaders_F.shader_bundle` (`182.93s`): **807 / 807** unique SPV shaders (`156` VS + `651` PS), **0** failures.
  - Compiled all **807 / 807 (`100%`)** through `spirv-cross -> deko3d_glsl -> uam-host` in `144.02s`.
  - Generated Switch runtime packages in `build/renut-switch/`:
    - `spirv_cache.zst` (`1,250,361` B, `SHA256=77B773D37ED17F577BDEB51C0BB846FF3B5C08A32291477A3D4897DFF8AFB770`) + `shader_cache_switch.cpp`.
    - `deko3d_glsl.bin` (`BDKG` v1, `807` entries, all round-trip verified, `2,583,688` B, `SHA256=812B9641276F91B764A76E0DE13EA5F2360E5EB76A2883B45D3C412575C9CFF4`) + `deko3d_glsl_switch.cpp`.
    - `deko3d_shaders_f0.bin` (`BDKC` v1, `799` deduplicated unique `DKSH` records from `807` shaders, `4,726,668` B, `SHA256=9EEBDB67EF29C87BF685921C41BD148F6E304C6B89ACDE9B8B82DCCF2E22239E`).
- **D3D9 `2.0.9328` Reverse-Engineering Map (`tools/scan_jc2_d3d.py` -> `adapter/jc2_d3d9328_profile.json`)**:
  - Verified **49** `D3DDevice` / global anchors against `generated/default`:
    - `device_bytes = 24320` (`align = 128`, `Direct3D_CreateDevice` `0x821BA370`), `VdGlobalDevice` IAT slots `0x820006B0` (XAM) / `0x820006B4` (Title).
    - Ring/fence block matches `2.0.6274` (`ring=48`, `blocker_poll=10888`, `fence_completion=10896`, `fence_tag=10908`, `swap_fence_tag=10928`, `flags=10940..10942`, `legacy_segment_count=13408`).
    - State snapshot block shifted `+184` (`vertex_declaration=11992`, `index_buffer=12612`, `render_targets=12616`, `depth_stencil=12632`, `stream_sources=12636`, `stream_strides=12704`, `textures=12720`, `viewport=12824`, `scissor_rect=12852`, `pixel_shader=12868`, `vertex_shader=12872`, `predication=12884`, `tile_count=12924`).
    - Presentation/tail block shifted `+224` (`inline_ring_end=13652`, `command_buffer=13724`, `presentation_parameters=13752`, `presentation_interval=13804`, `auto_depth=15032`, `auto_front=15036`, `auto_back=15040`, `present_fence_tag=15148`, `critical_section0=15152`, `critical_section1=15180`, `gamma_ramp=15212`, `swap_count=16768`, `side_buffer=16936`, `hardware_sentinel0=21768`, `hardware_sentinel1=21772`, `performance_frequency=21796`, `behavior_flags=24192`).
  - Verified **48** static hooks (`CDevice_Initialize` `0x821C3A40`, `InitializeRingBuffer` `0x821B9758`, `InitializePresentation` `0x821C3538`, `InitializeApiState` `0x821D5C10`, `ReleaseDevice` `0x821B9DC8`, `BlockOnFence` `0x821B8418` with `r7` no-kick flag, `CBlocker_Check` `0x821B9CA0`, `KickOff` `0x821B93E0`, `Swap` `0x821BAC58`, `BeginVertices` `0x82C761E8`, `DrawVertices` `0x82C76C38`, `DrawIndexedVertices` `0x82C77028`, `DrawIndexedVerticesUP` `0x82C76B98`, `ClearF` `0x821D88F0`, `Clear` `0x821D8A18`, `Resolve` `0x821CFDE8` with `sp+92`/`sp+100`, `BeginTiling` `0x821C7500`, `EndTiling` `0x821C7B60`, `SetPredication` `0x821C7390`, `XGRegisterVertexShader` `0x821C5368`, `XGRegisterPixelShader` `0x821C4A40`, `XGSetVertexDeclaration` `0x821C4E68`, `D3DResource_Destroy` `0x821C61E0`, plus state setters) and documented `3` non-present APIs (`DrawVerticesUP` stripped, shader/decl creation routed via `XG*` helpers).
- **Next (Stage 2B — `deko3d` Bringup)**:
  - Generate `adapter/jc2_device_layout.h`, link `plume` + `deko3d` + `renut_engine` + JC2 bootstrap/fence/swap/draw hooks into `p002-gpu-boot`, and deploy `jc2.nro` + `deko3d_shaders_f0.bin` to Switch (alongside `archives_xenon/` + `sound/`).

---

## Part 2B — Stage 2B: `deko3d` + Command-Buffer Bringup (`p002`..`p004`, 2026-11-30)

- **`p002-gpu-boot` (`26` hooks)**:
  - Wired `plume` (`deko3d`), `renut_engine`, `26` host shaders, and XDK `2.0.9328` adapter (`adapter/` + `integration/CMakeLists.txt`). `jc2.nro` `108,464,325` B (`SHA256=70BF643EFF68F03ED71B1F4F0A7D895591CC8F4EA4BD7174D071C7C1007C4641`).
  - Deployed `archives_xenon/` + `sound/fmod/` (13 files, ~3.7 GB) + `deko3d_shaders_f0.bin` (`4,726,668` B) to Switch SD (`/switch/jc2/`).
  - Live test booted `deko3d` (`3057` MB heap free, ZCULL/depth compression/tiled cache on, live overlay `FPS 0.0`) and 1 main (`type=1`) + 6 worker (`type=2`) devices, exposing two blockers: frozen `librexruntimerd.a` returned `sdmc:/switch/timeshift` from `GetExecutableFolder()`, and JC2 worker threads actively use `D3DDEVTYPE_COMMAND_BUFFER` (`sub_821BBA38`/`sub_821BC0C0`/`sub_821BC498`).
- **`p003-cmdbuf` (`29` hooks)**:
  - Fixed `NextToExecutable()` in `adapter/renut_tuning_shims.cpp` on Switch to resolve to `sdmc:/switch/jc2/`.
  - Added `command_buffers.{h,cpp}` overlays (`RecordDeferredDraw` with `index_scratch`), `DeviceSources::ReclaimRecordingScratch()`, recording-aware draw/clear/resolve bridge, `m_Pending[0..1]` preservation across `Begin*Vertices`, and `adapter/command_buffer_hooks.cpp` (`sub_821BBA38`/`sub_821BC0C0`/`sub_821BC498`).
  - Live test loaded `DKSH cache sdmc:/switch/jc2/deko3d_shaders_f0.bin: 799 variants` + `807` GLSL shaders, eliminated all `[device]`/`[draw]`/`[cmdbuf]` exceptions, and reached `NativeSwap` frame `#120`, while revealing `sub_821BBA38` (`BeginCommandBuffer`) returns `void` (`ctx.r3 == 1` from `KeGetCurrentProcessType`, bypassing `ctx.r3 == 0` guard) and `645` PS misses.
- **`p004-cmdbuf-fix` (`29` hooks)**:
  - Fixed `sub_821BBA38` to invoke `BeginRecording(device, command_buffer)` whenever `command_buffer != 0`, and added VS/PS `phys` + `RenderThread` diagnostics.
  - Build: exit `0`, `ELF & linker-map audit PASS: 29 strong JC2 hooks verified, 0 foreign hooks`, `jc2.elf` `361,166,600` B (`SHA256=E686D157BEC52F6EC5092372ACC42277B94AC7052ED9FCDBDD795B066CB779C4`), `jc2.nro` `108,492,997` B (`SHA256=B7C79E45BC8995E1F802FD9B4C94BB301966921037A1E4B0270DBC6FAF705D1A`).
  - Live Switch test (`pid=166`, `884` log lines, `0` exceptions):
    - `BeginCommandBuffer` (`recording=true`) -> `EndCommandBuffer` (`oom=false`) -> `RunCommandBuffer` -> `RenderThread frame #10: fb=0x408E869C, has_tex=true, draws=9` -> `NativeSwap entry #60`.
    - Root cause of black frame isolated via `shader_runtime_bridge.cpp` log: VS physical pointers are `0xAF..`/`0xB1..` (`hit=true`), whereas PS physical pointers are `0xFFCA5000..0xFF9EA000` (all reading `phys_w0=0x00000000`, `hit=false`, `645` PS cache misses).
- **Next (`p005` — Pixel Shader Physical Memory Fix)**:
  - Fixed Switch `0xE0000000` double-offset bug (`p005-phys-fix`):
    - **Root Cause**: On Switch (`REX_PLATFORM_SWITCH`), `MapViewsSwitch()` maps `0xE0000000..0xFFFFFFFF` at file offset `0x100001000` (`+0x1000` via 4 KB `svcMapProcessMemory`) with `PhysicalHeap` `host_address_offset = 0`, whereas `generated/{default,pathengine}/jc2_pch.h` defined `REX_PHYS_HOST_OFFSET` for `REX_PLATFORM_SWITCH || defined(__SWITCH__)`, applying a duplicate `+0x1000` shift to all accesses `>= 0xE0000000` (breaking all `0xFF......` pixel shader memory reads and critical sections at `0xECA614A8`).
    - **Fix & Guard**: Restricted `REX_PHYS_HOST_OFFSET` in `generated/{default,pathengine}/jc2_pch.h` to Win32 / macOS ARM64, added `verify_switch_pch_headers()` pre-build guard in `tools/build_switch_app.py`, bumped `NRO_VERSION` / startup banners to `p005-phys-fix`, and added `-H Expect:` with `timeout_s=600` in `tools/deploy_to_switch.py`.
    - **Build & Hardware Verification**: Clean rebuild (`compiled=230, skipped=1`, `29` strong JC2 hooks, `0` foreign hooks, `72,612` default + `2,979` pathengine funcs) produced `jc2.elf` (`343,251,048` B, `SHA256: 6BAE13D0FAEAB2699EA59D4C331EC8859534094365033E37803BAA11D42971F3`) and `jc2.nro` (`90,577,093` B, `SHA256: F18C4B4836584FC4BDE5C65C19261217C505EF8371523D1558F1A3E1CCEC82A3`), remote-hash verified `100%` on hardware. Live 60s run (`15,967` B / `170` lines): `799` DKSH + `807` GLSL loaded, `15/15` sampled PS (`#1..#700`) and `2/2` VS reported `hit=true` with `0` shader cache misses and `0` CS zero-init warnings, `RenderThread frame #1` (`draws=3`, `has_tex=true`, black frame / swap stalled at frame #1 with `Draw waits for memexport results`), `16` active guest threads, `0` crashes.
- **Next (`p006` — Fence Deadlock Fix, Title Screen & Live Menu UI, `p006b-fence-fix`)**:
  - **Root Cause**: Worker/lock thread `sub_821B8418` (`BlockOnFence`) held `DeviceRegistry` `entry->serial` recursive mutex across `__imp__sub_821B8418` and `CBlocker_Check` (`sub_821B9CA0`), blocking `NativeBeginTiling` (`TID 0C`) on `entry->serial`, while `NativeSwap` (`adapter/presentation_hooks.cpp`) wrote `present_fence_tag`/`swap_fence_tag` without calling `lease->sources.Submit()`, and `BlockOnFence` entered spin waits even when recording a command buffer (`cb != 0`) or when fences had already completed under modular wrap arithmetic.
  - **Fix (`p006-fence-fix` -> `p006b-fence-fix`)**:
    - `adapter/fence_wait_hooks.cpp`: Released `DeviceRegistry::Lease` before blocking in `BlockOnFence` and before `WaitProgress`/sleeping in `CBlocker_Check`; skipped waits on command-buffer-recording devices (`cb != 0`) and already-completed wrapped fences (`uint32_t(current - target) >= uint32_t(current - completed)`); added `no_kick` submit override for unsubmitted current fences and `rex_watchdog_set_render_stage` + 2s stall diagnostics.
    - `adapter/presentation_hooks.cpp`: Called `lease->sources.Submit()` in `NativeSwap` right after `SetGammaRamp()` and dropped `lease` before waiting on `kMaxFramesInFlight`.
    - Bumped version banners in `tools/build_switch_app.py`, `src/jc2_app.cpp`, and `src/jc2_main_switch.cpp` to `p006b-fence-fix`.
  - **Build & Hardware Verification**: Clean incremental rebuild (`compiled=2, skipped=229`, `29` strong JC2 hooks, `0` foreign hooks, `72,612` default + `2,979` pathengine funcs) produced `jc2.elf` (`343,370,240` B, `SHA256: 8BD7E778AD21B0C0DAA9822CE8A3838472849B3F8773824193D67C9AB34BFD7B`) and `jc2.nro` (`90,589,381` B, `SHA256: 2F01622DC40D51ACD7387AD0EE19CF79C959416BFCBA1F22DDC2D27CE2AD81CB`), remote-hash verified `100%` on hardware.
  - **Live Hardware Run (`43,340` B / `500` lines, 70s+)**:
    - Rendered full **Just Cause 2 Title Screen** (`PRESS START`) and responded to `PLUS` + `A` input by transitioning cleanly into the **Main Menu / Difficulty Select** UI (`NOVICE`..`PROFI`) with crisp artwork, sky, fire/explosion particles, logos, and localized Russian subtitles.
    - `NativeSwap entry #2220` (`swap_count=2220, retired=2219, in_flight=1`), `RenderThread frame #60` (`has_tex=true, draws=103`), `2,000+` command buffers (`oom=false`), `15/15` sampled PS + `9/9` VS `hit=true` (`0` cache misses), `6,656` `audout` buffers (`dropped=0`), `0` exceptions, `0` fence stalls.
---

## Part 3 — Stage 3: VTable Supplement, Live FPS HUD & New Game Bringup (`p007-newgame-hud`, 2026-11-30)

- **New Game Hang Root Cause (`p006b` -> `p007`)**:
  - `jc2_newgame_hang.log` (`35,043` B, `412` lines) isolated `[error] [core] TSDBG missing guest function called: 0x828B9B80` (`NativeSwap` #900) when starting a New Game.
  - XEX2 PE scan (`53,522` `.pdata` entries, `0` missing) found `101` un-generated leaf `.rdata` vtable functions outside `.pdata` (`93` in `default.xex` including `0x828B9B80`, `8` in `PathEngine.dll`).
- **Fixes (`p007-newgame-hud`)**:
  - `tools/gen_vtable_supplement.py`: Added generator that discovers `.rdata` leaf code pointers via XEX2 decryptor + `rexgluerd` codegen and emits ignored `generated/{default,pathengine}/jc2_vtable_supplement.cpp` registration units (`Jc2RegisterDefaultVtableSupplement` / `Jc2RegisterPathEngineVtableSupplement`).
  - `src/jc2_app.cpp` & `tools/build_switch_app.py`: Registered all `93 + 8` functions in `OnPostLoadXexImage()` and linked both supplement units.
  - `adapter/presentation_hooks.cpp` & `adapter/renut_tuning_shims.cpp`: Wired live 250ms rolling `g_hud_fps_x10`, `g_hud_min_fps_x10`, `g_hud_frame_ms_x10`, and `OnGpuFrame` -> `g_hud_gpu_ms_x10`.
- **Build & Hardware Verification (`p007-newgame-hud`)**:
  - Incremental build (`compiled=3, skipped=230`, `29` strong JC2 hooks, `0` foreign hooks, `72,705` default + `2,987` pathengine funcs) produced `jc2.elf` (`343,399,264` B, `SHA256: 1B61E48A3768DE02136470E9FA6F3B11398B484DB97FC805260578CD088AC859`) and `jc2.nro` (`90,601,669` B, `SHA256: E20D583111EBB93AEE0CEA6F5FAC9156B4EDEA9E5AB49C8A2C1F291A0F71421A`), remote-hash verified `100%` on hardware.
  - Live run (`576,610` B, `8,507` lines, `320s` uptime, `0` crashes):
    - **Title Screen**: Live green overlay confirmed `FPS 30.0  MIN 30.0  33.3MS  GPU 4.2MS`.
    - **New Game Progression**: `0x828B9B80` resolved (`Registered vtable supplement: 93 default + 8 pathengine functions`), transitioned cleanly past Difficulty Select through loading cards (`FPS 9.9 -> 1.6`, `GPU 89.6 -> 90.1MS`, `NativeSwap` `#3,840`, `31,000+` command buffers, `oom=false`, `30,464` `audout` buffers with `peak_s16=0`).
    - **Remaining Blocker**: Transition to the 3D opening scene stalls on black screen due to 1 newly reached missing guest function: `TSDBG missing guest function called: 0x82467CE8` (`7,371` hits, `0` other missing targets).
- **Next (`p008` — Add `0x82467CE8` + Inside-`.pdata`/Pointer-Scanned Functions & Enter 3D World)**:
  - Scan `.text` / `.data` / tail-branch targets for any additional un-registered entries (specifically `0x82467CE8`), add them to the supplement, rebuild incrementally, and capture first 3D Panau gameplay frame.
