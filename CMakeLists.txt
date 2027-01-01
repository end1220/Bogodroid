cmake_minimum_required(VERSION 3.13)
if(COMMAND cmake_policy)
    cmake_policy(SET CMP0003 NEW)
endif(COMMAND cmake_policy)

# Set default build type if none is specified by the user
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Choose the build type: Debug, Release, RelWithDebInfo, MinSizeRel." FORCE)
endif()

if (NOT DEFINED PROJ)
    project(unityloader)
else()
    project(${PROJ})
endif()

# Set the build options for the libjnivm library.
set(JNIVM_ENABLE_GC ON CACHE BOOL "Enable garbage collector in libjnivm")
set(JNIVM_USE_FAKE_JNI_CODEGEN ON CACHE BOOL "Use fake JNI codegen in libjnivm")

# libjnivm's debug options. FORCE matters here: a cache entry left behind by an
# earlier configure would otherwise survive silently and ship (same class of
# trap as JNIVM_ENABLE_RETURN_NON_ZERO — docs/PORTING_PLAYBOOK.md §1.2).
# Trade-off: passing -DJNIVM_ENABLE_* on the command line is ignored; change the
# switches below instead.
#
# JNIVM_ENABLE_DEBUG (= JNI_DEBUG) is NOT a log switch and stays ON in every
# build: it wraps jnivm's namespace/class registry walk in InternalFindClass()
# and keeps the "CallMethod/GetField object is null" diagnostics. Every
# handheld-verified build so far has it ON.
set(JNIVM_ENABLE_DEBUG ON CACHE BOOL "Enable debug features in libjnivm" FORCE)
# JNIVM_ENABLE_TRACE (= JNI_TRACE) adds per-call libjnivm trace logs, and every
# such log goes through LOG(), which BD_ENABLE_LOG turns into a no-op. So follow
# our master switch instead of the build type: with BD_ENABLE_LOG=OFF the blocks
# it guards contain only dead logging plus side-effect-free Util::GetClass()
# probes on the unknown-field paths, which we do not want to pay for on device.
if(BD_ENABLE_LOG)
    set(_JNIVM_TRACE ON)
else()
    set(_JNIVM_TRACE OFF)
endif()
set(JNIVM_ENABLE_TRACE ${_JNIVM_TRACE} CACHE BOOL "Enable tracing in libjnivm" FORCE)

option(USE_LLD "Use lld linker" OFF)

if(USE_LLD)
    find_program(LLD_LINKER lld)
    if(LLD_LINKER)
        add_link_options(-fuse-ld=lld)
        message(STATUS "Using lld linker: ${LLD_LINKER}")
    endif()
endif()

# GlES_Dev / Ubuntu 20.04 GCC 9 没有 mold；Anbernic 构建不依赖它。
option(USE_MOLD "Use mold linker" OFF)
if(USE_MOLD)
    find_program(MOLD_EXECUTABLE mold)
    if(MOLD_EXECUTABLE)
        set(_use_mold_hack OFF)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 10)
                set(_use_mold_hack ON)
            endif()
        endif()
        if(_use_mold_hack)
            set(MOLD_LINKER_DIR "${CMAKE_BINARY_DIR}/mold-linker")
            file(MAKE_DIRECTORY "${MOLD_LINKER_DIR}")
            execute_process(
                COMMAND ${CMAKE_COMMAND} -E create_symlink
                        ${MOLD_EXECUTABLE}
                        ${MOLD_LINKER_DIR}/ld
                RESULT_VARIABLE _mold_symlink_result
            )
            if(NOT _mold_symlink_result EQUAL 0)
                message(FATAL_ERROR "Failed to create mold linker symlink")
            endif()
            add_link_options(-B${MOLD_LINKER_DIR})
            message(STATUS
                "Using mold linker via ld symlink (GCC ${CMAKE_CXX_COMPILER_VERSION})"
            )
        else()
            add_link_options(-fuse-ld=mold)
            message(STATUS
                "Using mold linker via -fuse-ld=mold (${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION})"
            )
        endif()
    else()
        message(WARNING "USE_MOLD enabled, but mold not found")
    endif()
endif()

# 系统 SDL2（pkg-config），对齐 Anbernic / nostalgic_faraday 的 libsdl2-dev 2.0.10。
# 不要 bundled/static SDL：那会走 eglQueryDevicesEXT，Mali 上初始化失败。
# 不要把 ${SDL2_INCLUDE_DIRS} 加进 include path：源码写 #include "SDL2/SDL.h"。
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)
message(STATUS "SDL2 ${SDL2_VERSION} libs=${SDL2_LIBRARIES} inc=${SDL2_INCLUDE_DIRS}")
pkg_check_modules(FFMPEG QUIET
    libavformat libavcodec libavutil libswresample libswscale)
if(FFMPEG_FOUND)
    message(STATUS "FFmpeg headers via pkg-config; runtime is dlopen-only")
else()
    message(STATUS "FFmpeg pkg-config not found; building against system headers if available")
endif()

# --- MiniLoong (RK3566): FFmpeg 6.1 headers + Rockchip MPP hardware H.264 ---
# The MiniLoong firmware only ships FFmpeg 6.1 (libavcodec.so.60,
# libavutil.so.58, libswresample.so.4, libswscale.so.7), and its libavcodec
# carries the h264_rkmpp decoder. Compile the FFmpeg-facing translation units
# against matching 6.1 headers from BD_FFMPEG6_INCLUDE_DIR (the directory that
# holds libavcodec/, libavformat/, ...). Runtime libraries are still dlopen()ed.
# The soname set and decoder choice come from LIBAVCODEC_VERSION_MAJOR in the
# source, so builds without this option keep the FFmpeg 4.2 ABI used by the
# other handhelds.
option(BD_RKMPP "MiniLoong: compile the media bridge against FFmpeg 6.1 headers for Rockchip MPP H264" OFF)
set(BD_FFMPEG6_INCLUDE_DIR "" CACHE PATH "Directory containing libavcodec/avcodec.h (FFmpeg 6.1 headers)")
if(BD_RKMPP)
    if(NOT EXISTS "${BD_FFMPEG6_INCLUDE_DIR}/libavcodec/avcodec.h")
        message(FATAL_ERROR "BD_RKMPP needs -DBD_FFMPEG6_INCLUDE_DIR=<dir containing libavcodec/avcodec.h>")
    endif()
    set_source_files_properties(
        thunks/ndk/media.cpp
        thunks/ndk/ffmpeg_optional.cpp
        projects/unityloader/startup_video.cpp
        PROPERTIES INCLUDE_DIRECTORIES "${BD_FFMPEG6_INCLUDE_DIR}")
    message(STATUS "BD_RKMPP on -> FFmpeg 6.1 headers from ${BD_FFMPEG6_INCLUDE_DIR}; h264_rkmpp when /dev/mpp_service exists")
endif()

# Add the libjnivm directory as a subproject
add_subdirectory(libjnivm ${CMAKE_CURRENT_BINARY_DIR}/libjnivm_build)

set(PROJ_SOURCE_DIR ${CMAKE_SOURCE_DIR}/projects/${CMAKE_PROJECT_NAME})
file(GLOB_RECURSE PROJ_SOURCES ${PROJ_SOURCE_DIR}/*.c ${PROJ_SOURCE_DIR}/*.cc ${PROJ_SOURCE_DIR}/*.cpp)
if(CMAKE_PROJECT_NAME STREQUAL "unityloader")
    list(FILTER PROJ_SOURCES EXCLUDE REGEX "/plugins/")
    # GNU assembler .incbin keeps the movie out of C++ parsing and debug info.
    set(STARTUP_ASSET "${PROJ_SOURCE_DIR}/assets/startup")
    set_source_files_properties("${PROJ_SOURCE_DIR}/startup_asset.cpp" PROPERTIES
        COMPILE_DEFINITIONS "BD_STARTUP_ASSET=\"${STARTUP_ASSET}\""
        OBJECT_DEPENDS "${STARTUP_ASSET}")
endif()

add_executable(${CMAKE_PROJECT_NAME} 
    ${PROJ_SOURCES}
    javastubs/android_view.cpp
    javastubs/android_content.cpp
    javastubs/android_os.cpp
    javastubs/android_media.cpp
    javastubs/android_misc.cpp
    javastubs/android_descriptors.cpp
    javastubs/bd_video.cpp
    javastubs/javac.cpp
    platform/common/toml_include.cpp
    platform/common/debug_utils.cpp
    platform/common/config.cpp
    platform/common/device_display.cpp
    platform/common/input_backend.cpp
    platform/common/haptics_backend.cpp
    platform/common/input_observer.cpp
    platform/common/shader_cache.cpp
    platform/common/sys_volume.cpp
    platform/common/audio_bus.cpp

    loader/so_util.cpp
    loader/so_util_arm64.cpp
    loader/io_util.cpp

    thunks/libc/libc_table.cpp
    thunks/libc/aeabi.cpp
    thunks/libc/ctype.cpp
    thunks/libc/fortify.cpp
    thunks/libc/legacy.cpp
    thunks/libc/misc.cpp
    thunks/libc/pthread.cpp
    thunks/libc/stdio.cpp
    thunks/libc/time64.cpp
    thunks/libc/sigaction.cpp
    thunks/libc/fcntl.cpp
    thunks/libc/semaphores.cpp

    thunks/ndk/ndk.cpp
    thunks/ndk/ffmpeg_optional.cpp
    thunks/ndk/alooper.c
    thunks/ndk/asset_manager.c
    thunks/ndk/media.cpp
    thunks/ndk/cedar_decoder.cpp

    thunks/khronos/egl.cpp
    thunks/khronos/gles2.cpp

    thunks/egl_sdl/egl_sdl.cpp

    thunks/zlib/zlib.cpp

    thunks/opensles/opensles.cpp
)

target_include_directories(${CMAKE_PROJECT_NAME} PUBLIC
    ${CMAKE_SOURCE_DIR}/tomlplusplus/include
    ${CMAKE_SOURCE_DIR}/tomlplusplus/vendor   # nlohmann/json.hpp lives here
    ${CMAKE_SOURCE_DIR}/libjnivm/include
    ${CMAKE_SOURCE_DIR}/loader/
    ${CMAKE_SOURCE_DIR}/thunks/
    ${CMAKE_SOURCE_DIR}/thunks/libc/
    ${CMAKE_SOURCE_DIR}/thunks/ndk/
    ${CMAKE_SOURCE_DIR}/thunks/ndk/cedar_include/
    ${CMAKE_SOURCE_DIR}/thunks/khronos/
    ${CMAKE_SOURCE_DIR}/thunks/egl_sdl/
    ${CMAKE_SOURCE_DIR}/platform/common
    ${CMAKE_SOURCE_DIR}/bridges
    ${CMAKE_SOURCE_DIR}/javastubs
    ${PROJ_SOURCE_DIR}/javastubs
)

# --- Build Type Specific Definitions ---
target_compile_definitions(${CMAKE_PROJECT_NAME} PUBLIC 
    TOML_HEADER_ONLY=0
    EnableJNIVMGC
)

# IL2CPP tracelogging for Unityloader
option(IL2CPP_TRACE "Unityloader: forward il2cpp internal trace (requires BD_ENABLE_LOG)" OFF)
if(IL2CPP_TRACE AND PROJ STREQUAL "unityloader")
    target_include_directories(${CMAKE_PROJECT_NAME} PUBLIC 
        ${PROJ_SOURCE_DIR}/il2cpp/libil2cpp
    )
    target_compile_definitions(my_target PRIVATE IL2CPP_TRACE=1)
endif()

# Link against the library targets from libjnivm.
# libbsd + libmd are statically linked so each port doesn't need to ship
# libbsd.so.0 / libmd.so.0 alongside the loader (saves ~120 KB on disk per
# port and avoids missing-libbsd issues on bare ROMs).
target_link_libraries(${CMAKE_PROJECT_NAME}
    PRIVATE
    fake-jni
    baron
    jnivm
    ${SDL2_LIBRARIES}
    dl
    pthread
    -Wl,-Bstatic
    bsd
    md
    -Wl,-Bdynamic
    z
)
if(SDL2_LIBRARY_DIRS)
    target_link_directories(${CMAKE_PROJECT_NAME} PRIVATE ${SDL2_LIBRARY_DIRS})
endif()
if(SDL2_CFLAGS_OTHER)
    target_compile_options(${CMAKE_PROJECT_NAME} PRIVATE ${SDL2_CFLAGS_OTHER})
endif()
if(FFMPEG_LIBRARY_DIRS)
    target_link_directories(${CMAKE_PROJECT_NAME} PRIVATE ${FFMPEG_LIBRARY_DIRS})
endif()
if(FFMPEG_CFLAGS_OTHER)
    target_compile_options(${CMAKE_PROJECT_NAME} PRIVATE ${FFMPEG_CFLAGS_OTHER})
endif()

set_target_properties(${CMAKE_PROJECT_NAME} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)

if(CMAKE_PROJECT_NAME STREQUAL "unityloader")
    add_subdirectory(projects/unityloader/plugins EXCLUDE_FROM_ALL)
endif()

option(BD_IMMEDIATE_MULTITRACK_AAC "Skip zero-timeout waits for synchronous multi-track AAC without requiring TrimUI Cedar" OFF)
if(BD_IMMEDIATE_MULTITRACK_AAC)
    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE BD_IMMEDIATE_MULTITRACK_AAC)
endif()

# MobGe's AssetLocator/AssetReader are Oddmar-specific Java helpers, not
# Android platform stubs. The preferred path is the oddmar_assetlocator plugin;
# this option remains as a source-compatible transition switch for older
# deployments and explicit A/B comparisons.
option(BD_ENABLE_MOBGE_ASSETLOCATOR "Compile Oddmar com.mobge.assetlocator stubs" OFF)
if(BD_ENABLE_MOBGE_ASSETLOCATOR)
    message(STATUS "BD_ENABLE_MOBGE_ASSETLOCATOR on -> compiling Oddmar asset locator stubs")
    target_sources(${CMAKE_PROJECT_NAME} PRIVATE javastubs/bd_assetlocator.cpp)
    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE BD_ENABLE_MOBGE_ASSETLOCATOR)
endif()

# Get all libc thunk files to exclude from PCH
file(GLOB LIBC_THUNK_FILES "thunks/libc/*.cpp")

# Exclude problematic files from PCH before setting up PCH
set_source_files_properties(
    thunks/ndk/alooper.c
    thunks/ndk/asset_manager.c
    loader/so_util.cpp
    thunks/egl_sdl/egl_sdl.cpp
    ${LIBC_THUNK_FILES}
    PROPERTIES SKIP_PRECOMPILE_HEADERS TRUE
)

# Precompiled headers for faster compilation of template-heavy code
target_precompile_headers(${CMAKE_PROJECT_NAME} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:<baron/baron.h>>
    $<$<COMPILE_LANGUAGE:CXX>:<javac.h>>
    $<$<COMPILE_LANGUAGE:CXX>:<android.h>>
)

# RK3566 handhelds ship with GLIBCXX < 3.4.31 — static-link the runtime.
target_link_options(${CMAKE_PROJECT_NAME} PRIVATE -static-libstdc++ -static-libgcc)

if(CMAKE_BUILD_TYPE STREQUAL "Release" OR NOT DEFINED CMAKE_BUILD_TYPE)
    target_compile_options(${CMAKE_PROJECT_NAME} PRIVATE
        -ffunction-sections -fdata-sections -fvisibility=hidden -flto)
    target_link_options(${CMAKE_PROJECT_NAME} PRIVATE
        -Wl,--gc-sections -flto -s)
endif()

option(BD_ENABLE_TRACE "Enable BD_DEBUG / warning / BOOT_LOG (requires BD_ENABLE_LOG)" OFF)
if(BD_ENABLE_TRACE)
    message(STATUS "BD_ENABLE_TRACE on -> BD_DEBUG / warning / BOOT_LOG active")
    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE BD_ENABLE_TRACE)
    foreach(t IN ITEMS jnivm fake-jni baron)
        if(TARGET ${t})
            target_compile_definitions(${t} PRIVATE BD_ENABLE_TRACE)
        endif()
    endforeach()
endif()

# OpenSL ES → SDL bridge (thunks/opensles/opensles.cpp).
#
# ON by default, and it is safe to leave on: visibility is gated per-caller in
# dlsym_impl (thunks/libc/misc.cpp). Only libAkSoundEngine/Wwise may see
# slCreateEngine + SL_IID_*; every other caller -- notably libunity's built-in
# FMOD, which probes OpenSL the same way -- gets nil and stays on the working
# AudioTrack path (org.fmod.FMODAudioDevice -> fakefmod.cpp -> SDL_QueueAudio).
#
# That split is the whole point. Handing OpenSL to FMOD makes it select OpenSL,
# find no progress, and give up *without* falling back => silent audio. Withhold
# it from Wwise instead and Wwise still reports "Sound engine initialized
# successfully" while its hardware watchdog drops it to "Silent mode is enabled"
# seconds later. Both consumers must be served separately.
option(BD_ENABLE_OPENSLES_SHIM "Compile OpenSL ES → SDL bridge (per-caller dispatch; Wwise only)" ON)
if(BD_ENABLE_OPENSLES_SHIM)
    message(STATUS "BD_ENABLE_OPENSLES_SHIM on -> linking OpenSL ES thunk (Wwise only)")
    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE BD_ENABLE_OPENSLES_SHIM)
endif()

# Google Play Game Services (achievements, leaderboards, ReviewManager, ...).
# Off by default: typical handheld titles don't link Google Play SDKs. Drops
# ~340 KB (vtables + RTTI mangled names + 16 class bodies). Re-enable per-port
# if `strings .../lib/arm64-v8a/*.so | grep com/google/android/(gms|play)`
# returns hits — the game would be calling these via JNI / reflection.
option(BD_ENABLE_GPLAY "Compile Google Play Game Services stubs" OFF)
if(BD_ENABLE_GPLAY)
    message(STATUS "BD_ENABLE_GPLAY on -> compiling Google Play stubs")
    target_sources(${CMAKE_PROJECT_NAME} PRIVATE javastubs/gplay.cpp)
    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE BD_ENABLE_GPLAY)
endif()

# Anbernic / Mali：Unity 的 eglInitialize/eglQueryString 带的是 Android
# display 句柄，不能转发给真 libEGL（eglQueryDevicesEXT 会炸）。窗口只走系统 SDL。
option(BD_FAKE_EGL "Stub Unity EGL after SDL has created the GLES context (Anbernic Mali)" ON)
if(BD_FAKE_EGL)
    message(STATUS "BD_FAKE_EGL on -> do not forward Unity EGL to system libEGL")
    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE FAKE_EGL BD_FAKE_EGL)
endif()

option(BD_ENABLE_LOG "Master switch for non-error logs (off by default; required by all sub-switches)" OFF)
if(BD_ENABLE_LOG)
    message(STATUS "BD_ENABLE_LOG on -> BD_LOG and jnivm LOG will write to stderr")
    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE BD_ENABLE_LOG)
    foreach(t IN ITEMS jnivm fake-jni baron)
        if(TARGET ${t})
            target_compile_definitions(${t} PRIVATE BD_ENABLE_LOG)
        endif()
    endforeach()
endif()

option(BD_ENABLE_VERBOSE "Enable verbose() output (requires BD_ENABLE_LOG)" OFF)
if(BD_ENABLE_VERBOSE)
    message(STATUS "BD_ENABLE_VERBOSE on -> verbose() active")
    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE BD_ENABLE_VERBOSE)
    foreach(t IN ITEMS jnivm fake-jni baron)
        if(TARGET ${t})
            target_compile_definitions(${t} PRIVATE BD_ENABLE_VERBOSE)
        endif()
    endforeach()
endif()

# Sub-switches in the log hierarchy require the master BD_ENABLE_LOG.
# Without it the sub-switches would silently do nothing (jnivm LOG /
# il2cpp trace go through paths gated by BD_ENABLE_LOG), which is more
# confusing than a build error.
if((BD_ENABLE_TRACE OR BD_ENABLE_VERBOSE OR IL2CPP_TRACE) AND NOT BD_ENABLE_LOG)
    message(FATAL_ERROR
        "BD_ENABLE_TRACE / BD_ENABLE_VERBOSE / IL2CPP_TRACE require -DBD_ENABLE_LOG=ON")
endif()
