# AGENTS.md

## Project Overview

`node-audio` is a Node.js N-API native addon (`audio.node`) written in C/C++17 and built with CMake (`cmake-js`) + Conan 2. It provides:
- Cross-platform system/microphone volume and mute control (Windows WASAPI, macOS CoreAudio, Linux ALSA)
- Media processing and screen/audio recording via FFmpeg (`ENABLE_FFMPEG=ON`) or standalone WebM muxing (`ENABLE_FFMPEG=OFF`)
- Encrypted media I/O (`src/encrypt`, JoyTest v1/v2 formats)

## Repository Layout

- `index.js`: Runtime addon loader. Resolves `audio.node` from `bin/build32` / `bin/build64` (Windows/macOS), `bin/amd64` / `bin/arm64` (Linux), or `out/build64d/Debug` on Windows when `DEBUG` env var is set.
- `CMakeLists.txt`: Main CMake build definition. Produces `audio` (`audio.node` or `audio-noffmpeg.node`), `webmdll` (`webm` or `webm-noffmpeg`), and `ffprobe` (when `ENABLE_FFMPEG=ON`). Post-build copies outputs and FFmpeg runtime binaries to `bin/<build-dir-name>/`.
- `cmake/Findffmpeg.cmake`: Custom FFmpeg finder using `$ENV{FFMPEG_ROOT}` and `${FFMPEG_ROOT}`.
- `conanfile.txt`: Conan dependencies (`openssl/3.5.4`, `zlib/1.3.1` transitive).
- `Makefile`: Cross-platform build orchestration (Windows, Linux, macOS).
- `gen.ps1` / `build.bat` / `dbg.ps1` / `publish.ps1`: Windows PowerShell/batch build, debug, and signing/upload scripts.
- `src/`:
  - `audio-napi.cc`, `napi_help.*`, `addon_api.h`: N-API entry points and bindings.
  - `av_api.cc`, `recorder_api.*`, `screen_capturer.*`, `fixwebm.*`, `combine.*`, `duration.*`, `get_volume.cc`, `check_av.cc`, `metatags.*`, `buffer_io.*`, `ffmpeg*.c`, `ffprobe.c`: FFmpeg-backed media features.
  - `webm_muxer_ffmpeg.cc` (FFmpeg mode) / `webm_muxer.cc`, `sample_muxer_metadata.*`, `webvtt/` (no-FFmpeg mode, backed by `libwebm/` submodule).
  - `avcpp/`: Embedded C++ FFmpeg wrapper library.
  - `encrypt/`: `joye_writer.c`, `joye_reader.c` and C test binaries (`test_writer`, `test_reader`, `test_joye_reader_v2`).
  - `compat/`: Platform compatibility headers (Windows C11 atomics, pthreads, UTF-8 helpers, etc.).
- `toolchains/`: CMake cross-compilation toolchains (`linux-arm64-toolchain.cmake`, `linux-loong64-toolchain.cmake`).
- `libwebm/`: Git submodule used when `ENABLE_FFMPEG=OFF`.
- `test/`: Jest tests (`jest.config.js` sets `rootDir: "./test"`) and manual Node.js test scripts.

## Build Commands

### Windows (via `Makefile` + GNU Make)

Prerequisites: Visual Studio 2022 (`v143`), `cmake`, `cmake-js`, `conan`, GNU `make`.

- Full configure + build (Release, Electron v20.3.12 headers, `ENABLE_FFMPEG=ON` by default):
  - `make` or `make build` — builds both `win-x86` (`out/build32` -> `bin/build32`) and `win-x64` (`out/build64` -> `bin/build64`)
  - `make win-x86` / `make win-x64` — single architecture
- No-FFmpeg builds (`ENABLE_FFMPEG=OFF`, produces `audio-noffmpeg.node` and `webm-noffmpeg.dll`):
  - `make win-noffmpeg`, `make win-x86-noffmpeg`, `make win-x64-noffmpeg`
- Build both FFmpeg and no-FFmpeg variants:
  - `make win-all`
- Incremental build only (skips `conan install` and `cmake-js configure`, equivalent to `build.bat`):
  - `make win-build`
- Clean Windows build directories (`out/build32`, `out/build64`, `build`):
  - `make clean`
- Deploy (calls `publish.ps1` to sign and `scp` deliverables):
  - `make deploy` / `make win-deploy`

#### Windows Environment Variables

- FFmpeg path precedence:
  - 32-bit: `FFMPEG_WIN32` > `FFMPEG_X86` > `FFMPEG_ROOT` > `C:\dev\cpp\FFmpeg\out\ffbuild`
  - 64-bit: `FFMPEG_WIN64` > `FFMPEG_X64` > `FFMPEG_ROOT` > `C:\dev\cpp\FFmpeg\out\ffbuild64`
- Optional overrides:
  - `ELECTRON_MIRROR` (default `https://electronjs.org/headers`)
  - `ELECTRON_VERSION` (default `20.3.12`)
  - `ENABLE_FFMPEG` (default `ON`)

### Linux / macOS (via `Makefile`)

- Linux: `make` (`linux-x64`, `linux-arm64`), `make linux-loong64`. Override FFmpeg paths via `FFMPEG_AMD64` / `FFMPEG_ARM64`.
- macOS: `make` (`mac-x64`, `mac-arm64`).

## Testing & Debugging

- Jest test suite (`package.json` `"test": "jest"`, config in `jest.config.js` with `rootDir: "./test"`):
  - `pnpm test` or `npx jest`
  - Note: Windows builds target Electron (`--runtime=electron -v 20.3.12`); standalone `node` tests rely on N-API (`NAPI_VERSION=8`) compatibility and matching `bin/` outputs.
- C encryption tests (built automatically on Windows): `out/build64/Release/test_writer.exe`, `test_reader.exe`, `test_joye_reader_v2.exe`.
- Enable verbose FFmpeg logging at runtime by setting `JOY_AVLOG=1`.

## Code & Build Conventions

- **Formatting**: `.clang-format` sets `IncludeBlocks: Preserve`, `SortIncludes: Never`, `ColumnLimit: 100`. Do not reorder existing `#include` blocks unnecessarily.
- **Compiler settings**:
  - C++17 (`CMAKE_CXX_STANDARD 17`), hidden symbol visibility by default (`CMAKE_CXX_VISIBILITY_PRESET hidden`).
  - Windows uses static MSVC CRT (`MultiThreaded$<$<CONFIG:Debug>:Debug>`), `/utf-8`, `UNICODE`/`_UNICODE`, and `/experimental:c11atomics /std:c11` for C/N-API targets.
  - Linux hides OpenSSL symbols via `openssl-hide.map`.
- **CMake cache gotchas**:
  - `CMakeLists.txt` reads `$ENV{FFMPEG_ROOT}` at configure time to glob FFmpeg shared libraries/binaries for post-build copying, and `cmake/Findffmpeg.cmake` caches `FFMPEG_*` paths in `CMakeCache.txt`. Run `make clean` (or remove the `out/build*` directory) when changing `FFMPEG_ROOT`.
- **Submodules & artifacts**:
  - `libwebm/` is a git submodule; do not delete it on Windows (`make clean` on non-Windows runs `rm -rf libwebm/`, be careful when running `clean` on Linux/macOS).
  - Do not commit generated artifacts (`out/`, `bin/`, `*.node`, `*.dll`, `*.exe`, or sample `*.mp4`/`*.webm` test files in the root directory).
