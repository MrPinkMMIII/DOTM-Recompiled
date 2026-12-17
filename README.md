# DOTM Recompiled

An unofficial static recompilation project for the Xbox 360 edition of **Transformers: Dark of the Moon**. The Windows x64 build uses ReXGlue and a modified Direct3D 12 renderer. Steam Deck runs the Windows build through Proton.

[Инструкция на русском](README.ru.md)

**Source preview.** You need your own legally obtained game files and a Windows build environment. This repository contains the project manifest, host patches, D3D12 plugin changes, shaders, a settings launcher and local build tools. It contains no game executable, translated game code, assets, keys or saves.

## Requirements

- Extracted game directory with `default.xex` and `TransGame/`. Tested revision: title ID `415608A4`, media ID `262F2D45`, version `0.0.0.2`. Other revisions may use different hook addresses.
- Windows x64, AVX2, FMA, BMI2 and a D3D12 GPU.
- Visual Studio C++ x64 tools, LLVM clang++ and lld, Windows SDK with fxc, Ninja, CMake 3.25+ and PowerShell 7.
- [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) Windows x64 install prefix with `bin/rexglue.exe` and the [matching source tree](https://github.com/rexglue/rexglue-sdk/tree/bd833a2) including third-party dependencies. The local development build uses `0.10.0.24-dev.gbd833a2`. The plugin relies on matching SDK internals.

## Build locally

From the repository root in an x64 Visual Studio developer shell, adjust the three example paths. Put clang++, Ninja and CMake on PATH or pass the absolute compiler path with `-Compiler`.

```powershell
pwsh -NoProfile -File .\build.ps1 -Sdk D:\sdk\win-amd64 -SdkSource D:\sdk\source -GameDir D:\games\TF3 -Jobs 4
```

The script compiles the launcher, compute shaders and GPU plugin, generates C++ locally from your game, applies the prefetch patches, configures CMake and builds the host. Use `-ConfigureOnly` to stop before compiling the host. Allow time for code generation and linking. To change hooks edit `foobar_deck/foobar_manifest.toml.in`. The local manifest is recreated on every build.

## Run

1. Put `foobar.exe`, `TF3Launcher.exe`, `rexruntime.dll`, `rexgpu-xenos.dll` and `foobar.toml` from `foobar_deck/out/` in a new local folder. Keep your original game directory named `TF3` in that folder, next to the executable. The build script leaves your game files where they are.
2. Run `TF3Launcher.exe`. Use **Launcher language** to switch between English and Russian. The choice applies immediately and is saved in `TF3Launcher.ini` beside the launcher. The launcher works without the optional menu art and fonts. The included configuration uses 16:10. Select 16:9 for the original aspect ratio.
3. On Steam Deck, transfer that local folder, add the launcher as a non-Steam game and enable Proton. Keep the working directory set to the folder containing the launcher. Back up your local userdata before switching builds.

## Development notes

The D3D12 changes cover render target transfers, direct resolves, texture reuse, occlusion queries, shader translation and pipeline caching. The experimental draw skipping code is disabled by default. Local PGO profiles are excluded. Results may differ from a profile-guided build. Vulkan experiments are separate.

When reporting issues, include the mission, graphics settings, CPU/GPU, driver or Proton version and steps to reproduce. Remove personal data from logs. Do not upload game files, generated code, cache files or memory dumps.

## Credits and notices

Built on [ReXGlue](https://github.com/rexglue/rexglue-sdk) and [Xenia](https://xenia.jp). The frame rate work draws on Sowa_95's Xbox 360 patch. See [third-party notices](NOTICE.md). Unofficial fan project, unaffiliated with the game's publisher or rights holders.
