# Just Cause 2 NX

**Experimental native port of *Just Cause 2* (Xbox 360) for Nintendo Switch via static PowerPC recompilation (`ReXGlue`) and `deko3d` (`renut_engine`)**

> [!IMPORTANT]
> **This porting project is closed indefinitely.**
> Right now, running this game via emulation with frame generation on 4IFIR performs much better than what I was trying to squeeze out of stock tools without frame generation, etc.
>
> If you are reading this, please make an open-source frame generation solution for any CFW.
> I do **not** support any statements made in the 4IFIR Telegram channel. Peace to everyone!
>
> ---
> Original game binaries, recompiled guest C++ code, and game assets are copyrighted by their respective owners and are **NOT** included in this repository. You must provide your own legally owned Xbox 360 copy of *Just Cause 2*.

---

## Current Status (`p044-zprepass-bias-fix`)

| Subsystem | Progress | Notes |
|---|---|---|
| **Static Recompilation (`default.xex` + `PathEngine.dll`)** | **Playable (`-O3` + Codegen Opt)** | `72,719` + `2,988` functions (`107 + 9` leaf vtable/text supplement) statically linked into `jc2.nro` (`77.0` MB, `-10.3` MB via 11 ARM64 codegen passes + `-ffp-contract=off -fno-strict-aliasing`) |
| **Shader Pipeline (`Shaders_F.shader_bundle`)** | **100% Precompiled (`8,128` Variants)** | `807/807` base shaders (`8,128` precompiled `DKSH` variants in `deko3d_shaders_f0.bin`, `55.7` MB, `max_scratch=0`, `0` runtime `uam` compiles on Switch); `vs_7E0105608F89A307` memexport fast path (`16.4x`), GPU `export_tex_untile_cs` compute untile (`0.0 ms` readback stalls), and Z-prepass clip-space FMA invariance pass (`27` VS) |
| **Graphics & Gameplay (`deko3d` / `renut_engine`)** | **Full 3D + Hardware sRGB on Hardware** | Menus, cutscenes, HUD, and evenly lit sRGB 3D gameplay running on Switch (`52` strong XDK `2.0.9328` D3D9/CRT/sync hooks, shared-surface `Fmt8_8_8_8_Gamma` sRGB RT views + resolved-RT sRGB decode, native `SetRenderTarget`/`SetTexture`/`SetIndices`/`SetStreamSource`/`FastUnsetAll`/`QueryBufferSpace`, RenderThread `ChainHint` + `TargetsReuse` 99%, async RAM-buffered SD logger, Hold-`+` 11-item graphics menu, 3-mode shadows, live gamma + `FSR`/`FXAA`, live FPS/GPU HUD) |
| **Performance (Stock vs OC)** | **`~25.5–26.0 FPS` Stock Docked / `30.0 FPS` OC (`720p Full`)** | True stock docked (`1020/768/1600 MHz`): `720p Full` missile-ramp `25.1–26.0 FPS` (`31.1–31.3 ms` GPU, `~20.1 ms` RenderThread @ `1,807` draws/f); OC clocks (`~1785/1152 MHz`): `30.0 FPS` locked (`min 29.8`, `20.4 ms` GPU, `13.4 ms` RenderThread); handheld `720p Full` 4-min heavy combat: `avg 26.9 FPS` (`0` crashes across `10.1M` draws); optional `540p + FSR` and `Half`/`Off` shadows available live via Hold-`+` |
| **Audio (`XMA2` / `FMOD` / `audout`)** | **Stream Active (Silent)** | `audout` buffers queue cleanly (`0` drops), currently silent (`peak_s16=0`, investigation pending) |

### Known Issues & Roadmap
- **RenderThread & Combat CPU Optimization (`p034`)**: Trim `DrawStateLocked` top sub-costs (`tex=4.84 ms`, `const=4.49 ms`, `geo=3.97 ms` @ `1,718` draws) and investigate guest worker waits (`WFMO@0x829AF524`, `WFSO@0x82923910`) to keep heavy combat locked at `30 FPS`.
- **Offline Shader Variant Precompilation**: Pre-compile runtime `uam` alpha-spec shader variants into `deko3d_shaders_f0.bin` so `300–625 ms` first-encounter compilation hitches are eliminated.
- **Visual Bugs**: Helicopter renders black (missing textures/lighting), dark/missing textures under some stairs, parachute terrain LOD color jitter, and tank flickering when driving.
- **Audio**: Silent `audout` output (`peak_s16=0`).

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
- `renut_resolution = "720p"` — default internal rendering resolution.
- `sa2_renut_setter_marks = true`, `sa2_renut_setter_marks_check = false` — fast dirty-bit tracking across main and worker command-buffer devices.
- `sa2_renut_lockfree_queue = true` — lock-free render-thread submission queue.

**In-Game Graphics Menu (`Hold +` for `450 ms`)**:
Open the 11-item `JC2 GRAPHICS MENU` at any time without interfering with normal pause (`short +` tap): `FPS HUD`, `FPS LOCK`, `RESOLUTION`, `FSR 1`, `FXAA`, `SHADOWS` (`Full` / `Half` / `Off`), `GAMMA`, `ANISO FILTER`, `ZCULL RST`, `DEPTH CMP RST`, and `SAVE CONFIG` (writes directly to `sdmc:/switch/jc2/jc2.toml`).

Optional visual / performance overrides you can set in `sdmc:/switch/jc2/jc2.toml`:
- `renut_resolution = "540p"` (`"Auto"`, `"720p"`, `"540p"`)
- `renut_fsr = "Med"` (`"Off"`, `"Low"`, `"Med"`, `"High"`, `"EASU"`)
- `jc2_shadow_mode = 0` (`0` = `Full`, `1` = `Half`, `2` = `Off`)
- `jc2_output_gamma_pct = 100` (output gamma percentage, default `100` with hardware sRGB enabled)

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
