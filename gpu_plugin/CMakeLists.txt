# Rebuilds the rexgpu-xenos GPU plugin (D3D12) from the ReXGlue SDK 0.10.0 source with our patches,
# linked against the installed SDK's rexruntime. Mirrors the SDK's own build of the plugin
# (src/graphics/CMakeLists.txt + global flags of the SDK's top-level CMakeLists.txt).
#
# Patches (files in patched/ replace the SDK originals):
#   dxbc_translator_fetch.cpp - out-of-bounds vertex fetch words read as 0 (port of xenia-edge
#                               5796dd4; did NOT cure the L2/L5 GPU hangs on its own).
#   dxbc_translator_alu.cpp - scalar maxas/maxasf clamp a0 to [0,255] (port of xenia-canary 674870d88,
#                             AMD 'Graphics lost' / TDR fix).
#   d3d12_command_processor.cpp - tf3_skip_dead_transfers, tf3_msaa_as_1x, tf3_real_occlusion, tf3_gpu_queued_frames, diagnostics (TF3_GPU_DIAG, ...).
#   include/.../d3d12/render_target_cache.h - a getter for the TF3_DEAD_POISON check.
#   draw_extent_estimator.cpp - execute_unclipped_draw_vs_on_cpu on by default, as in Xenia.
#   pipeline_cache.cpp - seek before appending to the pipeline storage: under Wine the first write
#                        after reading the whole file failed, so the Deck never saved new pipelines.
#   d3d12_shared_memory.cpp - upload counters for the TF3_GPU_TIMING log.
#   d3d12_render_target_cache.cpp - tf3_direct_resolve (tf3_shaders/direct_resolve.cs.hlsl, headers
#                                   compiled by tf3_shaders/compile.ps1), resolve statistics.
#   d3d12_texture_cache.cpp - tf3_resolve_textures (direct resolves also write the sampled host
#                             texture, no reload), tf3_texture_only_resolves (such resolves skip
#                             guest memory; tf3_shaders/write_back.cs.hlsl writes it back on demand),
#                             texture load statistics and timing marks.
#   include/.../d3d12/texture_cache.h - the tf3_resolve_textures / texture-only interface.
#   shared_memory.cpp - no heap allocation per request; hooks before requests and uploads for the
#                       texture-only write-back.
#   command_processor.cpp - no register-info lookup per register write (debug builds only).
#   render_target_cache.cpp - tf3_skip_scrambled_transfers: no EDRAM copy between render targets whose
#                              tile rows do not line up (TF3_SCRAMBLED_AB / _POISON / _KEEP).
#
# Build: see build_plugin.ps1. Output: out\rexgpu-xenos.dll

cmake_minimum_required(VERSION 3.25)
project(rexgpu_xenos_patched LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(REX_SDK_SRC "" CACHE PATH "ReXGlue SDK source tree (same version as the installed SDK used for this build)")
find_package(rexglue REQUIRED CONFIG)

set(G "${REX_SDK_SRC}/src/graphics")
set(PLUGIN_SOURCES
    ${G}/plugin_main.cpp
    ${G}/flags.cpp
    ${G}/register_file.cpp
    ${G}/registers.cpp
    ${G}/pipeline/shader/shader.cpp
    ${G}/format/ucode.cpp
    ${G}/sampler_info.cpp
    ${G}/graphics_system.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/command_processor.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/draw_extent_estimator.cpp
    ${G}/util/draw.cpp
    ${G}/packet_disassembler.cpp
    ${G}/primitive_processor.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/render_target_cache.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/shared_memory.cpp
    ${G}/pipeline/texture/cache.cpp
    ${G}/pipeline/shader/interpreter.cpp
    ${G}/pipeline/shader/translator.cpp
    ${G}/pipeline/shader/translator_disasm.cpp
    # DXBC
    ${REX_SDK_SRC}/thirdparty/dxbc/DXBCChecksum.cpp
    ${G}/pipeline/shader/dxbc.cpp
    ${G}/pipeline/shader/dxbc_translator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/dxbc_translator_alu.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/dxbc_translator_fetch.cpp
    ${G}/pipeline/shader/dxbc_translator_memexport.cpp
    ${G}/pipeline/shader/dxbc_translator_om.cpp
    # D3D12 backend
    ${G}/d3d12/graphics_system.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/d3d12_command_processor.cpp
    ${G}/d3d12/primitive_processor.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/d3d12_render_target_cache.cpp
    ${G}/d3d12/shader.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/d3d12_shared_memory.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/d3d12_texture_cache.cpp
    ${G}/d3d12/deferred_command_list.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/pipeline_cache.cpp
)

add_library(rexgpu-xenos SHARED ${PLUGIN_SOURCES})
set_target_properties(rexgpu-xenos PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/out"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/out"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib"
)

# Same global options/definitions as the SDK build (Release).
target_compile_options(rexgpu-xenos PRIVATE
    -fno-strict-aliasing -ffp-model=strict -O3 -fno-char8_t -Wno-unused-variable -msse4.1)
# Like foobar_recomp: every target machine (Lenovo, MSI, Steam Deck) has AVX2/FMA/BMI2, and
# foobar.exe already requires them. -ffp-model=strict keeps contraction off, so float results stay.
option(TF3_PLUGIN_AVX2 "AVX2/BMI2 code generation for the plugin" ON)
if(TF3_PLUGIN_AVX2)
    target_compile_options(rexgpu-xenos PRIVATE -mavx2 -mfma -mbmi -mbmi2 -mlzcnt -mpopcnt -mf16c)
endif()
# PGO / ThinLTO as for foobar_recomp (see foobar\CMakeLists.txt). Profile: gpu_plugin\pgo\plugin.profdata
# (tools\pgo_train.ps1 with an instrumented plugin; not in git).
set(TF3_PLUGIN_PGO_DEFAULT "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/pgo/plugin.profdata")
    set(TF3_PLUGIN_PGO_DEFAULT "${CMAKE_CURRENT_SOURCE_DIR}/pgo/plugin.profdata")
endif()
set(TF3_PLUGIN_PGO "${TF3_PLUGIN_PGO_DEFAULT}" CACHE STRING "Plugin PGO: empty, GEN or a .profdata path")
option(TF3_PLUGIN_LTO "ThinLTO for the plugin" ON)
if(TF3_PLUGIN_PGO STREQUAL "GEN")
    target_compile_options(rexgpu-xenos PRIVATE -fprofile-instr-generate)
    target_link_options(rexgpu-xenos PRIVATE -fprofile-instr-generate)
    target_compile_definitions(rexgpu-xenos PRIVATE TF3_PGO_GEN=1)
elseif(TF3_PLUGIN_PGO)
    target_compile_options(rexgpu-xenos PRIVATE "-fprofile-instr-use=${TF3_PLUGIN_PGO}"
        -mllvm -partial-profile -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date
        -Wno-profile-instr-missing)
endif()
if(TF3_PLUGIN_LTO)
    target_compile_options(rexgpu-xenos PRIVATE -flto=thin)
    target_link_options(rexgpu-xenos PRIVATE -fuse-ld=lld -flto=thin
        "-Wl,/lldltocache:${CMAKE_CURRENT_BINARY_DIR}/lto_cache")
    if(TF3_PLUGIN_PGO AND NOT TF3_PLUGIN_PGO STREQUAL "GEN")
        target_link_options(rexgpu-xenos PRIVATE "-Wl,/mllvm:-partial-profile")
    endif()
endif()
target_compile_definitions(rexgpu-xenos PRIVATE
    NDEBUG REX_PLATFORM_WINDOWS=1 REXGLUE_BUILD_CONFIG="Release")

# Patched files include their siblings with paths relative to the SDK source dir.
target_include_directories(rexgpu-xenos PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/patched/include
    ${G}
    ${G}/d3d12
    ${G}/pipeline/shader
    ${REX_SDK_SRC}/thirdparty/renderdoc
    ${REX_SDK_SRC})

target_precompile_headers(rexgpu-xenos PRIVATE
    <algorithm> <array> <cstddef> <cstdint> <cstring> <functional> <memory> <optional>
    <string> <string_view> <utility> <vector>
    <rex/platform.h> <rex/types.h> <rex/assert.h> <rex/cvar.h> <rex/logging.h>
    <mutex> <unordered_map>
    <rex/math.h> <rex/memory.h> <rex/thread/mutex.h> <rex/system/xmemory.h>
    <rex/graphics/xenos.h> <rex/graphics/registers.h> <rex/graphics/format/ucode.h>
    <rex/graphics/pipeline/shader/shader.h>)
set_source_files_properties(${REX_SDK_SRC}/thirdparty/dxbc/DXBCChecksum.cpp
    PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

target_link_libraries(rexgpu-xenos PRIVATE rex::runtime rex::xxhash d3d12 dxgi dxguid)
# Linker map (out\rexgpu-xenos.map) to resolve tf3_perf_log samples inside the plugin.
target_link_options(rexgpu-xenos PRIVATE "-Wl,/MAP:${CMAKE_CURRENT_SOURCE_DIR}/out/rexgpu-xenos.map")
