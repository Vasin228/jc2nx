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
| Part 3 | Text Indirect Scan & Fence Diag (`p008-world-fix`) | Verified on Hardware | `jc2.nro` `90,618,053` B (`+116` supplement incl. `0x82467CE8`, `0x880E8370`; `72,719` default + `2,988` pathengine), resolved `0x82467CE8` (`0` missing funcs), hit uncaptured freeze on load |
| Part 3 | LiveDiag Exception Catch & SetRing Fix (`p011-diag`, `p012-setring`) | Verified on Hardware | Installed `__libnx_exception_handler` + `LiveDiag` v2; fixed `sub_821B9758` (`SetRingBufferParameters`, `30` strong hooks, `fw_calls=0`, `BaseHeap::Release` fixed); caught `ReadIndices` Data Abort at `176.5s` |
| Part 3 | IndexBuffer Snapshot & Opening Cutscene (`p013-ib-snap`) | Verified on Hardware | `jc2.nro` `90,622,149` B (`30` strong hooks); fixed `ReadIndices` UAF by snapshotting `D3DIndexBuffer` at `DrawIndexed`/record time; `570s` uptime (`6,660` swaps, `3.04M` draws, `0` exceptions), crossed loading into opening cutscene subtitles |
| Part 4 | Command Buffer `QueryBufferSpace`, State Inheritance & 3D World (`p014`, `p015-qbs-3d`) | Verified on Hardware | `jc2.nro` `90,638,533` B (`31` strong hooks); hooked `sub_821BBF90` (`QueryBufferSpace`), inherited unset RT/DS/Window/Viewport, added `memexport` capacity grow (`4 -> 8` MB); full 3D Panau mountains, helicopter & Maria Kane cutscene rendered cleanly (`2.54M` exec draws, `6,871` swaps, `0` exceptions) |
| Part 5 | GPU & Shader Optimization (`p016-gpu-opt`) | Verified on Hardware | `deko3d_shaders_f0.bin` `4,229,772` B (`807/807` `uam-host` optimized, `max_scratch=0`, `vs_7E0105608F89A307` `16KB -> 0` scratch); `vs_decl=0` drops (`5` decls fixed via `decl+24`/`decl+52` fallback); GPU `125-161ms -> 98.1ms` (`8.3 FPS`); isolated `80.1ms` in `1024x1024 depth` |
| Part 5 | Hardware sRGB + Per-Shader Profile (`p017-srgb-nops`) | Verified on Hardware | `jc2.nro` `91,162,821` B (`31` strong hooks); latched TOML flags (`g_latched_ready{false}`), wired `DkImageFormat_RGBA8_Unorm_sRGB` + `BC1/2/3/7` sRGB; snow/sky brighter (`0` format errors, `0` exceptions); pinpointed `78.8ms` (`80.1%` GPU) in `3 draws/frame` of `VS 7E0105608F89A307 PS FB1025F7C1F93A51 [me]` with `pure_me=0 pt_spr=1` (rest of frame `19.5ms / ~51 FPS`) |
| Part 5 | Memexport Fast Path (`p018-me-fast`) | Verified on Hardware | `jc2.nro` `91,162,821` B, `deko3d_shaders_f0.bin` `4,231,564` B; `pure_me=1 pt_spr=0`, nulled dummy PS, `g_memexport_high_water=8MB`, `dk_fast` in `vs_7E0105608F89A307` (`33` GPRs, `0` scratch); `VS 7E0105608F89A307` `78.8ms -> 4.8ms` (`16.4x`), GPU `98.3ms -> 24.4ms` (`4.04x`), `FPS 8.3 -> 13.8` (`72.6ms`, now CPU/sync bound) |
| Part 6 | Sync, Setter Marks & GPU Memexport Tex (`p029`) | Verified on Hardware | `jc2.nro` `89,274,565` B (`47` strong hooks); fast Event/Sem + lockless CAS + `clock_no_scaling` + 12 D3D9 setters + `export_tex_untile_cs` GPU untile/assemble; `exp_w 17.6->0.0ms`, `exp_rb 3.7->0.0ms`, `exp_prep 4.1->0.0ms`; **3D `14.7->25.3 FPS`** (`39.5ms`, Title `37.5 FPS`), `0` setter misses |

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
    - **Remaining Blocker**: Transition to the 3D opening scene stalls on black screen due to 1 newly reached missing guest function: `TSDBG missing guest function called: 0x82467CE8` (`7,371` hits, `0` other missing targets). Main thread `TID 00000004` (`start=0x821B0280`) also parked at `lr=0x821B84B0` (`BlockOnFence` -> `CBlocker_Check`) from `time=210s..320s` after `NativeSwap` stopped at `#3840` (`time=200s`) without tripping the `s_wait_iter == 2000` log. (`audout` active `30,464` buffers with `peak_s16=0`; `5` decl capture rejections `(1)`; `GPU` spikes `4.2 -> 90.0MS` on load cards.)
- **`p008-world-fix` (Built Locally, Deploy Pending)**:
  - **Root Cause (`0x82467CE8`)**: Decrypted `default.xex` scan confirmed `0x82467CE8` is a 6-instruction leaf `std::sort` comparator loaded via `lis+addi` at `0x82477C9C` for `sub_826E2320` (outside `.pdata` and absent from `.rdata`/`.data`), causing stale non-zero `r3` returns on all `7,371` calls.
  - **`tools/gen_vtable_supplement.py`**: Extended scanner across `.rdata`, `.data`, and non-jump-table `.text` (`lis+addi/ori`) targets (`looks_like_code` + `!is_jump_table`), discovering `107` default functions (`93 .rdata + 14 .text`, including `0x82467CE8`) and `9` PathEngine functions (`8 .rdata + 1 .text`, including `0x880E8370`). Regenerated both ignored supplement units via `rexgluerd`.
  - **`adapter/fence_wait_hooks.cpp` & `src/jc2_main_switch.cpp`**: Skipped `BlockOnFence` (`sub_821B8418`) on non-title (`type=2`) recording devices (`!lease->title`), replaced fixed `s_wait_iter == 2000` check with wall-clock `>=3000ms` stall logging, tracked lock-free atomic `g_fw_*` phases across owned/unowned paths, and wired lock-free `Jc2LogFenceWaitIfActive()` into the `10s` UI heartbeat (`[heartbeat-fw]`). Bumped build banners (`tools/build_switch_app.py`, `src/jc2_app.cpp`, `src/jc2_main_switch.cpp`) to `p008-world-fix`.
  - **Build Verification**: Incremental rebuild exited `0`, `ELF & linker-map audit PASS: 29 strong JC2 hooks verified, 0 foreign hooks, 72719 default funcs, 2988 pathengine funcs`; `aarch64-none-elf-nm` verified `sub_82467CE8`, `sub_880E8370`, `Jc2RegisterDefaultVtableSupplement`, `Jc2RegisterPathEngineVtableSupplement`, and `Jc2LogFenceWaitIfActive` defined.
    - `jc2.elf`: `2026-11-30 12:29:03`, `343,475,520` B (`SHA256=3258BF3634F33A759032B253F288C2755DFCBBFB8DF019C6465D8F42939B2A8A`).
- **`p010-diag` / `p011-diag` / `p012-setring` — Exception Visibility & `SetRingBufferParameters` Fix (2026-11-30)**:
  - **Root Cause 1 (Silent Freeze)**: Unhandled EL0 CPU exceptions in Horizon NRO defaulted to `__libnx_exception_entry_abort` -> `svcReturnFromException(0xf801)`, freezing threads with `/process` still `running: true` and no `creport`. Added `adapter/live_diag.h` (`LiveDiag` v2, 328 B, using `armGetSystemTick()` `cntpct_el0`) and strong `extern "C" void __libnx_exception_handler(ThreadExceptionDump*)` in `src/jc2_main_switch.cpp`.
  - **Root Cause 2 (`sub_821B9758` Fence Sink Overwrite)**: Live `p011-diag` RAM capture caught a stall (`target=0x69AB`, `prev=0x3`) caused by unhooked `sub_821B9758` (`D3DDevice_SetRingBufferParameters`), which overwrote `*(dev + 10896)` at boot when `fence_tag == 5` and caused `BaseHeap::Release failed`. Added strong no-op hook `sub_821B9758` returning `S_OK` for owned devices in `adapter/device_lifecycle_hooks.cpp` (`30` `REQUIRED_JC2_HOOKS` in `tools/build_switch_app.py`).
  - **Hardware Verification (`p012-setring`)**: `[device] sub_821B9758 preserved owned ring`, `BaseHeap::Release failed` eliminated, `fw_calls=0`. At `176.5s` (`swaps=3223`, `draws=2,002,369`), `__libnx_exception_handler` caught `ESR=0x92000006` (L2 Translation Fault Read) at `ReadIndices` (`draw.cpp:2310`, `exc_far=g_guest_vbase + 0x5931F526`).
- **`p013-ib-snap` — `D3DIndexBuffer` Header UAF Fix & Loading Screen -> Cutscene Transition (2026-11-30)**:
  - **Root Cause**: Live RAM inspection of `g_replay_state[0]` proved `DrawStateLocked` replayed `ib = 0x40548708` (`start_index=480, count=288`) 2 frames in-flight after the guest recycled slab slot `0x40548700` in pool `0x40da9f60` (`Address` overwritten with `0x5931F166` -> `0x5931F526`), while the underlying physical index buffer at `vbase + 0xB9D16B40` was still mapped and intact.
  - **Fix**: Added `has_ib`/`ib_common`/`ib_address`/`ib_size` snapshot fields to `DrawCall` (`build/include/renut_engine/gpu/render/draw.h`), populated them at draw/record time in `adapter/draw_runtime_bridge.cpp` (`DrawIndexed`), and used + type-checked (`ResourceType::IndexBuffer` / `ResourceType::VertexBuffer`) headers in `build/renut-switch/patched_draw.cpp` (`PrepareGeometry`, `PrepareTessellation`, `DrawNeedsExportFlush`, `GetStreamSource`, wired via `integration/CMakeLists.txt`). Cleanly rebuilt all `jc2_renut_*` units.
  - **Build & Hardware Verification (`p013-ib-snap`)**:
    - `jc2.elf`: `2026-11-30 17:05:19`, `343,694,536` B (`SHA256=CD8ABD5ADC749643EF0346B55B1B0864521B22CA701A12D916A2299752301C24`), `30` strong hooks (`0` foreign).
    - `jc2.nro`: `2026-11-30 17:05:21`, `90,622,149` B (`SHA256=065694CB2C1D8026C163FF1784F8119F32897569773C0FF12A8D154D770C3A70`), remote SHA256 `100%` verified.
    - Ran **570s** on Switch (`6,660` swaps, `3,044,714` draws, `93,944` `BeginCommandBuffer` / `27,906` `RunCommandBuffer`, `52,992` `audout` buffers, `0` exceptions, `0` missing funcs, `fw=2`). Crossed the `176.5s` crash cleanly into the opening cutscene (`"шелдон пытался выяснить..."` -> `"давай назад!"`) at `FPS 7.2` / `GPU 122-127MS`.

---

## Part 4 — Stage 4: Full 3D World & Character Rendering (`p014-cb-inherit` .. `p015-qbs-3d`, 2026-11-30)

- **`p014-cb-inherit` (Diagnostic + Inheritance + `memexport` High-Water)**:
  - Captured 2-frame `[drawlog]` (`Frame 3581..3582`) showing only `152` draws/frame executed (`88` depth-only + `15` `320x256` + bloom/post/subtitles) while `0` `1280x720` 3D draws executed despite `557..962` recorded/frame.
  - Added unset `RenderTargets`/`DepthStencil`, `WindowPacket`, and `Viewport` inheritance + post-op restore in `build/renut-switch/patched_command_buffers.cpp` (`Replay`), `memexport` high-water auto-grow in `build/renut-switch/patched_draw.cpp` (`PrepareMemExportLocked` / `DrawStateLocked`), and per-exit `[draw_stats]` counters.
  - Hardware run (`463s`, `jc2.nro` `90,630,341` B, `SHA256=1648F079B0294BC1DFE0FFDB0669293DCD06D0D31D4AB8225836B32768AB4ED6`) proved:
    - `ExportRead::Capacity` fired only once (`used=4194304, need=6291456 -> grew to 8 MB`), exposing secondary `ExportRead::Texture` (`VS 7B9BB8F462FD3905, PS C7E30518CAD11EF7`) round-trips.
    - `[draw_stats]` showed `entered=500,000, exec=499,999, drops=0`, proving ~2.1M recorded worker draws (`67,396` `beg_cb` vs `19,525` `run_cb`) were never even reaching `RunCommandBuffer`.
- **`p015-qbs-3d` (`D3DDevice_QueryBufferSpace` Fix -> Full 3D Cutscene)**:
  - **Root Cause**: `sub_828AA018` calls `sub_8288CB28` -> `sub_821BBF90` (`D3DDevice_QueryBufferSpace`) before and after recording a worker command buffer, marking the buffer empty (`*(ctx+3384) = 1`, skipped by `sub_828A98A0`) whenever guest `used_bytes` did not increase (host `RecordDraw` writes into `HostCommandBuffer::ops` rather than guest `m_pRing`).
  - **Fix**: Exported `renut::gpu::RecordedOpCount(device_va)` in `build/renut-switch/patched_command_buffers.cpp` and hooked `sub_821BBF90` (`QueryBufferSpace`) in `adapter/command_buffer_hooks.cpp` (`31` `REQUIRED_JC2_HOOKS` in `tools/build_switch_app.py`) to add `ops * 64` to `*used_ptr` whenever `ops > 0` while recording.
  - **Build & Hardware Verification (`p015-qbs-3d`)**:
    - Incremental WSL build (`compiled=2, skipped=231`, `31` strong hooks, `0` foreign hooks, `72,719` default + `2,988` pathengine funcs):
      - `jc2.elf`: `2026-11-30 18:27:53`, `343,847,248` B (`SHA256=5A7CDCA1E18718EF43C70707C1223F884E3CDC7F1493F34A75B1518A5B9A6A6`).
      - `jc2.nro`: `2026-11-30 18:27:55`, `90,638,533` B (`SHA256=28A9CC2C7E39BED094C39CA03C2C9403AD054B9D0484FEE3784991A0E18A7AAE`), remote SHA256 `100%` verified.
    - Live Switch run (`510s`, `6,871` swaps, `2,658,024` draws, `beg_cb=68,870 / end_cb=68,870 / run_cb=67,157` [`97.5%`], `[draw_stats] entered=2,600,000 exec=2,541,655` with `58,344` `vs_decl` drops from `410DD820`/`410DD750` `words 00100005 00000001` and `0` other drops, `46,850` `audout` buffers, `0` exceptions):
      - **Full 3D graphics verified on screen**: snowy Panau mountains, lighting & shadows, trees, flying helicopter through orange sunset clouds, and Maria Kane close-up portrait (`FPS 6.5-7.2`, `GPU 125-140MS`).
- **Next**:
  1. Investigate GPU frame time (`125-161MS`, `6-7 FPS`) including `ExportRead::Texture` (`VS C5B037662D9F7C29, PS 351DDEFD126AD8BA`) GPU round-trips + `VS 7E0105608F89A307` memexport cost, and the `2` rejected vertex declarations (`410DD820`, `410DD750`).
  2. Before committing/pushing to git: move ReNut overrides out of gitignored `build/` (`build/include/...` & `build/renut-switch/patched_*.cpp`) into a tracked directory (e.g. `integration/renut_overrides/`).
  3. Investigate silent `audout` (`peak_s16=0`).

---

## Part 5 — Stage 5: GPU Bottleneck Isolation & Hardware sRGB (`p016-gpu-opt` .. `p017-srgb-nops`, 2026-12-01)

- **`p016-gpu-opt` (Vertex Decl Fallback + `807/807` Shader Optimization)**:
  - Fixed all `5` rejected vertex declarations (`406C7450`, `406C7400`, `410DD750`, `410DD820`, `4071DA80`) via `decl+24` / `decl+52` fallback in `adapter/shader_runtime_bridge.cpp` (`vs_decl=0` drops across `1,400,000` draws).
  - Created `tools/opt_jc2_shaders.py`: rewrote `vs_7E0105608F89A307.glsl` (`8922 -> 1341` lines loop over stream order `66,68,67,69`, DKSH `119,808 -> 19,968` B, `gprs 108 -> 33`, `scratch 16384 -> 0`), ran `24` `deko3d_glsl_opt.py` passes + `uam-host` on all `807/807` shaders (`max_scratch=0`, DKSH `4,725,504 -> 4,226,560` B), and repacked `build/renut-switch/deko3d_glsl.bin` (`3,099,984` B, `SHA256=D87B3C0E47B7681FBD6741D73FB3FF00F5C915CDC3000614FF70DACBD7E8B9F4`) and `build/renut-switch/deko3d_shaders_f0.bin` (`4,229,772` B, `SHA256=814C4D7B0C807B09D0A384628177643106FCECDA266638750E703D902C5D6338`).
  - Enabled `depth24`, `alpha_spec`, `Deko3DVsOutputsOn`, `EarlyHoistOn`, `TxqMode=1`, `EarlyZOn`, `Gpr32On`, `LightBranchOn` in `adapter/renut_tuning_shims.cpp`.
  - **Hardware Result (`190s` into 3D gameplay)**: GPU `125-161ms -> 98.1ms` (`8.3 FPS`, `120.2ms` frame), with `80.072 ms` (`81.6%`) inside `draws 1024x1024 depth` (`431.4` draws/frame) and `18.0 ms` (`~55 FPS`) for everything else; `[draw_stats]` showed `gamma_rt=991,653` (71%) and `gamma_tex=982,094` (70%) in 3D vs `gamma_rt=0` in 2D UI.
- **`p017-srgb-nops` (Native Hardware sRGB + Per-Shader Profiling)**:
  - Fixed `std::atomic<bool> g_latched_ready{false}` in `adapter/renut_tuning_shims.cpp` so TOML flags (`banjo_renut_diag_gpu_shaders = true`) latch on boot.
  - Added native Deko3D sRGB RTs (`Fmt8_8_8_8_Gamma` -> `R8G8B8A8_TYPELESS` -> `DkImageFormat_RGBA8_Unorm_sRGB`) and sRGB texture views (`WantsSrgb`, `BC1/2/3/7` + `R8G8B8A8`) via `build/renut-switch/patched_{plume_deko3d,format,textures}.cpp` (`integration/CMakeLists.txt`).
  - Updated `build/renut-switch/patched_draw.cpp` with `ShaderProfileLabel` VS hash + `[me]` tag, `[me_vs]` log, `pure_memexport` point-sprite GS skip gate, and `ColourHandOverSlotSrgbLocked`.
  - **Build & Hardware Verification (`p017-srgb-nops`)**:
    - `jc2.elf`: `2026-12-01 02:55:59`, `344,513,800` B (`SHA256=FDD9F79C5191EF22680C09A0227E55923735D28259FFDC5CF329EB3751958D6C`), `31` strong hooks (`0` foreign), `72,719` default + `2,988` pathengine funcs.
    - `jc2.nro`: `2026-12-01 02:56:01`, `91,162,821` B (`SHA256=BD157F12960FD289FFB55CA04E4BD138BC32E37160A06018B1E098FBE7F782CF`), `compile_commands.json` confirmed all 3 `patched_*.cpp` overrides built; remote SHA256 `100%` verified.
    - **Hardware Run (`1,463` log lines, `600,000` draws, `0` exceptions, `0` sRGB/target format errors, `vs_decl=0`)**:
      - **Visual sRGB**: Foreground snow and night sky gradient are visibly brighter/cleaner blue than `p016`, though dark rocks/character shadows in the night opening scene remain quite dark (`gamma_rt=69%`, `gamma_tex=69%`).
      - **Per-shader GPU Profile (`98.27-98.46 ms`, `8.3 FPS`, `120.5ms`)**: Isolated **`78.753-78.809 ms` (`80.1%` of GPU)** in **just `3.0 draws/frame`** of `draws 1024x1024 depth | VS 7E0105608F89A307 PS FB1025F7C1F93A51 [me]` (while the entire rest of the 3D frame takes **`19.5 ms` = `~51 FPS`**).
      - **`[me_vs]` Diagnosis**: `prim=1 verts=32768 exports=1 pure_me=0 pt_spr=1 bf0=(95,0,16,001A20A3) bf1..3=(95,4/8/12,16,001A20A3) c0z=4B001A01` — `pure_me=0` left `point_sprite_gs` (`pt_spr=1`) active on all `3 x 32,768` point draws (`kPointList` with bound `1024x1024 depth` + `PS FB1025F7C1F93A51`), plus `ExportRead::Capacity` wait (`used=4194304, need=6291456`).
- **Next (`p018`)**:
  1. Investigate why `VS 7E0105608F89A307 + PS FB1025F7C1F93A51` (`3` draws/frame, `prim=1`, `32,768` verts) costs `78.8 ms` (`point_sprite_gs` active via `pure_me=0`, memexport capacity/wait, or PS work over `32,768` expanded point sprites) and eliminate it to unlock `~45-50+ FPS`.
  2. Check why `p017` snow/sky brightened while dark rock/character shadows stay dim (swapchain/present or remaining gamma formats/tone-map).
  3. Move ReNut overrides out of gitignored `build/` before git push; restore clean `jc2.toml` after profiling.
- **`p018-me-fast` (Memexport Geometry Shader Removal & Fast Path)**:
  - `build/renut-switch/patched_draw.cpp`: Raised initial `g_memexport_high_water` `4 -> 8` MB, removed `(DepthControl & 6) == 0` guard on `pure_memexport`, and set `ps = nullptr` when `pure_memexport && vs->hash == 0x7E0105608F89A307ull` (disables `point_sprite_gs`, enables pushed constants and VS output pruning, skips dummy `PS FB1025F7C1F93A51`).
  - `tools/opt_jc2_shaders.py`: Added `dk_fast` branch in `vs_7E0105608F89A307` matching `0x001A20A3 -> c0z=0x4B001A01` (tight `u32 -> u16x4` memexport packing) plus `--only-7e` incremental shader rebuild (`21,760` B DKSH, `33` GPRs, `0` scratch, `deko3d_shaders_f0.bin` `4,231,564` B, `SHA256=983F93313C386790EF94BF8C5FD7BBDAEA771D1C98DC25F2A3F2D5940CDEDF3D`).
  - **Build & Hardware Verification (`p018-me-fast`)**:
    - `jc2.elf`: `2026-12-01 03:46:46`, `344,513,536` B (`SHA256=861D8D428B3DE71A761CEC36EE6DE336D8B51B4D037A8F9C903C3FFDDA6698AC`), `31` strong hooks (`0` foreign).
    - `jc2.nro`: `2026-12-01 03:46:49`, `91,162,821` B (`SHA256=C1A4E82011C6B0C887438924FD7EE41C8B5A5C4463846E35A49F0889A1E3181D`), remote SHA256 `100%` verified.
    - **Hardware Run (`1,845` log lines, `1.50M` draws, `0` exceptions, `0` `ExportRead::Capacity` warnings, `vs_decl=0`)**:
      - `[me_vs]`: `prim=1 verts=32768 exports=1 pure_me=1 pt_spr=0`.
      - **`VS 7E0105608F89A307 (no PS)`**: **`4.74–4.89 ms`** (down from **`78.78 ms`**, **`16.4x`** faster!).
      - **Total GPU**: **`24.19–24.43 ms`** (down from **`98.3 ms`**, **`4.04x`** faster!); top GPU items are `VS 7E0105608F89A307` (`4.81ms`), `resolves` (`3.35ms`), `PS 4484BD0F36DBA3DB` (`1.26ms`), `PS 089A5140668C2F48` (`1.18ms`).
      - **Frame Rate**: `FPS 13.8`, `MIN 11.9-12.6`, `72.4-72.6ms`, `GPU 25.1-25.4ms` (`~47ms` non-GPU CPU/sync gap remaining); terrain, Rico, snow, and sky render 100% cleanly.
- **Next (`p019`)**:
  1. Profile the `~47ms` CPU/sync gap (`72.6ms` frame vs `24.4ms` GPU — check clean `jc2.toml` without `diag_gpu_shaders`, `ExportRead::Texture` round-trips, `UploadVertexFetchData`, and guest CPU time).
  2. Check remaining dark rock/character gamma path (`gamma_rt` / present / tone-map).
  3. Move ReNut overrides out of `build/` before git push.
- **`p019-cpu-prof` (CPU / Memexport Stall Profiling & 2D Regression Observation)**:
  - Restored clean `jc2.toml` (`log_level = "info"`), added `LocalProfScope` / `[perf]` timers (`exp_w`, `exp_rb`, `exp_prep`, `tex_up`, `vf`, `swap_w`, `fw`, `rt_f`, `rt_busy`) and `[exp_tex]` / `[rt_fmt]` diagnostics (`344,629,272` B ELF, `91,166,917` B NRO).
  - **Hardware Result**: Isolated `exp_w = 20.1 ms/frame` (`140` `ExportRead::Texture` `SubmitAndWaitLocked()` round-trips / 10s for `VS C5B037662D9F7C29 + PS 75E69983F2686AA6`, `exp_rb = 9.4 ms` over `CpuUncached` readback of `~6 MB/frame`, `tex_up = 0.0 ms (0 KB/f)`). Also observed black 2D boot/menus (`t=22..54s`) and missing 2D HUD in 3D starting after `p016` (`p017..p019`).
- **`p020-menu-exp` (`ExportRead::Texture` Async Fix, Cached Readback & 2D Menu/HUD Bisect)**:
  - **Perf Fixes**: Skipped current-frame slot `(1u << State().frame)` in `DrawNeedsExportFlush` `ExportRead::Texture` (`build/renut-switch/patched_draw.cpp`), switched `RenderHeapType::READBACK` to `DkMemBlockFlags_CpuCached` with `armDCacheFlush` in `Deko3DBuffer::map` over `RenderRange(0, exports.used)` (`patched_plume_deko3d.cpp` + `patched_draw.cpp`), and wired `renut::frame_stats::OnRenderThreadFrame` -> `StatsRenderThreadFrame` (`adapter/renut_tuning_shims.cpp`).
  - **Runtime 2D Regression Bisect (`jc2.toml` toggles `p020..p020f`)**:
    - Proved `alpha_spec=true` (`p020f`) renders logos and menus cleanly (`250-270 KB`), while **both** `jc2_srgb_textures=true` (`WantsSrgb`, `p020c`/`p020d`) **and** `jc2_draw_resolves=true` (`DrawResolveCopy`, `p020`) independently broke 2D boot/menus (`RGB(0,0,0)`) and 2D HUD.
    - `p020e` (`srgb_textures=false`, `srgb_rt=false`, `draw_resolves=false`, `alpha_spec=false`) restored Eidos logo, main menu, loading card, minimap, health bar, crosshair, and mission text, while cutting `exp_w` **`20.1 ms -> 2.8-2.9 ms/frame`** (`0.0 ms` GPU wait), `exp_rb` **`9.4 -> 2.8 ms`**, `rt_busy = 26.4 ms/frame`, raising FPS to **`15.1-15.8 FPS`** (`MIN 14.6-15.1`, `64.7-66.1 ms`).
- **`p021-o2-clean` (Clean Defaults + `-O2` Guest Recomp Build)**:
  - Set safe defaults in `adapter/renut_tuning_shims.cpp` (`jc2_srgb_textures=false`, `jc2_srgb_rt=false`, `jc2_draw_resolves=false`, `jc2_alpha_spec=true`) and rebuilt `229` guest units at `-O2` in `tools/build_switch_app.py`.
  - **Build & Hardware Verification (`p021-o2-clean`, clean `jc2.toml`)**:
    - `jc2.elf`: `2026-12-01 06:03:24`, `343,030,560` B (`SHA256=3C0FC8B3568A779CF332306410E0B965566FF1A7E5C25EB1A893FA431C2504CA`), `31` strong hooks (`0` foreign).
    - `jc2.nro`: `2026-12-01 06:03:26`, `89,495,749` B (`SHA256=2FDE89C6D7A0E360BEC0EECC66AB558D700918B63B9353D4EE23151358EAB010`), remote SHA256 `100%` verified.
    - **Hardware Run (`919` lines, `1.1M` draws, `0` drops, `0` exceptions)**: Eidos logo, main menu, loading screen, and 3D + minimap/HUD all verified clean at **`15.5-16.2 FPS` (`MIN 14.8-15.7`, `61.7-64.5 ms`, `GPU 24.8-26.2 ms`, `rt_busy 26.4 ms`, `exp_w 2.8-2.9 ms`)**. Remaining `~35 ms` gap is inside Game Thread / `CommandBuffer` recording (`beg_cb ~5600/10s`).
- **Next**:
  1. Profile Game Thread / `RunCommandBuffer` / `RecordDraw` CPU split (`frame_ms 61.7-64.5 ms` at `-O2` while `GPU 24.8-26.2 ms` and `rt_busy 26.4 ms`) to push past `25-30 FPS`.
  2. Investigate why `WantsSrgb` / `DrawResolveCopy` break 2D menus/HUD if hardware sRGB is revisited later.
- **`p022-prof-bright` (GitHub Prep + `[perf2]` CPU Profiler + `sRGB` / Gamma Bisect)**:
  - **GitHub Prep**: Moved all 6 `patched_*.cpp` ReNut overrides and 3 `renut_engine/` headers from gitignored `build/` into `integration/renut_overrides/` and `integration/include/renut_engine/`, updated `integration/CMakeLists.txt` and `tools/build_switch_app.py`, and cleaned `tools/opt_jc2_shaders.py` to relative/env paths (`0` path/IP/username leaks).
  - **Profiler & Toggles**: Added `[perf2]` (`gt_frame`, `draw_hk`, `cb_hk`, `fw_hk`, `swap_pre`, `swap_q`) across `adapter/{perf_breakdown.h,draw_hooks.cpp,command_buffer_hooks.cpp,fence_wait_hooks.cpp,presentation_hooks.cpp}` plus `jc2_srgb_textures_mode` (`0..3`) and `[gamma_tex]` diagnostics (`jc2.elf` `343,015,968` B `SHA256=FE9BD69987ACA6403701BBDED3B55C075181F71ED16AC079680D95C02990EA91`, `jc2.nro` `89,512,133` B `SHA256=E965FFB8F96A08238DA3C80FCD06D60F974B6682CC2B95D826C380131C88C103`, `31/31` strong hooks).
  - **Switch Bisect (`1428/921/1600` clocks)**:
    - `p022a` (`sa2_renut_gamma_ramp=false`, `jc2_srgb_textures_mode=2`, `jc2_srgb_rt=true`): tiled cyan/white splash artifact; `[perf2]` in 3D isolated `draw_hk=6.1-6.6ms` (`134,898`/10s) and `cb_hk=20.2-21.3ms` (`27,019`/10s).
    - `p022b`/`p022c` (`sa2_renut_gamma_ramp=false` only): clean splash, main menu, and 15+ min 3D (`17.7-18.1 FPS`, `gt_frame=55.3-55.8ms`, `draw_hk=5.7-6.4ms`, `cb_hk=20.2-20.8ms`, `rt_busy=16.8-16.9ms`, `GPU 21.8-22.2ms`, `0` errors); clean UI and slightly brighter midtones, shadows still dark.
- **`p023-perf-fast` (`DeviceRegistry` Lock-Free Fast Table + `RunCommandBuffer` Pool + `srgb_rt` Isolation)**:
  - Replaced single-slot `DeviceRegistry` cache (disabled when `7` devices exist) with a lock-free `16`-slot atomic lookup table (`FindFast`/`RebuildFastTableLocked` in `adapter/device_registry.{h,cpp}`), removed double `Owned`+`Acquire` lookups in `adapter/command_buffer_hooks.cpp`, pooled `RunCapture` snapshots (`g_free_runs`, flat `BufferSet` vector) in `integration/renut_overrides/patched_command_buffers.cpp`, and split `cb_hk` `[perf2]` into total vs guest (`g=...ms`).
  - **Build (`p023-perf-fast`)**: `jc2.elf` `2026-12-01 07:28:22`, `343,140,168` B (`SHA256=2792778BE1B408B12719C82E2B81982F6FDC0F8A11DC2812484075D0974CBE28`); `jc2.nro` `2026-12-01 07:28:24`, `89,512,133` B (`SHA256=83CF711BFCB3A492332908DBC77D61952783C5676E2F2F5AA82BF30EAD7A3CA6`), `31/31` strong hooks (`0` foreign).
  - **Switch Bisect (`1428/921/1600` clocks)**:
    - `p023a` (`sa2_renut_gamma_ramp=false`, `jc2_srgb_rt=true`, `srgb_textures=0`): reproduced tiled cyan/white splash blocks (`p023a_boot.jpg`), proving `jc2_srgb_rt=true` independently breaks 2D splash/RT presentation.
    - `p023b` (`sa2_renut_gamma_ramp=false` only): clean splash, loading card, 3D + full HUD (`17.2-18.4 FPS`, `gt_frame=55.1-58.8ms`, `GPU 21.5-22.2ms`, `0` drops, `0` errors). **`draw_hk` dropped ~`47%` (`5.7-6.4ms -> 3.2-3.4ms`)**; **`cb_hk=21.5-23.4ms` split as `g=5.8-6.3ms` guest vs `~15.7ms` host**.
- **`p024-cb-bright` (`DeviceSources` Zero-Lookup Fast Path + Lock-Free `RecordedOpCount` + `jc2_output_gamma_pct`)**:
  - **CPU Fixes**: Added `device_host_` cached pointer in `adapter/source_memory.{h,cpp}` (eliminating per-op `MapChecked`/`QueryRegionInfo` heap/mutex lookups in `Device()` and `Seal()`), switched `EndCommandBuffer`/`QueryBufferSpace` in `adapter/command_buffer_hooks.cpp` to `rex::memory::GuestPtr`, made `RecordedOpCount` lock-free via `t_record_cache` in `integration/renut_overrides/patched_command_buffers.cpp`, and wired `[perf3]` (`cb_beg`/`cb_end`/`cb_run`/`cb_qbs`) in `perf_breakdown.h` + `presentation_hooks.cpp`.
  - **Brightness**: Added `jc2_output_gamma_pct` CVar (`default=72` -> `0.72` exponent) in `adapter/renut_tuning_shims.cpp` and `FrontBufferImageLocked` (`integration/renut_overrides/patched_draw.cpp`).
  - **Build (`p024-cb-bright`)**: `jc2.elf` `2026-12-01 08:04:40`, `343,190,024` B (`SHA256=265EC03B43B1ACB55B2301A203F75FBDDCD58247B03F865EB394D34AA0DDF3CB`); `jc2.nro` `2026-12-01 08:04:42`, `89,520,325` B (`SHA256=8143DD0A3F2A7EB5720678AD43808A51128516F708A900A2ACF9595EFD2A3704`), `31/31` strong hooks (`0` foreign), remote SHA256 `100%` verified.
  - **Hardware Run (`p024b`, `1428/921/1600` clocks, `1M+` draws, `0` drops, `0` errors)**:
    - **`cb_hk` dropped `~74%` (`21.5-23.4ms -> 5.5-6.0ms`, `g=2.7-2.8ms` guest / `~2.8ms` host)**; `[perf3]` `cb_beg=2.6-2.8ms cb_end=0.8-0.9ms cb_run=1.1-1.3ms cb_qbs=0.8-1.1ms`.
    - Steady 3D **`18.5-18.8 FPS` (`MIN 17.6-18.5`, `gt_frame=53.2-54.7ms`, `GPU 21.5-21.9ms`, `rt_busy=17.3-17.5ms`)**. Note: remote `caps:sc` returned cached `131288` B frame during `p024` runs, so `jc2_output_gamma_pct = 72` visual output awaits on-console confirmation.
- **`p025-core-pin` (Thread Core Affinity Experiment — Negative Result)**:
  - Pinned Game Thread (`NativeSwap`) to ideal Core 0 (`mask=0x3`) and worker CB threads (`BeginCommandBuffer`) off Core 0 onto Core 1/2 (`mask=0x6`) (`adapter/{presentation_hooks,command_buffer_hooks}.cpp`).
  - **Build (`p025-core-pin`)**: `jc2.elf` `2026-12-01 08:28:20`, `343,259,560` B (`SHA256=D2843802F85819681F29AE90761C6CE7C2C04B0134831DCE683C914599490EBC`); `jc2.nro` `2026-12-01 08:28:22`, `89,528,517` B (`SHA256=99F068C7BFE0C1233FC0E29147273F0C957972AFAB857B718F90EEA8E375D96E`), `31/31` hooks, remote SHA256 `100%` verified.
  - **Hardware Result (`p025`, `1428/921/1600` clocks)**: `[cpu_pin]` succeeded (`rc=0x0` on GameThread + 4 WorkerCB threads), **but regressed vs `p024b`**: `17.6 FPS` (`cb_run` `1.2ms -> 3.8ms`, `rt_busy` `17.3ms -> 21.8ms`, `draw_hk` `3.5ms -> 4.7ms`) because forcing all worker CB threads onto Core 1/2 contended with `RenderThread` on Core 2 (`mask=0x4`). Revert worker `mask=0x6` in `p026`.
- **`p026-fastmath` (`-fno-math-errno -fno-trapping-math -ffp-contract=fast` + Revert `WorkerCB` Pin + Lighting Bisect CVars)**:
  - Reverted `p025` thread core-pinning in `adapter/{presentation_hooks,command_buffer_hooks}.cpp` (`0x7` default scheduler restored).
  - Added `jc2_resolve_skip`, `jc2_depth_handover`, `jc2_depth_only` CVars wired in `LatchTuning()` (`adapter/renut_tuning_shims.cpp`) for zero-rebuild lighting bisect via `jc2.toml`.
  - Added `-fno-math-errno -fno-trapping-math -ffp-contract=fast` in `tools/build_switch_app.py` and recompiled all `232` guest units (`aarch64-none-elf-objdump -d jc2_recomp.0.o` `bl <fma/sqrt>` calls dropped `13 -> 0`).
  - **Build & Deploy (`p026-fastmath`)**: `jc2.elf` `2026-12-01 09:28:29`, `343,118,384` B (`SHA256=B6467E5115F8FB8D1A475A908F0B466D1D5400428E78E81D9A5BD7263D1F0142`); `jc2.nro` `2026-12-01 09:28:32`, `89,401,541` B (`SHA256=A4C6888BB6ACA4D7B9EB0C34F853F83DEAF8C4CF3FB9CBE2CDCF22D6078089E5`), `31/31` hooks (`0` foreign); uploaded & SHA256-verified `100%` on Switch.
  - **Hardware Run (`p026-fastmath`, stock docked `1020/768/1600`, `1,061` log lines)**:
    - Menu: `gt_frame=40.2-74.2ms` (`draw_hk=0.4-0.5ms`, `cb_hk=0.1-0.2ms`, `rt_busy=1.2-1.4ms`, `swap_q=1.2-19.6ms`) — menu drop vs 30 FPS is pure guest CPU + `swap_q` at `1020 MHz`.
    - 3D: `gt_frame=66.3-82.4ms` (`draw_hk=3.6-4.5ms`, `cb_hk=4.9-8.2ms` (`g=2.3-4.6ms`), `rt_busy=19.3-21.9ms`, `exp_w=2.2-3.8ms`, `exp_rb=2.0-3.6ms`, `exp_prep=1.9-2.8ms`, `tex_up=0.2-1.4ms`).
- **`p027-delta-neon-log` (Worker `ForgetSnapshotDeltas` Fix + NEON/Narrow `ChangedChunks` + Buffered `stdout`)**:
  - `integration/renut_overrides/patched_queued.cpp` + `patched_command_buffers.cpp`: Added `ForgetSnapshotDeltasForDevice(device)` guarded by `g_delta_device_atomic` so worker command-buffer `NewOp()` calls no longer take `g_delta.mutex` or reset `g_delta.device = nullptr` on the main thread's delta chain.
  - `integration/renut_overrides/patched_command_buffers.cpp`: Switched `ChunkDiffers` to `sa2::renut::Line64Differs(a, b, true)` (NEON), skipped unread private device chunks (`11008..12224`) via `kReadPlainChunks`, and replaced repeated `arena.insert` in `CopyState` with single precomputed `arena.resize` + `memcpy`.
  - `src/jc2_main_switch.cpp`: Switched `stdout` to `64 KB` full buffering (`_IOFBF`, keeping `stderr` `_IONBF`) and gated 20s `ks->DumpThreads()` behind `jc2_dump_threads` (`default=false`).
  - **Build (`p027-delta-neon-log`)**: `jc2.elf` `2026-12-01 09:48:36`, `343,121,640` B (`SHA256=3FAC9DAED181B1BBAF28591C1D0AD75A6AB8F0C2319F4B27BDBBC7840DC2044C`); `jc2.nro` `2026-12-01 09:48:38`, `89,401,541` B (`SHA256=A2B35372472B8108C9735FF83DB317FD0A187C7746A2C4A1C54B2CFA33425D01`), `31/31` strong hooks (`0` foreign); `100%` SHA256 verified on Switch.
  - **Hardware Run (`p027-delta-neon-log`, stock docked `1020/768/1600`, `1,696` log lines)**:
    - Menu: `gt_frame=33.3-90.9ms` (`draw_hk=0.2-0.5ms`, `cb_hk=0.1-0.2ms`, `rt_busy=1.1ms`, `swap_q=1.4-35.1ms`) — pure guest CPU + VSync wait at `1020 MHz`.
    - 3D (lighter / higher-clock vs heavy): `cb_hk` dropped to `3.2-4.8ms` (`g=1.3-2.2ms`), hitting `gt_frame=33.6-39.3ms` (`25-29.7 FPS`) in lighter 3D (`rt_busy=10.3-13.4ms`, `exp_w=3.7-6.0ms`), and `72.0-92.5ms` (`10.8-13.9 FPS`) on stock `1020/768/1600` heavy 3D (`draw_hk=4.1-5.8ms`, `cb_hk=6.7-8.7ms`).
- **`p028-fast-hooks` (`memcpy` / `memset` / `Set*ShaderConstantF` Native HLE + WSL ext4 Build)**:
  - **Fast HLE Hooks (`adapter/fast_hooks.cpp`, `[perf4]`)**: Hooked Xbox 360 CRT `memcpy` (`sub_82998650`, 1,759 call sites), `memset` (`sub_82997CF0`, 914 call sites), `D3DDevice_SetVertexShaderConstantF` (`sub_821C4780`), and `D3DDevice_SetPixelShaderConstantF` (`sub_821C4858`) natively (`std::memmove`/`std::memset`/`std::memcpy` + big-endian `m_Pending[0..1]` updates), plus `[perf4]` telemetry in `perf_breakdown.h` + `presentation_hooks.cpp`.
  - **WSL2 Build Speedup**: Upgraded `.wslconfig` (`processors=10`, `memory=11GB`, `swap=8GB`) and added `JC2_BUILD_ROOT` (ext4 `/root/build-jc2`) + `JC2_JOBS=8` in `tools/build_switch_app.py`; `jc2.elf` link time dropped **`138s -> 10.59s` (`13x`)**.
  - **Build (`p028-fast-hooks`)**: `jc2.elf` `2026-12-01 10:27:30`, `345,736,272` B (`SHA256=CA4CC87345C6F44106117E27C7B7D63FD7F5FC0106AB2A411E6DB2740B072FF9`); `jc2.nro` `2026-12-01 10:27:31`, `89,405,637` B (`SHA256=56AA37D6B8C2AF1AD6963B2586594D6C477E1E7FCCEB13C301C59DCAFC9D0016`), `35/35` strong hooks (`0` foreign), `100%` SHA256 verified on Switch.
  - **Hardware Run (`p028-fast-hooks`, stock docked `1020/768/1600`, `907` log lines, `0` errors/warnings/exceptions)**:
    - **3D**: `gt_f=135-139` (`13.5-13.9 FPS`, `gt_frame=71.8-74.0ms`, `draw_hk=3.8-4.1ms`, `cb_hk=6.6-7.5ms` (`g=3.3-3.8ms`), `rt_busy=20.2-22.3ms` with `exp_w=4.4-4.7ms + exp_rb=3.5-3.6ms + exp_prep=2.9-3.1ms = 11.1ms`). ~`10ms/frame` (`+15%`) faster than `p026` (`82.4ms`) at identical stock clocks.
    - **`[perf4]` HLE call volume (per 10s)**:
      - 3D: `memcpy=458K-505K (126-134 MB)`, `memset=220K-232K (776-780 MB)`, `vscf=205K-212K`, `pscf=111K-117K`.
      - Menu: `memcpy=156K-1.2M (25-89 MB)`, `memset=101K-272K (404-709 MB)`, `vscf=27K-42K`, `pscf=3.5K-5.6K`.
    - **Key Diagnosis**: Even in the main menu (`rt_busy=1.2-1.4ms`, `draw_hk=0.4-0.6ms`, `cb_hk=0.1-0.2ms`), `gt_frame=54.1-82.0ms` (`12.2-18.5 FPS`, `swap_q=2.2-16.7ms`) at `1020 MHz`. Since D3D and `memcpy`/`memset` are already fast in menu, ~`45-55ms` of pure guest CPU (likely Bink video decode, FMOD/XMA2, memory allocator `sub_821B02E8`/`sub_821B0328`, or kernel sync/timer calls) runs every frame even before 3D!
- **`p029` (3-Stage Optimization: Fast Sync / Lockless CAS, Setter Marks, GPU Memexport Texture Untile)**:
  - **Stage 1 — Kernel Sync, Lockless CAS, Clock Scaling & Worker Priority**:
    - Added `adapter/fast_sync.h` (`0xE8000000` unnamed Event/Semaphore handles on `libnx` `Mutex`/`CondVar` + GT prio `0x25`), lockless `REX_CHECK_GLOBAL_LOCK()` (`0x8000ull`) / `ENTER`/`LEAVE` (`do{}while(0)`) across `3,024` CAS sites in `generated/{default,pathengine}/jc2_pch.h`, `clock_no_scaling = true` in `jc2.toml`, and `MaybeBoostWorkerPriority()` (`0x3B -> 0x26`) in `adapter/fast_hooks.cpp` + `adapter/guest_profiler.h` + `[perf5]`/`[perf5b]`.
    - **Hardware (`jc2_test1.log`, stock docked `1020/768/1600`)**: 3D jumped from `14.7-17.5 FPS` (`57-68ms`) to **`22.4-24.5 FPS`** (`40.8-44.6ms`, `min_fps=19.0-22.9`, `gcr_busy 25.9% -> 5.8%`, `wfmo+wfso 41.7 -> 24.8ms`).
  - **Stage 2 — Hot D3D9 Setter Hooks + `sa2_renut_setter_marks` + `sa2_renut_lockfree_queue`**:
    - Removed `sa2::renut::MarkAll()` from `DrawVertices`/`DrawIndexedVertices`/`DrawIndexedVerticesUP` in `adapter/draw_hooks.cpp`; added native `SetVertexDeclaration` (`0x821C4E50`) + `11` setter wrappers (`SetIndices/PS/VS/Viewport/ScissorRect/StreamSource/Texture/RT/DS`, `0x821BDB10`, `0x821BD570`), verified all `47` strong hooks in `tools/build_switch_app.py`.
    - **Hardware (`jc2_stage2.log`, stock `1020/768/1600`)**: **`0` `"Setter marks: ... changed with no mark"` misses across `1.2M+` draws**; Title Screen `37.5 FPS (26.6ms)`, 3D `24.2-25.1 FPS` (`39.8-41.3ms`, `draw_hk 4.7 -> 3.5ms`, `cb_hk 8.3 -> 6.3ms`); set `sa2_renut_setter_marks_check = false` in `jc2.toml`.
  - **Stage 3 — Lighting CVar Bisect & Zero-Stall GPU Memexport Texture (`p029-stage3`)**:
    - Bisected `jc2_resolve_skip=false`/`jc2_depth_handover=false`/`jc2_depth_only=false` via `jc2.toml`: base courtyard lighting matched while costing `~1.5ms` GPU (`24.3-24.8 FPS`); restored `true` defaults.
    - Root-caused `exp_w=17.6ms` + `exp_rb=3.7ms` + `exp_prep=4.1ms`: every frame `vs_7E0105608F89A307` emits three `2 MB` memexport slices (`0x10171000+2M`, `0x10371000+2M`, `0x10571000+2M`), read as `slot=12` `1024x3072` `Fmt16` (`tiled=1`, `endian=1`, `6 MB`) by `VS 3A09CEB8E89D5DD2 / PS 089A5140668C2F48`.
    - Compiled `export_tex_untile_cs` (`tools/build_export_tex_cs.py` -> `integration/include/export_tex_untile_cs.deko3d.h`, `4,085` B `BDK3` + `DKSH` via `uam-host`) and wired `integration/include/jc2_memexport_tex.h`, `CollectExportRangePieces`/`IsRangeCoveredByPendingExports`/`IsPendingExportSuperseded` (`patched_draw.cpp`), and `UpdateTextureFromExportLocked` (`patched_textures.cpp`).
    - **Build (`p029-stage3`)**: `jc2.elf` `2026-12-01 14:09:25`, `346,872,128` B (`SHA256=7D2925BE3B626DD8BD0BF14F31E8022C659D6010C32DA13EF88027802A350101`), `jc2.nro` `2026-12-01 14:09:26`, `89,274,565` B (`SHA256=DF38D2E075364AFD2319C8E307541B5A441120D191E25651FA8627CAE0A7EC3E`), `47` strong hooks (`0` foreign), `100%` verified on Switch.
    - **Hardware (`stage3_final.log`, stock docked `1020/768/1600`)**: **`exp_w=0.0ms(0)`**, **`exp_rb=0.0ms`**, **`exp_prep=0.0ms`**, `rt_busy=17.2ms` (down from `23.1ms`), `21.6-25.3 FPS` across idle/pan/walk (`GPU 23.2-26.0ms`, `mem_mb=3185/3189`, `0` drops/waits). Remaining CPU gap is `gt_frame=39.5-45.8ms` (`wfmo=15.2ms`, `wfso=10.0ms`, `cb_hk=9.4ms`, `draw_hk=4.0ms`; `[prof-game-1]` `0x821B7C08` `25.3%`, `0x82C731FC` `22.5%`).
- **Next (`p030`)**:
  1. Disassemble/profile guest `0x82C731FC` (`22.5%`) and `0x821B7C08` (`25.3%`) + optimize `cb_hk` (`9.4ms`) to bring Game Thread under `33.3ms` (`30 FPS` @ stock `1020/768/1600`).
