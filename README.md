# Just Cause 2 NX

**Experimental native port of *Just Cause 2* (Xbox 360) for Nintendo Switch via static PowerPC recompilation (`ReXGlue`) and `deko3d`**

> [!IMPORTANT]
> Original game binaries, recompiled guest C++ code, and game assets are copyrighted by their respective owners and are **NOT** included in this repository. You must provide your own legally owned Xbox 360 copy of *Just Cause 2*.

---

## Current Status

| Subsystem | Progress | Notes |
|---|---|---|
| **Static Recompilation (`default.xex` + `PathEngine.dll`)** | **Stage 1 Ready** | `28,812` + `2,287` functions recompiled cleanly; `PathEngine.dll` (`3,087` funcs) statically linked into `.nro` |
| **Switch Boot & Kernel Runtime (`p001-boot`)** | **Verified on Hardware** | Boots cleanly under Title Override, spawns 8 guest engine threads, reaches GPU init (`VdInitializeRingBuffer`) with 0 crashes over 100s |
| **Shader Pipeline (`Shaders_F.shader_bundle`)** | **Stage 2 Next** | `798/798` non-`Fog` shaders compile via `XenosRecomp -> spirv-cross -> deko3d_glsl -> uam` (~4 MB); `9` `Fog` VS inputs pending mapping |
| **Graphics (`deko3d` / `renut_engine`)** | **Planned (Stage 2)** | Detached headless diagnostic mode active in Stage 1; `deko3d` adapter wiring next |
| **Audio (`XMA2` / `FMOD` / `audout`)** | **Pending** | All required `XMA*` and `XAudio*` kernel exports present in runtime |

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
|-- src/
|   |-- jc2_main_switch.cpp     # Horizon OS entry point, Title Override heap, heartbeat/thread diagnostics
|   `-- jc2_app.cpp             # ReXApp lifecycle, static PathEngine.dll registration, offline NetDll stubs
|-- tools/
|   |-- build_switch_app.py     # Incremental parallel AArch64 build & NRO packaging script
|   `-- deploy_to_switch.py     # Optional Switch uploader (sys-autopilot REST or DBI FTP via --ip)
|-- jc2_manifest.example.toml   # ReXGlue manifest template with entrypoint function hints
|-- jc2.toml                    # Default runtime configuration for Switch
`-- MODLOG.md                   # Engineering progress log
```

---

## Building (Linux / WSL2)

### Prerequisites
- **devkitPro**: `devkitA64` (`aarch64-none-elf-g++`), `libnx`, `switch-ffmpeg`, `switch-dav1d`, `switch-zlib`
- **ReXGlue SDK** built for Switch (`switch-arm64`) and `rexglue` codegen CLI
- **Python 3.10+**

### Steps
1. Generate C++ sources locally from your `dump360/` directory using `jc2_manifest.example.toml` (copied to `jc2_manifest.toml`) and prefix `PathEngine.dll` colliding runtime helpers (`xstart`, `__save*`/`__rest*`, `ReXModule_Register -> PathEngine_Register`) into `generated/`.
2. Set SDK environment variables and build `jc2.nro`:
   ```bash
   export REXGLUE_SDK_DIR=/path/to/rexglue-sdk
   export REXGLUE_SDK_OUT=/path/to/rexglue-sdk/out/switch-arm64
   export REXGLUE_SDK_GEN_INCLUDE=/path/to/rexglue-sdk/generated/include
   export REXGLUE_SWITCH_APP_SRC=/path/to/rexglue-sdk/src/ui/switch/rex_app_switch.cpp
   export NVK_COMPAT_OBJ=/path/to/nvk_compat.o
   export XMA_ZERO_DELAY_OBJ=/path/to/xma_zero_delay.o

   python3 tools/build_switch_app.py
   ```
   Output appears in `build/app-switch/jc2.nro`.

### Running on Switch
Place on your SD card under `/switch/jc2/`:
- `jc2.nro`
- `jc2.toml`
- `game/` (full Xbox 360 *Just Cause 2* files: `default.xex`, `PathEngine.dll`, `Shaders_F.shader_bundle`, `archives_xenon/`, `sound/`)

Launch via **Title Override** (hold **R** while launching an installed title or use an `hbmenu` forwarder). Logs are written to `sdmc:/switch/jc2/jc2.log`.

---

## Credits & Disclaimer
- Built with **ReXGlue / Xenia** static recompilation infrastructure and **devkitPro / libnx**.
- *Just Cause 2* is a trademark of Square Enix / Avalanche Studios. This project is a non-commercial technical research & preservation effort.
