cmake_minimum_required(VERSION 3.25)
project(jc2_renut_core LANGUAGES C CXX)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(JC2_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

if(DEFINED ENV{RENUT_UPSTREAM_DIR} AND NOT "$ENV{RENUT_UPSTREAM_DIR}" STREQUAL "")
  set(_default_up "$ENV{RENUT_UPSTREAM_DIR}")
else()
  get_filename_component(_default_up "${JC2_ROOT}/../timeshift-nx/upstream/sa2-nx/app" ABSOLUTE)
endif()
set(RENUT_UPSTREAM_DIR "${_default_up}" CACHE PATH "Upstream renut_engine + plume + XenosRecomp root")

if(DEFINED ENV{REXGLUE_SDK_DIR} AND NOT "$ENV{REXGLUE_SDK_DIR}" STREQUAL "")
  set(_default_sdk "$ENV{REXGLUE_SDK_DIR}")
else()
  set(_default_sdk "${JC2_ROOT}/sdk")
endif()
set(REXGLUE_SDK_DIR "${_default_sdk}" CACHE PATH "ReXGlue SDK root")
set(REXGLUE_SDK_THIRDPARTY "${REXGLUE_SDK_DIR}/thirdparty" CACHE PATH "ReXGlue SDK thirdparty root")

set(JC2_PGO "off" CACHE STRING "PGO mode: off, generate, use")
set(JC2_PGO_DIR "" CACHE PATH "Directory holding merged .gcda files for JC2_PGO=use")
set(JC2_PGO_FLAGS "")
set(JC2_PGO_DEFS "")
if(JC2_PGO STREQUAL "generate")
  set(JC2_PGO_FLAGS -fprofile-generate -fno-profile-values -fprofile-update=single -fprofile-info-section=gcov_info)
  set(JC2_PGO_DEFS JC2_PGO_GENERATE=1)
  message(STATUS "jc2 PGO mode: GENERATE")
elseif(JC2_PGO STREQUAL "use")
  if(JC2_PGO_DIR STREQUAL "")
    message(FATAL_ERROR "JC2_PGO=use requires JC2_PGO_DIR")
  endif()
  set(JC2_PGO_FLAGS "-fprofile-use=${JC2_PGO_DIR}" -fprofile-correction -fno-profile-values -fprofile-partial-training -Wno-missing-profile -Wno-coverage-mismatch)
  message(STATUS "jc2 PGO mode: USE (${JC2_PGO_DIR})")
endif()

set(JC2_GPU "${RENUT_UPSTREAM_DIR}/src/renut_engine/gpu")
set(JC2_TRANSLATOR "${RENUT_UPSTREAM_DIR}/thirdparty/reblue-XenosRecomp")

set(PLUME_PLATFORM_SWITCH ON CACHE BOOL "" FORCE)
set(PLUME_SWITCH_DEVKITPRO "/opt/devkitpro" CACHE PATH "" FORCE)
set(PLUME_SWITCH_NO_NVK ON CACHE BOOL "" FORCE)
set(PLUME_DEKO3D ON CACHE BOOL "" FORCE)
set(PLUME_SWITCH_UAM_DIR "${RENUT_UPSTREAM_DIR}/thirdparty/uam" CACHE PATH "" FORCE)
add_subdirectory("${RENUT_UPSTREAM_DIR}/thirdparty/plume" "${CMAKE_BINARY_DIR}/plume")
get_target_property(_jc2_plume_srcs plume SOURCES)
list(TRANSFORM _jc2_plume_srcs REPLACE ".*/plume_deko3d\\.cpp$" "${JC2_ROOT}/integration/renut_overrides/patched_plume_deko3d.cpp")
list(TRANSFORM _jc2_plume_srcs REPLACE ".*/plume_deko3d_commands\\.cpp$" "${JC2_ROOT}/integration/renut_overrides/patched_plume_deko3d_commands.cpp")
set_property(TARGET plume PROPERTY SOURCES "${_jc2_plume_srcs}")
target_include_directories(plume PRIVATE "${JC2_ROOT}/adapter")
message(STATUS "jc2 plume SOURCES = ${_jc2_plume_srcs}")
target_compile_options(plume PRIVATE -O3 ${JC2_PGO_FLAGS})

file(GLOB jc2_zstd_sources "${JC2_TRANSLATOR}/thirdparty/zstd/lib/common/*.c"
                           "${JC2_TRANSLATOR}/thirdparty/zstd/lib/decompress/*.c")
add_library(jc2_renut_zstd STATIC ${jc2_zstd_sources})
target_compile_definitions(jc2_renut_zstd PRIVATE ZSTD_DISABLE_ASM)
target_include_directories(jc2_renut_zstd PUBLIC "${JC2_TRANSLATOR}/thirdparty/zstd/lib")

add_library(jc2_renut_smolv STATIC "${JC2_TRANSLATOR}/thirdparty/smol-v/source/smolv.cpp")
target_include_directories(jc2_renut_smolv PUBLIC "${JC2_TRANSLATOR}/thirdparty/smol-v/source")

add_library(jc2_renut_xxhash STATIC "${JC2_TRANSLATOR}/thirdparty/xxHash/xxhash.c")
target_include_directories(jc2_renut_xxhash PUBLIC "${JC2_TRANSLATOR}/thirdparty/xxHash")

set(jc2_core_sources
    "${JC2_GPU}/backend/backend.cpp"
    "${JC2_GPU}/backend/gpu_profile.cpp"
    "${JC2_GPU}/backend/memory_report.cpp"
    "${JC2_GPU}/backend/native_window.cpp"
    "${JC2_GPU}/backend/present.cpp"
    "${JC2_ROOT}/integration/renut_overrides/patched_queued.cpp"
    "${JC2_GPU}/backend/render_thread.cpp"
    "${JC2_GPU}/backend/video.cpp"
    "${JC2_GPU}/guest/callbacks.cpp"
    "${JC2_ROOT}/integration/renut_overrides/patched_command_buffers.cpp"
    "${JC2_GPU}/guest/guest_records.cpp"
    "${JC2_GPU}/overlay/app_integration.cpp"
    "${JC2_ROOT}/integration/renut_overrides/patched_overlay_drawer.cpp"
    "${JC2_GPU}/overlay/overlay_ui.cpp"
    "${JC2_ROOT}/integration/renut_overrides/patched_draw.cpp"
    "${JC2_ROOT}/integration/renut_overrides/patched_format.cpp"
    "${JC2_GPU}/render/graphics_options.cpp"
    "${JC2_GPU}/render/pipeline.cpp"
    "${JC2_GPU}/render/shader_library.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/renut_overrides/patched_surfaces.cpp"
    "${JC2_GPU}/render/texture_layout.cpp"
    "${JC2_ROOT}/integration/renut_overrides/patched_textures.cpp"
    "${JC2_GPU}/render/upload_ring.cpp"
    "${JC2_GPU}/render/vertex_format.cpp"
    "${JC2_GPU}/banjo_renut_deko3d.cpp"
    "${JC2_ROOT}/build/renut-switch/shader_cache_switch.cpp"
    "${JC2_ROOT}/build/renut-switch/deko3d_glsl_switch.cpp")

add_library(jc2_renut_core OBJECT ${jc2_core_sources})
target_compile_definitions(jc2_renut_core PRIVATE
    RENUT_RECOMP TIMESHIFT_RECOMP
    TIMESHIFT_DEV_BUILD=0 TIMESHIFT_DETAILED_TELEMETRY=0
    SA2_SWITCH_NO_NVK=1 REXGLUE_PLATFORM_SWITCH=1
    FMT_HEADER_ONLY SPDLOG_FMT_EXTERNAL)
target_include_directories(jc2_renut_core BEFORE PRIVATE
    "${JC2_ROOT}/integration/include"
    "${JC2_ROOT}/build/include"
    "${JC2_ROOT}/adapter"
    "${JC2_TRANSLATOR}/thirdparty/xxHash")
target_include_directories(jc2_renut_core PRIVATE
    "${JC2_ROOT}/build/renut-switch"
    "${RENUT_UPSTREAM_DIR}/src"
    "${JC2_GPU}/shaders"
    "${REXGLUE_SDK_DIR}/include"
    "${JC2_GPU}/../sa2_compat"
    "${REXGLUE_SDK_DIR}/src/core"
    "${REXGLUE_SDK_THIRDPARTY}/simde"
    "${REXGLUE_SDK_THIRDPARTY}/fmt/include"
    "${REXGLUE_SDK_THIRDPARTY}/spdlog/include"
    "${REXGLUE_SDK_THIRDPARTY}/imgui"
    "${REXGLUE_SDK_THIRDPARTY}/o1heap/o1heap"
    "${JC2_TRANSLATOR}/XenosRecomp")
target_link_libraries(jc2_renut_core PRIVATE plume jc2_renut_zstd jc2_renut_smolv jc2_renut_xxhash)
target_compile_options(jc2_renut_core PRIVATE -O3 -fno-math-errno -ffp-contract=fast -ftls-model=local-exec -fomit-frame-pointer ${JC2_PGO_FLAGS})
if(JC2_PGO_DEFS)
  target_compile_definitions(jc2_renut_core PRIVATE ${JC2_PGO_DEFS})
endif()

get_target_property(jc2_core_includes jc2_renut_core INCLUDE_DIRECTORIES)
get_target_property(jc2_core_defines jc2_renut_core COMPILE_DEFINITIONS)

macro(jc2_adapter_lib name)
  add_library(${name} OBJECT ${ARGN})
  target_include_directories(${name} BEFORE PRIVATE
      "${JC2_ROOT}/integration/include"
      "${JC2_ROOT}/build/include"
      "${JC2_ROOT}/adapter"
      "${JC2_TRANSLATOR}/thirdparty/xxHash")
  target_include_directories(${name} PRIVATE ${jc2_core_includes})
  target_compile_definitions(${name} PRIVATE ${jc2_core_defines})
  target_link_libraries(${name} PRIVATE plume)
  target_compile_options(${name} PRIVATE -O3 -ftls-model=local-exec -fomit-frame-pointer ${JC2_PGO_FLAGS})
endmacro()

jc2_adapter_lib(jc2_renut_tuning "${JC2_ROOT}/adapter/renut_tuning_shims.cpp")
add_library(jc2_renut_pgo OBJECT "${JC2_ROOT}/adapter/jc2_pgo.cpp")
target_include_directories(jc2_renut_pgo BEFORE PRIVATE "${JC2_ROOT}/adapter")
target_compile_definitions(jc2_renut_pgo PRIVATE ${jc2_core_defines})
target_compile_options(jc2_renut_pgo PRIVATE -O2 -ftls-model=local-exec)

if(DEFINED ENV{LSFG_THIRD_PARTY_DIR} AND NOT "$ENV{LSFG_THIRD_PARTY_DIR}" STREQUAL "")
  set(_default_lsfg_tp "$ENV{LSFG_THIRD_PARTY_DIR}")
else()
  get_filename_component(_default_lsfg_tp "${JC2_ROOT}/../megabonk-nx-installer/thirdparty" ABSOLUTE)
endif()
set(LSFG_THIRD_PARTY_DIR "${_default_lsfg_tp}" CACHE PATH "lsfg-deko3d and spirv-cross thirdparty root")

add_library(jc2_lsfg OBJECT
    "${JC2_ROOT}/adapter/jc2_lsfg.cpp"
    "${JC2_ROOT}/integration/lsfg/lsfg_dxbc.cpp"
    "${JC2_ROOT}/integration/lsfg/lsfg_prepare.cpp"
    "${JC2_ROOT}/integration/lsfg/lsfg_translate.cpp")
target_include_directories(jc2_lsfg BEFORE PRIVATE
    "${JC2_ROOT}/adapter"
    "${JC2_ROOT}/integration/lsfg"
    "${LSFG_THIRD_PARTY_DIR}/lsfg-deko3d/include"
    "${LSFG_THIRD_PARTY_DIR}/spirv-cross")
target_compile_definitions(jc2_lsfg PRIVATE __SWITCH__)
target_compile_options(jc2_lsfg PRIVATE -O2 -ftls-model=local-exec -fexceptions -Wno-unused-function -Wno-sign-compare)
jc2_adapter_lib(jc2_renut_resource_hooks
    "${JC2_GPU}/d3d/hooks/shader.cpp"
    "${JC2_ROOT}/adapter/shader_capture.cpp"
    "${JC2_ROOT}/adapter/shader_resource_hooks.cpp"
    "${JC2_ROOT}/adapter/shader_runtime_bridge.cpp")
target_link_libraries(jc2_renut_resource_hooks PRIVATE jc2_renut_zstd jc2_renut_smolv jc2_renut_xxhash)
jc2_adapter_lib(jc2_renut_device_calls
    "${JC2_ROOT}/adapter/device_bootstrap.cpp"
    "${JC2_ROOT}/adapter/device_guest_calls.cpp")
jc2_adapter_lib(jc2_renut_draw_hooks
    "${JC2_ROOT}/adapter/draw_hooks.cpp"
    "${JC2_ROOT}/adapter/draw_runtime_bridge.cpp"
    "${JC2_ROOT}/adapter/fast_hooks.cpp")
jc2_adapter_lib(jc2_renut_tiling
    "${JC2_ROOT}/adapter/tiling.cpp"
    "${JC2_ROOT}/adapter/tiling_guest_calls.cpp")
jc2_adapter_lib(jc2_renut_sources
    "${JC2_ROOT}/adapter/source_memory.cpp"
    "${JC2_ROOT}/adapter/source_runtime.cpp")
jc2_adapter_lib(jc2_renut_lifecycle
    "${JC2_ROOT}/adapter/command_buffer_hooks.cpp"
    "${JC2_ROOT}/adapter/device_registry.cpp"
    "${JC2_ROOT}/adapter/device_lifecycle_hooks.cpp"
    "${JC2_ROOT}/adapter/device_lifecycle_runtime.cpp")
jc2_adapter_lib(jc2_renut_sdk_tiling
    "${JC2_ROOT}/adapter/sdk_tiling_host.cpp"
    "${JC2_ROOT}/adapter/tiling_hooks.cpp")
jc2_adapter_lib(jc2_renut_fence_query "${JC2_ROOT}/adapter/fence_query_hooks.cpp")
jc2_adapter_lib(jc2_renut_fence_wait
    "${JC2_ROOT}/adapter/fence_read.cpp"
    "${JC2_ROOT}/adapter/fence_wait_hooks.cpp")
jc2_adapter_lib(jc2_renut_device_cleanup
    "${JC2_ROOT}/adapter/device_cleanup.cpp"
    "${JC2_ROOT}/adapter/device_cleanup_runtime.cpp")
jc2_adapter_lib(jc2_renut_callback_hooks "${JC2_ROOT}/adapter/callback_hooks.cpp")
jc2_adapter_lib(jc2_renut_presentation_hooks "${JC2_ROOT}/adapter/presentation_hooks.cpp")
