# Just Cause 2 Switch Port (`jc2-nx`) — MODLOG Archive (`p001`..`p015`)

Archived Parts 1–4 from `MODLOG.md` (Milestone Summary remains in `MODLOG.md`).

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
  - Launched under Title Override; ran cleanly for 100s with **0 crashes**: registered `3,087` `pathengine.dll` functions, mapped guest memory arena (`0x120010000` bytes), probed `game:\archives_xenon\`, passed `NetDll_WSAStartup`, spawned **8** guest threads (`TID 4..11`), and initialized `VdSetGraphicsInterruptCallback` + `VdInitializeRingBuffer` + `VdEnableRingBufferRPtrWriteBack`.

---

## Part 2A — Stage 2A: Complete 807-Shader `deko3d` Cache & D3D9 `2.0.9328` Map (2026-11-30)

- **Complete Shader Pipeline (`tools/build_jc2_shaders.py`)**:
  - Built JC2-local `XenosRecomp` with `X(Fog, 0, 23)` added to `RENUT_VERTEX_INPUT_LOCATIONS` and `-DTIMESHIFT_RECOMP` enabled.
  - Translated all 899 containers in `Shaders_F.shader_bundle` (`182.93s`): **807 / 807** unique SPV shaders (`156` VS + `651` PS), **0** failures; compiled all **807 / 807 (`100%`)** through `spirv-cross -> deko3d_glsl -> uam-host` in `144.02s`.
  - Generated Switch runtime packages in `build/renut-switch/`: `spirv_cache.zst` (`1,250,361` B), `deko3d_glsl.bin` (`2,583,688` B), `deko3d_shaders_f0.bin` (`4,726,668` B, `799` deduplicated DKSH).
- **D3D9 `2.0.9328` Reverse-Engineering Map (`tools/scan_jc2_d3d.py` -> `adapter/jc2_d3d9328_profile.json`)**:
  - Verified **49** `D3DDevice` / global anchors against `generated/default` (`device_bytes = 24320`, `align = 128`, `Direct3D_CreateDevice` `0x821BA370`), and **48** static hooks.

---

## Part 2B — Stage 2B: `deko3d` + Command-Buffer Bringup (`p002`..`p006b`, 2026-11-30)

- **`p002-gpu-boot` (`26` hooks)** -> **`p003-cmdbuf` (`29` hooks)** -> **`p004-cmdbuf-fix` (`29` hooks)**:
  - Wired `plume` (`deko3d`), `renut_engine`, `command_buffers.{h,cpp}` overlays, and `adapter/command_buffer_hooks.cpp` (`sub_821BBA38`/`sub_821BC0C0`/`sub_821BC498`).
- **`p005-phys-fix`**: Restricted `REX_PHYS_HOST_OFFSET` in `generated/{default,pathengine}/jc2_pch.h` to Win32 / macOS ARM64 (`+0x1000` double-offset broke `0xE0000000+` on Switch). `0` shader cache misses.
- **`p006b-fence-fix`**: Released `DeviceRegistry::Lease` before blocking in `BlockOnFence` / `CBlocker_Check` (`adapter/fence_wait_hooks.cpp`), called `lease->sources.Submit()` in `NativeSwap` (`adapter/presentation_hooks.cpp`). Title Screen (`~30 FPS`) + Difficulty Menu navigable via gamepad.

---

## Part 3 — Stage 3: VTable Supplement, Live FPS HUD & New Game Bringup (`p007`..`p013`, 2026-11-30)

- **`p007-newgame-hud` & `p008-world-fix`**: Added `tools/gen_vtable_supplement.py` discovering `107` default (`93 .rdata + 14 .text`, including `0x828B9B80` and `0x82467CE8`) + `9` PathEngine functions; wired 250ms rolling `g_hud_fps_x10` overlay.
- **`p010-diag` / `p011-diag` / `p012-setring`**: Installed `__libnx_exception_handler` + `LiveDiag` v2 (`adapter/live_diag.h`) and hooked `sub_821B9758` (`SetRingBufferParameters`).
- **`p013-ib-snap`**: Fixed `ReadIndices` Data Abort at `176.5s` by snapshotting `D3DIndexBuffer` headers into `DrawCall` at draw/record time. Crossed loading cleanly into opening cutscene (`570s` uptime, `0` exceptions).

---

## Part 4 — Stage 4: Full 3D World & Character Rendering (`p014`..`p015`, 2026-11-30)

- **`p014-cb-inherit`**: Added unset `RenderTargets`/`DepthStencil`, `WindowPacket`, and `Viewport` inheritance in `patched_command_buffers.cpp`, plus `memexport` high-water auto-grow (`4 -> 8` MB).
- **`p015-qbs-3d`**: Hooked `sub_821BBF90` (`D3DDevice_QueryBufferSpace`, `31` hooks) to report `ops * 64` to `*used_ptr` while recording. Full 3D Panau mountains, helicopter & Maria Kane cutscene rendered cleanly (`FPS 6.5-7.2`, `GPU 125-140MS`).
