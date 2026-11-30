# Just Cause 2 Switch Port (`jc2-nx`) — MODLOG

## Milestone Summary

| Part | Build / Stage | Status | Key Metrics |
|---|---|---|---|
| Part 1 | Stage 1 Boot Diagnostic (`p001-boot`) | Verified on Hardware | `jc2.nro` `100,948,165` B, `3,087` PathEngine funcs wired, 8 guest threads active, 100s uptime, 0 crashes |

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
