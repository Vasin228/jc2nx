# Just Cause 2 NX

**Experimental native port of *Just Cause 2* (Xbox 360) for Nintendo Switch via static PowerPC recompilation (`ReXGlue`) and `deko3d` (`renut_engine`)**

> [!IMPORTANT]
> Original game binaries, recompiled guest C++ code, and game assets are copyrighted by their respective owners and are **NOT** included in this repository. You must provide your own legally owned Xbox 360 copy of *Just Cause 2*.

---

## Current Status (`p030`)

| Subsystem | Progress | Notes |
|---|---|---|
| **Static Recompilation (`default.xex` + `PathEngine.dll`)** | **Playable (`-O3`)** | `72,719` + `2,988` functions (`107 + 9` leaf vtable/text supplement) statically linked into `jc2.nro` (`87.2` MB) |
| **Shader Pipeline (`Shaders_F.shader_bundle`)** | **100% Compiled** | `807/807` unique shaders (`799` deduplicated `DKSH` variants in `deko3d_shaders_f0.bin`, `max_scratch=0`); `vs_7E0105608F89A307` memexport fast path (`16.4x`) + GPU `export_tex_untile_cs` compute untile (`0.0 ms` readback stalls) |
| **Graphics & Gameplay (`deko3d` / `renut_engine`)** | **Full 3D on Hardware** | Menus, cutscenes, HUD, and 3D gameplay running on Switch (`50` strong XDK `2.0.9328` D3D9/CRT/sync hooks, 6 worker command-buffer devices, `thread_local` setter marks, optional `540p + FSR`, live FPS/GPU HUD) |
| **Performance (Stock Docked `1020/768/1600 MHz`)** | **~15–25 FPS (3D)** | Menus `~30 FPS`; 3D gameplay `~15–25 FPS` depending on scene complexity and resolution (`720p` / `540p + FSR`) |
| **Audio (`XMA2` / `FMOD` / `audout`)** | **Stream Active (Silent)** | `audout` buffers queue cleanly (`0` drops), currently silent (`peak_s16=0`, investigation pending) |

### Known Issues & Roadmap
- **In-Game Settings Menu (`Hold +`)**: Porting the overlay settings menu (Resolution, FSR, Shadows `Full / Half-Rate / Off`, Far Plane, Gamma, HUD toggle, live save to `jc2.toml`) is next (`p031`).
- **Heavy-Combat `30 FPS` Lock**: Half-rate / toggleable shadow pass (`1024x1024 depth`) and further command-buffer HLE optimization to hold `30 FPS` in dense explosions/combat at stock clocks.
- **Visual Bugs**: Helicopter renders black (missing textures/lighting) and dark/missing textures under some stairs — queued right after `p031` performance & menu work.
- **Audio**: Silent `audout` output (`peak_s16=0`) to be investigated.

---

## Supported Xbox 360 Dump

| File | Size | SHA-256 |
|---|---:|---|
| `default.xex` | `16,101,376` B | `61DB71EE6EFC55C8E2778E3AA05FFCB5EAE9AD526126566CCEAE00CF42577196` |
| `PathEngine.dll` | `1,019,904` B | `098432632B49CAD39ED064B430F7EF5C846BDE7DF1BEB67673798995F4FBB171` |
| `Shaders_F.shader_bundle` | `1,462,984` B | `CBAF9A88535D92DD7FBDF2BC0B4333DA6C29A3A12A0C87ADC79AFF473A008434` |

---

## Repository Layout

```text
jc2-nx/
|-- adapter/                    # XDK 2.0.9328 D3D9/CRT/sync hooks, fast_sync, command buffers, profiling
|-- integration/                # CMake build, ReNut/deko3d overrides, export_tex_untile_cs compute shader
|-- src/                        # Horizon OS entry point (jc2_main_switch.cpp) & ReXApp lifecycle (jc2_app.cpp)
|-- tools/                      # Build, shader compile/opt, D3D scan, vtable supplement, Switch deploy scripts
|-- jc2_manifest.example.toml   # ReXGlue manifest template with entrypoint function hints
|-- jc2.toml                    # Default runtime configuration for Switch
|-- MODLOG.md                   # Engineering progress log (Parts 5–6)
`-- MODLOG_ARCHIVE_p001_p015.md # Archived early bringup log (Parts 1–4)
```

---

## Configuration (`jc2.toml`)

Default settings ship in [`jc2.toml`](jc2.toml):
- `clock_no_scaling = true` — prevents guest `QPC` / clock scaling overhead.
- `sa2_renut_setter_marks = true`, `sa2_renut_setter_marks_check = false` — fast dirty-bit tracking across main and worker command-buffer devices.
- `sa2_renut_lockfree_queue = true` — lock-free render-thread submission queue.

Optional visual / performance overrides you can add to `sdmc:/switch/jc2/jc2.toml`:
- `renut_resolution = "540p"` (`"Auto"`, `"720p"`, `"540p"`)
- `renut_fsr = "EASU"` (`"Off"`, `"Low"`, `"Med"`, `"High"`, `"EASU"`)
- `jc2_output_gamma_pct = 72` (output gamma percentage, default `72`)

---

## Building (Linux / WSL2)

### Prerequisites
- **devkitPro**: `devkitA64` (`aarch64-none-elf-g++`), `libnx`, `switch-ffmpeg`, `switch-dav1d`, `switch-zlib`
- **ReXGlue SDK** built for Switch (`switch-arm64`), `rexglue` codegen CLI, and `renut_engine` upstream (`RENUT_UPSTREAM_DIR`)
- **Python 3.10+**

### Steps
1. Generate C++ sources locally from your `dump360/` directory using `jc2_manifest.example.toml` (copied to `jc2_manifest.toml`), prefix `PathEngine.dll` colliding runtime helpers (`xstart`, `__save*`/`__rest*`, `ReXModule_Register -> PathEngine_Register`), and run `tools/gen_vtable_supplement.py` into `generated/`.
2. Set SDK environment variables and build `jc2.nro`:
   ```bash
   export REXGLUE_SDK_DIR=/path/to/rexglue-sdk
   export REXGLUE_SDK_OUT=/path/to/rexglue-sdk/out/switch-arm64
   export REXGLUE_SDK_GEN_INCLUDE=/path/to/rexglue-sdk/generated/include
   export REXGLUE_SWITCH_APP_SRC=/path/to/rexglue-sdk/src/ui/switch/rex_app_switch.cpp
   export RENUT_UPSTREAM_DIR=/path/to/renut-upstream/app
   export JC2_BUILD_ROOT=/path/to/ext4-build-dir   # optional: faster linking in WSL2
   export JC2_JOBS=8

   python3 tools/build_switch_app.py
   ```
   Output appears in `build/app-switch/jc2.nro`.

### Running on Switch
Place on your SD card under `/switch/jc2/`:
- `jc2.nro`
- `jc2.toml`
- `deko3d_shaders_f0.bin` (from `build/renut-switch/deko3d_shaders_f0.bin`)
- `game/` (full Xbox 360 *Just Cause 2* files: `default.xex`, `PathEngine.dll`, `Shaders_F.shader_bundle`, `archives_xenon/`, `sound/`)

Launch via **Title Override** (hold **R** while launching an installed title -> `hbmenu`). Logs are written to `sdmc:/switch/jc2/jc2.log`.

> [!NOTE]
> `tools/deploy_to_switch.py` preserves a larger runtime-warmed `deko3d_shaders_f0.bin` on the Switch by default; pass `--force-shaders` only when intentionally replacing the base shader cache.

---

## Credits & Disclaimer
- Built with **ReXGlue / Xenia** static recompilation infrastructure, **devkitPro / libnx**, and **deko3d / renut_engine**.
- *Just Cause 2* is a trademark of Square Enix / Avalanche Studios. This project is a non-commercial technical research & preservation effort.
