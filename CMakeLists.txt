cmake_minimum_required(VERSION 3.12...4.0)

# 版本号由 git tag 派生（见 CMake/ProjectVersion.cmake），必须先于 project() 执行
include(${CMAKE_CURRENT_SOURCE_DIR}/CMake/ProjectVersion.cmake)

project(pvz-portable VERSION ${PVZP_VERSION_PLAIN} LANGUAGES C CXX)

# ============================================================================
# PvZ-Portable 自包含构建（不依赖 vcpkg）
#
# 依赖全部来自仓库内 ext/ 目录：
#   - ext/SDL3                  ：源码构建
#   - ext/Library               ：预编译静态库 + 头文件
#       * SDL3_mixer-static.lib / libSDL3_mixer.a
#       * 编解码库（openmpt/mpg123/vorbis/ogg/zlib/libpng16/jpeg/spng/turbojpeg）
# 支持平台：Windows x64（SDL3 为 DLL，Mixer 为静态库）、Android arm64（全静态链入 main.so）
# ============================================================================

# ext/Library 的预编译静态库为 /MT（LIBCMT）构建，主目标必须使用同一 CRT
if(MSVC)
	set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(CMAKE_GENERATOR MATCHES "Ninja")
	set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
endif()

# ---------- 平台检查与预编译库定位 ----------
if(ANDROID)
	set(PVZ_EXT_LIB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/ext/Library/lib/arm64)
elseif(WIN32)
	set(PVZ_EXT_LIB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/ext/Library/lib/x64)
	# Debug 配置使用 lib/x64/debug 下的调试版静态库（/MTd 构建）
	set(PVZ_EXT_LIB_DIR_DEBUG ${PVZ_EXT_LIB_DIR}/debug)
else()
	message(FATAL_ERROR "当前仅支持 Windows x64 与 Android arm64（受 ext/Library 预编译库限制）")
endif()
set(PVZ_EXT_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/ext/Library/include)

if(WIN32)
	# 按构建配置选择静态库：Debug 走 lib/x64/debug，其余走 lib/x64
	function(pvz_win_lib theOutput theReleaseName theDebugName)
		set(${theOutput}
			$<$<CONFIG:Debug>:${PVZ_EXT_LIB_DIR_DEBUG}/${theDebugName}>
			$<$<NOT:$<CONFIG:Debug>>:${PVZ_EXT_LIB_DIR}/${theReleaseName}>
			PARENT_SCOPE)
	endfunction()

	pvz_win_lib(PVZ_LIB_PNG libpng16.lib libpng16d.lib)
	pvz_win_lib(PVZ_LIB_JPEG jpeg.lib jpeg.lib)
	pvz_win_lib(PVZ_LIB_Z libzs.lib libzsd.lib)

	set(PVZ_CODEC_LIBS
		${PVZ_LIB_PNG}
		${PVZ_LIB_JPEG}
		${PVZ_LIB_Z})
	# SDL3_mixer 静态库及其传递依赖（MSVC 为惰性拉取）
	set(PVZ_MIXER_DEPS)
	foreach(aLibName spng_static turbojpeg openmpt mpg123 out123 syn123 vorbisfile vorbis ogg)
		pvz_win_lib(aLib ${aLibName}.lib ${aLibName}.lib)
		list(APPEND PVZ_MIXER_DEPS ${aLib})
	endforeach()
	list(APPEND PVZ_MIXER_DEPS ${PVZ_LIB_Z} shlwapi)  # mpg123.lib 的 compat.c 引用 PathCombineW 等
else()
	set(PVZ_CODEC_LIBS
		${PVZ_EXT_LIB_DIR}/libpng16.a
		${PVZ_EXT_LIB_DIR}/libjpeg.a
		${PVZ_EXT_LIB_DIR}/libz.a)
	# 按 GNU ld 依赖顺序排列
	set(PVZ_MIXER_DEPS
		${PVZ_EXT_LIB_DIR}/libspng_static.a
		${PVZ_EXT_LIB_DIR}/libturbojpeg.a
		${PVZ_EXT_LIB_DIR}/libopenmpt.a
		${PVZ_EXT_LIB_DIR}/libmpg123.a
		${PVZ_EXT_LIB_DIR}/libout123.a
		${PVZ_EXT_LIB_DIR}/libsyn123.a
		${PVZ_EXT_LIB_DIR}/libvorbisfile.a
		${PVZ_EXT_LIB_DIR}/libvorbis.a
		${PVZ_EXT_LIB_DIR}/libogg.a
		${PVZ_EXT_LIB_DIR}/libz.a)
endif()

# ---------- 游戏特性选项 ----------
if(CMAKE_BUILD_TYPE AND CMAKE_BUILD_TYPE MATCHES "^[Dd][Ee][Bb][Uu][Gg]$")
	set(WIN_CONSOLE_DEFAULT ON)
	set(PVZ_DEBUG_DEFAULT ON)
else()
	set(WIN_CONSOLE_DEFAULT OFF)
	set(PVZ_DEBUG_DEFAULT OFF)
endif()

option(PVZ_DEBUG "Enable PVZ_DEBUG macro to enable cheats, hidden features, etc." ${PVZ_DEBUG_DEFAULT})
option(CONSOLE "Show console on Windows" ${WIN_CONSOLE_DEFAULT})
option(DO_FIX_BUGS "Define DO_FIX_BUGS macro (Community fixes for original game bugs of 1.2.0.1073 GOTY Edition)" OFF)
option(LOW_MEMORY "Enable low memory mode" OFF)

find_package(Threads REQUIRED)

# ---------- SDL3（源码构建）----------
# Windows 使用动态库（构建后拷贝 SDL3.dll），Android 也动态链入 main.so
#if(ANDROID)
#	set(SDL_SHARED OFF CACHE BOOL "Build SDL3 as shared library" FORCE)
#	set(SDL_STATIC ON CACHE BOOL "Build SDL3 static library" FORCE)
#	set(PVZ_SDL3_TARGET SDL3::SDL3-static)
#else()
	set(SDL_SHARED ON CACHE BOOL "Build SDL3 as shared library" FORCE)
	set(SDL_STATIC OFF CACHE BOOL "Build SDL3 static library" FORCE)
	set(PVZ_SDL3_TARGET SDL3::SDL3-shared)
#endif()
set(SDL_TEST_LIBRARY OFF CACHE BOOL "Build the SDL3_test library" FORCE)
set(SDL_TESTS OFF CACHE BOOL "Build the SDL3 tests" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "Build the SDL3 examples" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "Enable installation of SDL3" FORCE)
add_subdirectory(ext/SDL3)

# ---------- SDL3_mixer（预编译静态库）----------
add_library(SDL3_mixer_static STATIC IMPORTED)
if(ANDROID)
	set(PVZ_SDL3_MIXER_LIB ${PVZ_EXT_LIB_DIR}/libSDL3_mixer.a)
else()
	set(PVZ_SDL3_MIXER_LIB ${PVZ_EXT_LIB_DIR}/SDL3_mixer-static.lib)
endif()
set_target_properties(SDL3_mixer_static PROPERTIES
	IMPORTED_LOCATION "${PVZ_SDL3_MIXER_LIB}"
	INTERFACE_INCLUDE_DIRECTORIES "${PVZ_EXT_INCLUDE_DIR}")
if(WIN32)
	set_target_properties(SDL3_mixer_static PROPERTIES
		IMPORTED_LOCATION_DEBUG "${PVZ_EXT_LIB_DIR_DEBUG}/SDL3_mixer-static.lib"
		IMPORTED_LOCATION_RELEASE "${PVZ_EXT_LIB_DIR}/SDL3_mixer-static.lib")
endif()

# ---------- 游戏源码 ----------
file(GLOB SOURCES CONFIGURE_DEPENDS
	src/*.cpp
	src/SexyAppFramework/*.cpp
	src/SexyAppFramework/graphics/*.cpp
	src/SexyAppFramework/imagelib/*.cpp
	src/SexyAppFramework/misc/*.cpp
	src/SexyAppFramework/paklib/*.cpp
	src/SexyAppFramework/sound/*.cpp
	src/SexyAppFramework/threaded/*.cpp
	src/SexyAppFramework/widget/*.cpp
	src/SexyAppFramework/fcaseopen/*.c
	src/PvzpLib/*.cpp
	src/Lawn/*.cpp
	src/Lawn/Widget/*.cpp
	src/Lawn/System/*.cpp
)

# 平台窗口/输入实现（Windows 与 Android 共用 default 实现）
list(APPEND SOURCES
	${CMAKE_CURRENT_SOURCE_DIR}/src/SexyAppFramework/platform/default/Window.cpp
	${CMAKE_CURRENT_SOURCE_DIR}/src/SexyAppFramework/platform/default/Input.cpp
)
list(APPEND PLAT_INCLUDES
	${CMAKE_CURRENT_SOURCE_DIR}/src/SexyAppFramework/platform/default
)

# ---------- 主目标 ----------
# Android 需要由 SDLActivity 加载的共享库；Windows 为可执行文件
if(ANDROID)
	add_library(pvz-portable SHARED ${SOURCES})
else()
	add_executable(pvz-portable ${SOURCES})
endif()

target_include_directories(pvz-portable PRIVATE
	${PLAT_INCLUDES}
	${PROJECT_BINARY_DIR}
	${PROJECT_SOURCE_DIR}/src
	${PROJECT_SOURCE_DIR}/src/SexyAppFramework
	${PVZ_EXT_INCLUDE_DIR}
	${PROJECT_SOURCE_DIR}/ext/VulkanSDK/include
)
target_compile_definitions(pvz-portable PRIVATE
	$<$<BOOL:${PVZ_DEBUG}>:PVZ_DEBUG>
	$<$<BOOL:${DO_FIX_BUGS}>:DO_FIX_BUGS>
	$<$<BOOL:${LOW_MEMORY}>:LOW_MEMORY>
)
target_compile_features(pvz-portable PRIVATE cxx_std_20)
set_target_properties(pvz-portable PROPERTIES CXX_EXTENSIONS OFF)

# ---------- 链接 ----------
target_link_libraries(pvz-portable PRIVATE
	SDL3_mixer_static
	${PVZ_MIXER_DEPS}
	${PVZ_SDL3_TARGET}
	${PVZ_CODEC_LIBS}
	Threads::Threads
)

if(WIN32)
	# Vulkan 加载库（随仓库 vendored）
	target_link_libraries(pvz-portable PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/ext/VulkanSDK/lib/x64/vulkan-1.lib
		ws2_32 user32 gdi32 winmm imm32 shlwapi
	)
elseif(ANDROID)
	target_link_libraries(pvz-portable PRIVATE
		vulkan
		android
		log
	)
	set_target_properties(pvz-portable PROPERTIES OUTPUT_NAME "main")
endif()

# ---------- Windows 专有：资源文件 / DLL 拷贝 / 控制台开关 ----------
if(WIN32)
	if(MSVC)
		target_compile_options(pvz-portable PRIVATE /utf-8)
	endif()

	target_sources(pvz-portable PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/SexyAppFramework/LawnProject.rc)
	set_source_files_properties(
		${CMAKE_CURRENT_SOURCE_DIR}/src/SexyAppFramework/LawnProject.rc
		PROPERTIES
			COMPILE_DEFINITIONS
				"APP_ICON_PATH=\"${CMAKE_CURRENT_SOURCE_DIR}/icon.ico\";APP_CURSOR_PATH=\"${CMAKE_CURRENT_SOURCE_DIR}/Cursor13.cur\""
			OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/icon.ico;${CMAKE_CURRENT_SOURCE_DIR}/Cursor13.cur"
	)

	# 将 SDL3.dll 拷到 exe 旁
	add_custom_command(TARGET pvz-portable POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E copy_if_different
			"$<TARGET_FILE:${PVZ_SDL3_TARGET}>"
			"$<TARGET_FILE_DIR:pvz-portable>"
		VERBATIM
	)

	if(NOT CONSOLE)
		if(MSVC)
			set_target_properties(pvz-portable PROPERTIES WIN32_EXECUTABLE TRUE)
		else()
			target_link_options(pvz-portable PRIVATE -mwindows)
		endif()
	endif()
endif()