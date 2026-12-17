# foobar - ReXGlue Recompiled Project
#
# SDK boilerplate lives in generated/rexglue.cmake.

cmake_minimum_required(VERSION 3.25)
project(foobar LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(generated/rexglue.cmake)

# The SDK can also regenerate sources during a direct Ninja build. In that case
# apply the same passes as rebuild.ps1 before any of the generated files compile.
if(WIN32)
    find_program(TF3_POWERSHELL NAMES pwsh powershell REQUIRED)
    set(TF3_PASS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../tools")
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_SOURCE_DIR}/generated/default/codegen.build.stamp"
        APPEND
        COMMAND "${TF3_POWERSHELL}" -NoProfile -NonInteractive -File "${TF3_PASS_DIR}/patch_pch.ps1"
            -Project "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMAND "${TF3_POWERSHELL}" -NoProfile -NonInteractive -File "${TF3_PASS_DIR}/dcbt_pass.ps1"
            -Generated "${CMAKE_CURRENT_SOURCE_DIR}/generated/default"
    )
endif()

# Sources
set(FOOBAR_SOURCES
    src/main.cpp
    src/tf3_patches.cpp
)

if(WIN32)
    add_executable(foobar WIN32 ${FOOBAR_SOURCES})
else()
    add_executable(foobar ${FOOBAR_SOURCES})
endif()

rexglue_setup_target(foobar GPU_PLUGINS xenos)

# Linker map (out\build\...\foobar.map): host address -> sub_XXXXXXXX, for tf3_perf_log samples.
target_link_options(foobar PRIVATE "-Wl,/MAP:$<TARGET_FILE_DIR:foobar>/foobar.map")

# Recompiled guest code: use AVX2/BMI/LZCNT (both target PCs: Ryzen 5000U, i7-12700H).
# No FMA and no contraction, so floating-point results stay identical to plain SSE.
# Patched GPU plugin (gpu_plugin, see its CMakeLists.txt): copied over the SDK's
# rexgpu-xenos.dll after the SDK's own POST_BUILD staging.
set(FOOBAR_PATCHED_GPU_PLUGIN "${CMAKE_CURRENT_SOURCE_DIR}/../gpu_plugin/out/rexgpu-xenos.dll")
if(EXISTS "${FOOBAR_PATCHED_GPU_PLUGIN}")
    add_custom_command(TARGET foobar POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy "${FOOBAR_PATCHED_GPU_PLUGIN}" "$<TARGET_FILE_DIR:foobar>/rexgpu-xenos.dll"
        COMMENT "Installing patched rexgpu-xenos.dll")
endif()

# Settings launcher (launcher, build_launcher.ps1): TF3Launcher.exe next to foobar.exe.
set(FOOBAR_LAUNCHER "${CMAKE_CURRENT_SOURCE_DIR}/../launcher/out/TF3Launcher.exe")
if(EXISTS "${FOOBAR_LAUNCHER}")
    add_custom_command(TARGET foobar POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy "${FOOBAR_LAUNCHER}" "$<TARGET_FILE_DIR:foobar>/TF3Launcher.exe"
        COMMENT "Installing TF3Launcher.exe")
endif()
if(TARGET foobar_recomp AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Steam Deck build: same instruction set (Van Gogh / Zen 2 has AVX2, BMI2, LZCNT, F16C),
    # scheduling tuned for Zen 2.
    target_compile_options(foobar_recomp PRIVATE
        -mavx2 -mfma -mbmi -mbmi2 -mlzcnt -mpopcnt -mf16c -ffp-contract=off -mtune=znver2)
    # -mfma: the generated std::fma (PPC fmadd*) becomes one vfmadd instruction instead of a
    # ucrtbase call (a slow software routine under Wine). Same result (fma rounds once either
    # way); -ffp-contract=off still keeps separate multiplies and adds unfused.
endif()

# rebuild.ps1 translates guest dcbt hints in the generated sources. The Deck
# keeps the SDK's normal physical address mapping when calculating these addresses.
option(TF3_PREFETCH "Emit host prefetches for guest dcbt hints" ON)
if(TARGET foobar_recomp AND NOT TF3_PREFETCH)
    target_compile_definitions(foobar_recomp PRIVATE TF3_PREFETCH=0)
endif()

# CPU build options for the recompiled guest code (measured with tools\cpu_ab.ps1, Lenovo L1,
# 2026-11-05: main thread Mcycles/frame 7.46 -> 6.90 with PGO -> 6.24 with PGO + ThinLTO):
#   TF3_PGO   "" | GEN (instrumented; writes %LLVM_PROFILE_FILE%) | path of a .profdata. Default:
#             pgo\tf3.profdata if present (tools\pgo_train.ps1 makes it on the Windows
#             project; same manifest = same generated code, so it fits this build too). Not in git.
#   TF3_LTO   ThinLTO over the generated files (lld-link).
# (Guest memory without volatile, tools\guest_mem_pass.ps1, measured no gain on x86: not used.)
set(TF3_PGO_DEFAULT "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../pgo/tf3.profdata")
    set(TF3_PGO_DEFAULT "${CMAKE_CURRENT_SOURCE_DIR}/../pgo/tf3.profdata")
endif()
set(TF3_PGO "${TF3_PGO_DEFAULT}" CACHE STRING "Profile-guided optimization: empty, GEN or a .profdata path")
option(TF3_LTO "ThinLTO over the recompiled guest code" ON)
if(TARGET foobar_recomp AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    if(TF3_PGO STREQUAL "GEN")
        target_compile_options(foobar_recomp PRIVATE -fprofile-instr-generate)
        target_link_options(foobar PRIVATE -fprofile-instr-generate)
        target_compile_definitions(foobar PRIVATE TF3_PGO_GEN=1)
    elseif(TF3_PGO)
        # Partial profile: code the training runs never reached is "unknown", not cold, so it is
        # optimized as before instead of for size.
        target_compile_options(foobar_recomp PRIVATE "-fprofile-instr-use=${TF3_PGO}"
            -mllvm -partial-profile -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date
            -Wno-profile-instr-missing)
    endif()
    if(TF3_LTO)
        target_compile_options(foobar_recomp PRIVATE -flto=thin)
        target_link_options(foobar PRIVATE -fuse-ld=lld -flto=thin
            "-Wl,/lldltocache:${CMAKE_BINARY_DIR}/lto_cache")
        if(TF3_PGO AND NOT TF3_PGO STREQUAL "GEN")
            target_link_options(foobar PRIVATE "-Wl,/mllvm:-partial-profile")
        endif()
    endif()
endif()
