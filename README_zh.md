# PvZ-Portable

[English](README.md)

基于 PopCap SexyAppFramework 的《植物大战僵尸》（1.2.0.1073 GOTY 版）开源可移植重制，现已迁移到 **SDL3**，提供 **Vulkan** 与 **OpenGL ES 2.0** 两套渲染后端。

本项目源自社区项目 [PvZ-Portable](https://github.com/wszqkzqk/PvZ-Portable)，完成了 SDL2 → SDL3 迁移，并改用自包含（不依赖 vcpkg）的构建方式。

> **本仓库不包含任何游戏资源。** 你需要拥有正版游戏，并在运行时提供 `main.pak` 与 `properties/` 目录。所有游戏内容版权归 PopCap Games / Electronic Arts 所有。

## 特性

- 窗口、输入、音频与线程全部改用 **SDL3**（替代 SDL2）。
- **SDL3_mixer** 音频播放，支持 libopenmpt、mpg123、Vorbis、Ogg。
- **两套渲染后端**
  - Vulkan（默认，可用时优先使用）
  - OpenGL ES 2.0，桌面 OpenGL 2.1 兼容回退
  - Vulkan 初始化失败时自动回退到 OpenGL。
- **独立渲染线程**（可用时启用，否则退化为直接渲染）。
- **宽屏 1280×720 布局**，战场横向加宽，画面按 16:9 比例显示。
- **录像录制 / 回放**，兼容原版游戏格式。
- **Android** 移植版，内置游戏资源与存档的导入界面。
- 可选构建开关：社区 Bug 修复、低内存模式、调试作弊。

## 支持平台

| 平台 | 架构 | 产物 |
| --- | --- | --- |
| Windows | x64（MSVC） | `pvz-portable.exe` + `SDL3.dll` |
| Android | arm64-v8a | 打包进 APK 的 `libmain.so` |

受 `ext/Library` 预编译库限制，自包含 CMake 配置目前仅支持上述两个平台。

## 依赖

构建前请准备如下目录结构。`ext/` **不纳入 Git 版本管理**（见 `.gitignore`），需要本地自行准备：

```text
ext/
├── SDL3/                       # SDL3 源码树（自带 CMakeLists.txt）
├── Library/
│   ├── include/                # SDL3_mixer 与编解码库头文件
│   │   ├── SDL3_mixer/
│   │   ├── libopenmpt/
│   │   ├── vorbis/、ogg/
│   │   ├── spng.h、turbojpeg.h、mpg123.h …
│   └── lib/
│       ├── x64/                # Windows x64 静态库（.lib）
│       └── arm64/              # Android arm64 静态库（.a）
│           # SDL3_mixer、libopenmpt、mpg123/out123/syn123、
│           # vorbisfile/vorbis/ogg、spng/turbojpeg、libpng16、jpeg、zlib
└── VulkanSDK/
    ├── include/vulkan/
    └── lib/x64/vulkan-1.lib
```

说明：

- Windows 预编译库使用静态 MSVC 运行时（`/MT`），因此项目相应设置了 `CMAKE_MSVC_RUNTIME_LIBRARY`。
- Windows 下 SDL3 构建为动态库，`SDL3.dll` 会在构建后自动拷贝到可执行文件旁。
- Android 下 SDL3 与 SDL3_mixer 均静态链接进 `libmain.so`。

## 构建

### Windows（Visual Studio 2022）

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

可执行文件位于 `build/Release/`。将 `main.pak` 与 `properties/` 复制到该目录（或使用 `-resdir` 指定）。

### Android

环境要求：Android Studio / Android SDK 35、NDK `29.0.14206865`、CMake `3.22.1+`、JDK 17、Gradle 8.6（已附带 wrapper）。

```powershell
cd android
.\gradlew assembleDebug     # 或 assembleRelease
```

APK 输出位置：`android/app/build/outputs/apk/<variant>/`。

`android/local.properties`（SDK 路径）属于本机配置，已被 Git 忽略。

### CMake 选项

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `PVZ_DEBUG` | Debug 构建为 ON | 启用 `PVZ_DEBUG`（作弊与隐藏功能） |
| `CONSOLE` | Debug 构建为 ON | Windows 下显示控制台窗口 |
| `DO_FIX_BUGS` | OFF | 修复原版 1.2.0.1073 的社区 Bug |
| `LOW_MEMORY` | OFF | 低内存模式 |

## 运行

将 `main.pak` 与 `properties/` 放入游戏的资源目录：

- Windows：与 `pvz-portable.exe` 同级。
- Android：在启动器的「Import Game Resources」界面导入（ZIP 或文件夹）。

Android 端在开始游戏前还可以导出 / 导入存档。

### 命令行参数

| 参数 | 说明 |
| --- | --- |
| `-renderer vulkan` | 强制使用 Vulkan 后端 |
| `-renderer gl` / `-renderer gles2` | 强制使用 OpenGL 后端 |
| `-resdir <path>` | 指定资源目录 |
| `-savedir <path>` | 指定存档目录 |
| `-play [file]` | 回放录像 |
| `-playnum <n>` | 回放第 n 个录像 |
| `-record [file]` | 录制录像 |
| `-recnum <n>` | 限制保留的录像数量 |
| `-renderthread-direct` | 关闭独立渲染线程 |
| `-uncapfps` | 解除渲染帧率上限（逻辑帧仍按固定步长推进），测试用 |
| `-screensaver` | 以屏保模式运行 |
| `-version` | 输出版本信息后退出 |
| `-license` / `-copyright` | 输出许可证信息后退出 |
| `-crash` | 主动触发崩溃，测试用 |

参数同样支持 `-名称=值` 的写法；未知参数会导致启动失败。

## 许可证与致谢

- SexyAppFramework 源码来自 PopCap Games，遵循 [PopCap Games Framework License](src/SexyAppFramework/LICENSE)；被修改的文件带有 `LGPL-3.0-or-later AND LicenseRef-PopCap` SPDX 标识。
- SDL3、SDL3_mixer、libopenmpt 及其他随附依赖遵循各自的许可证。
- 游戏资源（`main.pak`、`properties/`、美术与音频）**不属于**本项目，不得随本项目分发。

基于 wszqkzqk 及贡献者的 [PvZ-Portable](https://github.com/wszqkzqk/PvZ-Portable)。
