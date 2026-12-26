# PvZ-Portable

[中文说明](README_zh.md)

A portable, open-source reimplementation of *Plants vs. Zombies* (1.2.0.1073 GOTY Edition) built on the PopCap SexyAppFramework, migrated to **SDL3** with **Vulkan** and **OpenGL ES 2.0** rendering backends.

This fork is based on the community project [PvZ-Portable](https://github.com/wszqkzqk/PvZ-Portable), with an SDL2 → SDL3 migration and a self-contained (no vcpkg) build system.

> **This repository does not contain any game assets.** You must own a legitimate copy of the game and provide its `main.pak` and `properties/` directory at runtime. All game content remains the property of PopCap Games / Electronic Arts.

## Features

- **SDL3** for windowing, input, audio and threading (replaces SDL2).
- **SDL3_mixer** playback with libopenmpt, mpg123, Vorbis and Ogg support.
- **Two rendering backends**
  - Vulkan (default, used when available)
  - OpenGL ES 2.0, with a desktop OpenGL 2.1 compatibility fallback
  - Automatic fallback from Vulkan to OpenGL if Vulkan initialization fails.
- **Dedicated render thread** (used when available; falls back to direct rendering).
- **Widescreen 1280×720 layout** with a widened playfield, displayed at a fixed 16:9 aspect ratio.
- **Demo recording / playback** compatible with the original game.
- **Android** port with an in-app import UI for game resources and save data.
- Optional build switches: community bug fixes, low-memory mode, debug cheats.

## Supported platforms

| Platform | Architecture | Output |
| --- | --- | --- |
| Windows | x64 (MSVC) | `pvz-portable.exe` + `SDL3.dll` |
| Android | arm64-v8a | `libmain.so` packaged in an APK |

The self-contained CMake configuration is limited to these two platforms by the prebuilt libraries under `ext/Library`.

## Dependencies

The build expects the following directory layout. `ext/` is **not tracked by Git** (see `.gitignore`); prepare it locally before configuring.

```text
ext/
├── SDL3/                       # SDL3 source tree (contains its own CMakeLists.txt)
├── Library/
│   ├── include/                # SDL3_mixer headers + codec headers
│   │   ├── SDL3_mixer/
│   │   ├── libopenmpt/
│   │   ├── vorbis/, ogg/
│   │   ├── spng.h, turbojpeg.h, mpg123.h, ...
│   └── lib/
│       ├── x64/                # Windows x64 static libraries (.lib)
│       └── arm64/              # Android arm64 static libraries (.a)
│           # SDL3_mixer, libopenmpt, mpg123/out123/syn123,
│           # vorbisfile/vorbis/ogg, spng/turbojpeg, libpng16, jpeg, zlib
└── VulkanSDK/
    ├── include/vulkan/
    └── lib/x64/vulkan-1.lib
```

Notes:

- Windows prebuilt libraries are built with the static MSVC runtime (`/MT`); the project therefore sets `CMAKE_MSVC_RUNTIME_LIBRARY` accordingly.
- On Windows SDL3 is built as a shared library (`SDL3.dll` is copied next to the executable automatically).
- On Android SDL3 and SDL3_mixer are linked statically into `libmain.so`.

## Building

### Windows (Visual Studio 2022)

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

The executable is written to `build/Release/`. Copy `main.pak` and `properties/` there (or pass `-resdir`).

### Android

Requirements: Android Studio / Android SDK 35, NDK `29.0.14206865`, CMake `3.22.1+`, JDK 17, Gradle 8.6 (wrapper included).

```powershell
cd android
.\gradlew assembleDebug     # or assembleRelease
```

APK output: `android/app/build/outputs/apk/<variant>/`.

`android/local.properties` (SDK path) is machine-specific and ignored by Git.

### CMake options

| Option | Default | Description |
| --- | --- | --- |
| `PVZ_DEBUG` | ON for Debug builds | Enables `PVZ_DEBUG` (cheats and hidden features) |
| `CONSOLE` | ON for Debug builds | Shows a console window on Windows |
| `DO_FIX_BUGS` | OFF | Community fixes for original 1.2.0.1073 bugs |
| `LOW_MEMORY` | OFF | Low-memory mode |

## Running

Place `main.pak` and the `properties/` folder in the game's resource directory:

- Windows: next to `pvz-portable.exe`.
- Android: import them through the launcher's **Import Game Resources** screen (ZIP or folder).

On Android the app also lets you export/import save data before starting the game.

### Command-line options

| Parameter | Description |
| --- | --- |
| `-renderer vulkan` | Force the Vulkan backend |
| `-renderer gl` / `-renderer gles2` | Force the OpenGL backend |
| `-resdir <path>` | Override the resource directory |
| `-savedir <path>` | Override the save directory |
| `-play [file]` | Play a demo recording |
| `-playnum <n>` | Play the n-th demo recording |
| `-record [file]` | Record a demo |
| `-recnum <n>` | Limit the number of stored recordings |
| `-renderthread-direct` | Disable the dedicated render thread |
| `-uncapfps` | Remove the render frame-rate cap (logic still advances at a fixed step); intended for testing |
| `-screensaver` | Run in screensaver mode |
| `-version` | Print version information and exit |
| `-license` / `-copyright` | Print the license notice and exit |
| `-crash` | Deliberately trigger a crash for testing |

Parameters also accept the `-name=value` form. Unknown parameters are rejected.

## License and credits

- SexyAppFramework sources originate from PopCap Games and are distributed under the [PopCap Games Framework License](src/SexyAppFramework/LICENSE); modified files carry `LGPL-3.0-or-later AND LicenseRef-PopCap` SPDX headers.
- SDL3, SDL3_mixer, libopenmpt and the other bundled dependencies are covered by their respective licenses.
- Game assets (`main.pak`, `properties/`, artwork, audio) are **not** part of this project and must not be redistributed with it.

Based on [PvZ-Portable](https://github.com/wszqkzqk/PvZ-Portable) by wszqkzqk and contributors.
