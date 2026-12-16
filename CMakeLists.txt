cmake_minimum_required(VERSION 3.21)

if(PLATFORM STREQUAL "ps3")
    set(CMAKE_TOOLCHAIN_FILE ${CMAKE_SOURCE_DIR}/cmake/ppu.cmake)
endif()

if(PLATFORM STREQUAL "vita")
    if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
      if(DEFINED ENV{VITASDK})
        set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
      else()
        message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
      endif()
    endif()

    set(BACKEND "sdl2")

elseif(PLATFORM STREQUAL "switch")
    if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
        if(NOT DEFINED ENV{DEVKITPRO})
            message(FATAL_ERROR "Please define DEVKITPRO to point to your SDK path!")
        endif()
        set(CMAKE_TOOLCHAIN_FILE "$ENV{DEVKITPRO}/cmake/Switch.cmake" CACHE PATH "toolchain file")
    endif()

    set(BACKEND "sdl2")

elseif(PLATFORM STREQUAL "webos")
    set(BACKEND "sdl2")
endif()

project(butterscotch C)

if (PLATFORM STREQUAL "vita")
    include("${VITASDK}/share/vita.cmake" REQUIRED)
    set(VITA_APP_NAME "Butterscotch")
    set(VITA_TITLEID  "BUTTRSTCH")
    set(VITA_VERSION  "01.00")
    set(VITA_MKSFOEX_FLAGS "-d ATTRIBUTE2=12")
endif()

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(MSVC)
    if(WERROR)
        add_compile_options(/WX)
    endif()
else()
    add_compile_options(-Wall -Wextra -Wvla)
    if(WERROR)
        add_compile_options(-Werror)
    endif()
endif()

if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    include(CheckLinkerFlag)
    
    if(MSVC)
        # equivalent to -fomit-frame-pointer
        add_compile_options(/Oy)

        # equivalent to -Wl,--icf=all
        check_linker_flag(C "/OPT:ICF" HAS_MSVC_ICF)
        if(HAS_MSVC_ICF)
            add_link_options("$<$<NOT:$<OR:$<CONFIG:Debug>,$<CONFIG:RelWithDebInfo>>>:/OPT:ICF>")
        endif()
    else()
        add_compile_options(-ffast-math -fno-finite-math-only)

        # some targets don't support -fomit-frame-pointer IIRC
        include(CheckCCompilerFlag)
        check_c_compiler_flag("-fomit-frame-pointer" HAS_FOMIT_FRAME_POINTER)
        if(HAS_FOMIT_FRAME_POINTER)
            add_compile_options(-fomit-frame-pointer)
        endif()

        # bfd sucks ass but this saves a couple kbs of binary size on linkers that do support this
        check_linker_flag(C "-Wl,--icf=all" HAS_ICF_ALL)
        if(HAS_ICF_ALL)
            add_link_options("-Wl,--icf=all")
        endif()
    endif()
endif()

set(PLATFORM "cli" CACHE STRING "Platform backend")
set(BACKEND "" CACHE STRING "Desktop platform backend")
set(AUDIO_BACKEND "" CACHE STRING "Audio backend")

if(PLATFORM STREQUAL "cli" AND BACKEND STREQUAL "")
    message(FATAL_ERROR "You need to set a BACKEND!")
endif()

# Build metadata
set(BUTTERSCOTCH_COMMIT_HASH "unknown" CACHE STRING "Git commit hash")
set(BUTTERSCOTCH_COMMIT_DATE "unknown" CACHE STRING "Git commit date")
add_compile_definitions(
    BUTTERSCOTCH_COMMIT_HASH="${BUTTERSCOTCH_COMMIT_HASH}"
    BUTTERSCOTCH_COMMIT_DATE="${BUTTERSCOTCH_COMMIT_DATE}"
)

# Audio backend defaults
if(AUDIO_BACKEND STREQUAL "")
    if(PLATFORM STREQUAL "ps3" OR PLATFORM STREQUAL "vita" OR PLATFORM STREQUAL "switch")
        set(AUDIO_BACKEND "openal")
    elseif(PLATFORM STREQUAL "ps2")
        set(AUDIO_BACKEND "ps2")
    else()
        set(AUDIO_BACKEND "miniaudio")
    endif()
endif()

if(AUDIO_BACKEND STREQUAL "openal")
    file(GLOB AUDIO_SOURCES src/audio/openal/*.c)
elseif(AUDIO_BACKEND STREQUAL "miniaudio")
    file(GLOB AUDIO_SOURCES src/audio/miniaudio/*.c)
    if(PLATFORM STREQUAL "vita")
        add_compile_definitions(MA_NO_RUNTIME_LINKING)
    endif()
elseif(AUDIO_BACKEND STREQUAL "web")
    file(GLOB AUDIO_SOURCES src/audio/web/*.c src/audio/miniaudio/*.c)
elseif(AUDIO_BACKEND STREQUAL "ps2")
    file(GLOB AUDIO_SOURCES src/audio/ps2/*.c)
elseif(NOT AUDIO_BACKEND STREQUAL "none")
    message(FATAL_ERROR "Invalid AUDIO_BACKEND!")
endif()

# To avoid unused code in production builds that are only used for a single game (example: PlayStation 2 target), we can enable/disable specific features
#
# If only a single WAD version is enabled, the checks will be collapsed and removed by the compiler during build time, reducing code size and improving
# performance on low end hardware!
option(ENABLE_WAD14 "Enable support for WAD Version 14 and below" ON)
option(ENABLE_WAD16 "Enable support for WAD Version 15/16" ON)
option(ENABLE_WAD17 "Enable support for WAD Version 17" ON)
option(ENABLE_LEGACY_GL "Enable the legacy OpenGL renderer" ON)
if(PLATFORM STREQUAL "switch" OR PLATFORM STREQUAL "webos" OR PLATFORM STREQUAL "web")
    set(ENABLE_LEGACY_GL OFF CACHE BOOL "Enable the legacy OpenGL renderer" FORCE)
endif()
option(ENABLE_MODERN_GL "Enable the modern OpenGL renderer" ON)
option(ENABLE_NOOP_RENDERER "Enable the no-op renderer (headless stub, no drawing)" OFF)
option(ENABLE_PHYSICS "Enable Box2D physics support" ON)
option(ENABLE_FMOD "Enable standalone FMOD bank/event compatibility" ON)
# P1b Phase 0 spike harnesses are quarantined research code, not production
# runner code. They are macOS-scoped and require the cli loop plus POSIX
# process/path APIs; the lifecycle harness also uses Apple-only malloc_size.
# Keep the cache option OFF by default; an explicit ON request on an unsupported
# configure degrades to a clear skip instead of compiling half the machinery.
option(ENABLE_P1B_SPIKES "Build quarantined P1b Phase 0 spike harnesses" OFF)
set(P1B_SPIKES_ENABLED OFF)
if(ENABLE_P1B_SPIKES)
    set(P1B_SPIKES_POSIX_AVAILABLE OFF)
    if(PLATFORM STREQUAL "cli" AND APPLE)
        include(CheckSymbolExists)
        check_symbol_exists(fork "unistd.h" P1B_HAVE_FORK)
        check_symbol_exists(kill "signal.h" P1B_HAVE_KILL)
        check_symbol_exists(waitpid "sys/types.h;sys/wait.h" P1B_HAVE_WAITPID)
        check_symbol_exists(mkdtemp "stdlib.h;unistd.h" P1B_HAVE_MKDTEMP)
        check_symbol_exists(realpath "stdlib.h" P1B_HAVE_REALPATH)
        check_symbol_exists(stat "sys/types.h;sys/stat.h" P1B_HAVE_STAT)
        check_symbol_exists(dirname "libgen.h" P1B_HAVE_DIRNAME)
        check_symbol_exists(basename "libgen.h" P1B_HAVE_BASENAME)
        if(P1B_HAVE_FORK AND P1B_HAVE_KILL AND P1B_HAVE_WAITPID AND P1B_HAVE_MKDTEMP AND
            P1B_HAVE_REALPATH AND P1B_HAVE_STAT AND P1B_HAVE_DIRNAME AND P1B_HAVE_BASENAME)
            set(P1B_SPIKES_POSIX_AVAILABLE ON)
        endif()
    endif()
    if(P1B_SPIKES_POSIX_AVAILABLE)
        set(P1B_SPIKES_ENABLED ON)
    else()
        message(STATUS "ENABLE_P1B_SPIKES requested, but P1b spikes require PLATFORM=cli on Apple with fork/kill/waitpid/mkdtemp/stat/realpath/dirname/basename; skipping spike sources and tests")
    endif()
endif()
if(P1B_SPIKES_ENABLED)
    add_compile_definitions(ENABLE_P1B_SPIKES=1)
else()
    add_compile_definitions(ENABLE_P1B_SPIKES=0)
endif()
# Noop renderer is exclusive to the noop desktop backend (no window, no GL).
# Auto-enable for BACKEND=noop and reject otherwise.
if(BACKEND STREQUAL "noop")
    set(ENABLE_NOOP_RENDERER ON CACHE BOOL "Enable the no-op renderer (headless stub, no drawing)" FORCE)
    set(ENABLE_LEGACY_GL OFF CACHE BOOL "Enable the legacy OpenGL renderer" FORCE)
    set(ENABLE_MODERN_GL OFF CACHE BOOL "Enable the modern OpenGL renderer" FORCE)
endif()
if(ENABLE_NOOP_RENDERER AND NOT BACKEND STREQUAL "noop")
    message(FATAL_ERROR "ENABLE_NOOP_RENDERER is exclusive to BACKEND=noop")
endif()
if(NOT ENABLE_WAD14 AND NOT ENABLE_WAD16 AND NOT ENABLE_WAD17)
    message(FATAL_ERROR "You need to build Butterscotch with at least one WAD version enabled!")
endif()
if(ENABLE_WAD14)
    add_compile_definitions(ENABLE_WAD14)
endif()
if(ENABLE_WAD16)
    add_compile_definitions(ENABLE_WAD16)
endif()
if(ENABLE_WAD17)
    add_compile_definitions(ENABLE_WAD17)
endif()
if(ENABLE_LEGACY_GL)
    add_compile_definitions(ENABLE_LEGACY_GL)
endif()
if(ENABLE_MODERN_GL)
    add_compile_definitions(ENABLE_MODERN_GL)
endif()
if(ENABLE_NOOP_RENDERER)
    add_compile_definitions(ENABLE_NOOP_RENDERER)
endif()
if(ENABLE_PHYSICS)
    add_compile_definitions(ENABLE_PHYSICS)
endif()
if(ENABLE_FMOD)
    add_compile_definitions(ENABLE_FMOD)
endif()

file(GLOB SOURCES src/*.c)
file(GLOB DEFAULT_FONT_SOURCES src/default_font/*.c)
if(ENABLE_FMOD)
    list(APPEND SOURCES src/fmod/fmod.c src/fmod/fmod_bank.c src/fmod/fsb.c src/fmod/fmod_dsp.c)
endif()
if(ENABLE_PHYSICS)
    file(GLOB PHYSICS_SOURCES CONFIGURE_DEPENDS src/physics/*.c)
else()
    set(PHYSICS_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/physics/physics.c"
                        "${CMAKE_CURRENT_SOURCE_DIR}/src/physics/disabled/physics_disabled.c")
endif()
list(APPEND SOURCES ${PHYSICS_SOURCES})

# These platforms haven't been converted to the refactored system yet.
# This list should NEVER grow, all new platforms should use the new system.
if(PLATFORM STREQUAL "ps2" OR PLATFORM STREQUAL "ps3" OR PLATFORM STREQUAL "android")
    list(REMOVE_ITEM SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/loop.c")
endif()

# Platform specific files builds
file(GLOB PLATFORM_SOURCES src/${PLATFORM}/*.c)

if(PLATFORM STREQUAL "android")
    add_library(butterscotch SHARED ${SOURCES} ${PLATFORM_SOURCES} ${AUDIO_SOURCES} ${DEFAULT_FONT_SOURCES})
else()
    add_executable(butterscotch ${SOURCES} ${PLATFORM_SOURCES} ${AUDIO_SOURCES} ${DEFAULT_FONT_SOURCES})
endif()

# Video playback backend
set(VIDEO_BACKEND "ffmpeg" CACHE STRING "Video playback backend (ffmpeg or none)")
set(BUTTERSCOTCH_FFMPEG_STATIC_LIBS "")

if(NOT VIDEO_BACKEND STREQUAL "ffmpeg" AND NOT VIDEO_BACKEND STREQUAL "none")
    message(FATAL_ERROR "Invalid VIDEO_BACKEND: ${VIDEO_BACKEND}")
endif()

if(VIDEO_BACKEND STREQUAL "ffmpeg")
    find_package(PkgConfig)
    if(PKG_CONFIG_FOUND)
        if(PLATFORM STREQUAL "vita" OR PLATFORM STREQUAL "switch")
            # Console SDKs only ship static FFmpeg archives, and the private
            # dependency closure (mpg123, lame, zlib, ...) is not exposed by a
            # plain --libs query. Ask for the static closure and link it as a
            # single, normalised list so each archive is passed exactly once.
            execute_process(
                COMMAND ${PKG_CONFIG_EXECUTABLE} --static --libs libavformat libavcodec libavutil libswscale libswresample
                OUTPUT_VARIABLE _ffmpeg_static_libs
                OUTPUT_STRIP_TRAILING_WHITESPACE
                RESULT_VARIABLE _ffmpeg_static_rc)
            execute_process(
                COMMAND ${PKG_CONFIG_EXECUTABLE} --static --cflags libavformat libavcodec libavutil libswscale libswresample
                OUTPUT_VARIABLE _ffmpeg_static_cflags
                OUTPUT_STRIP_TRAILING_WHITESPACE
                RESULT_VARIABLE _ffmpeg_static_cflags_rc)
            if(_ffmpeg_static_rc EQUAL 0 AND NOT _ffmpeg_static_libs STREQUAL "")
                add_compile_definitions(BUTTERSCOTCH_FFMPEG)
                set(BUTTERSCOTCH_FFMPEG 1)
                separate_arguments(_ffmpeg_static_libs UNIX_COMMAND "${_ffmpeg_static_libs}")
                foreach(_lib IN LISTS _ffmpeg_static_libs)
                    if(_lib MATCHES "^-l(.+)$")
                        list(APPEND BUTTERSCOTCH_FFMPEG_STATIC_LIBS "${CMAKE_MATCH_1}")
                    elseif(_lib STREQUAL "-pthread")
                        list(APPEND BUTTERSCOTCH_FFMPEG_STATIC_LIBS pthread)
                    else()
                        list(APPEND BUTTERSCOTCH_FFMPEG_STATIC_LIBS "${_lib}")
                    endif()
                endforeach()
                if(NOT _ffmpeg_static_cflags_rc EQUAL 0)
                    set(_ffmpeg_static_cflags "")
                endif()
                separate_arguments(_ffmpeg_static_cflags UNIX_COMMAND "${_ffmpeg_static_cflags}")
                target_compile_options(butterscotch PRIVATE ${_ffmpeg_static_cflags})
            else()
                message(WARNING "FFmpeg development libraries not found - video playback will be disabled")
                add_compile_definitions(BUTTERSCOTCH_VIDEO_NULL)
                set(BUTTERSCOTCH_VIDEO_NULL 1)
            endif()
        else()
            pkg_check_modules(FFMPEG IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
            if(FFMPEG_FOUND)
                add_compile_definitions(BUTTERSCOTCH_FFMPEG)
                set(BUTTERSCOTCH_FFMPEG 1)
                target_link_libraries(butterscotch PRIVATE PkgConfig::FFMPEG)
            else()
                message(WARNING "FFmpeg development libraries not found - video playback will be disabled")
                add_compile_definitions(BUTTERSCOTCH_VIDEO_NULL)
                set(BUTTERSCOTCH_VIDEO_NULL 1)
            endif()
        endif()
    else()
        message(WARNING "pkg-config not found - video playback will be disabled")
        add_compile_definitions(BUTTERSCOTCH_VIDEO_NULL)
        set(BUTTERSCOTCH_VIDEO_NULL 1)
    endif()
else()
    # VIDEO_BACKEND=none
    add_compile_definitions(BUTTERSCOTCH_VIDEO_NULL)
    set(BUTTERSCOTCH_VIDEO_NULL 1)
endif()

target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src)
# Phase-0 spike translation units live outside the flat src/*.c glob. They are
# deliberately absent from the production default build; P1B_SPIKES_ENABLED is
# true only for explicit Apple cli spike configures.
if(P1B_SPIKES_ENABLED)
    target_sources(butterscotch PRIVATE src/snapshot/spike_graph.c src/snapshot/spike_cli.c)
endif()
if(ENABLE_PHYSICS)
    file(GLOB BOX2D_SOURCES CONFIGURE_DEPENDS vendor/box2d/src/*.c)
    list(REMOVE_ITEM BOX2D_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/vendor/box2d/src/timer.c")
    add_library(butterscotch_box2d STATIC ${BOX2D_SOURCES})
    target_include_directories(butterscotch_box2d BEFORE PUBLIC vendor/box2d/include)
    target_include_directories(butterscotch_box2d PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_include_directories(butterscotch BEFORE PRIVATE ${CMAKE_SOURCE_DIR}/vendor/box2d/include)
    target_compile_definitions(butterscotch_box2d PRIVATE BOX2D_DISABLE_SIMD B2_SINGLE_THREADED)
    if(NOT MSVC)
        target_compile_options(butterscotch_box2d PRIVATE -w -fno-fast-math -ffp-contract=off)
    endif()
    target_link_libraries(butterscotch PRIVATE butterscotch_box2d)
    if(NOT MSVC)
        set_source_files_properties(src/physics/physics_engine.c src/physics/physics_joints.c src/physics/physics_particles.c
            PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off")
    endif()
endif()
target_include_directories(butterscotch PRIVATE src/${PLATFORM})
target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src/video)

if(AUDIO_BACKEND STREQUAL "openal")
    target_include_directories(butterscotch PUBLIC src/audio/openal)
    add_compile_definitions(USE_OPENAL)
    if(APPLE)
        set(AUDIO_LIBRARIES "-framework OpenAL")
    elseif(PLATFORM STREQUAL "vita" OR PLATFORM STREQUAL "switch")
        set(AUDIO_LIBRARIES openal pthread)
    elseif(NOT PLATFORM STREQUAL "ps3")
        find_package(OpenAL REQUIRED)
        target_include_directories(butterscotch PUBLIC "${OPENAL_INCLUDE_DIR}")
        set(AUDIO_LIBRARIES "${OPENAL_LIBRARY}")
    endif()
elseif(AUDIO_BACKEND STREQUAL "miniaudio")
    target_include_directories(butterscotch SYSTEM PUBLIC vendor/miniaudio)
    target_include_directories(butterscotch PUBLIC src/audio/miniaudio)
    add_compile_definitions(USE_MINIAUDIO)
    if (NOT WIN32)
        set(AUDIO_LIBRARIES pthread)
    endif()
elseif(AUDIO_BACKEND STREQUAL "web")
    target_include_directories(butterscotch SYSTEM PUBLIC vendor/miniaudio)
    target_include_directories(butterscotch PUBLIC src/audio/web)
    target_include_directories(butterscotch PUBLIC src/audio/miniaudio)
    add_compile_definitions(USE_WEB_AUDIO)
elseif(AUDIO_BACKEND STREQUAL "ps2")
    target_include_directories(butterscotch PUBLIC src/audio/ps2)
    add_compile_definitions(USE_PS2_AUDIO)
endif()

# stb_ds
add_library(stb_ds INTERFACE)
target_include_directories(stb_ds SYSTEM INTERFACE ${CMAKE_SOURCE_DIR}/vendor/stb/ds)

# stb_vorbis
add_library(stb_vorbis INTERFACE)
target_include_directories(stb_vorbis SYSTEM INTERFACE ${CMAKE_SOURCE_DIR}/vendor/stb/vorbis)

# RFC 1321 reference MD5 implementation
target_sources(butterscotch PRIVATE vendor/md5/md5.c)
target_include_directories(butterscotch PUBLIC vendor/md5)

# Steve Reid's SHA1 implementation
add_library(sha1 STATIC vendor/sha1/sha1.c)
target_include_directories(sha1 SYSTEM PUBLIC vendor/sha1)
target_compile_options(sha1 PRIVATE -w)

# Base64 implementation
target_sources(butterscotch PRIVATE vendor/base64/base64.c)
target_include_directories(butterscotch PUBLIC vendor/base64)

# bzip2
add_library(bzip2 STATIC
    vendor/bzip2/bz_internal_error.c
    vendor/bzip2/bzlib.c
    vendor/bzip2/crctable.c
    vendor/bzip2/decompress.c
    vendor/bzip2/huffman.c
    vendor/bzip2/randtable.c
)
target_include_directories(bzip2 PUBLIC vendor/bzip2)
target_compile_options(bzip2 PRIVATE -w)

# miniz 3.1.2 (https://github.com/richgel999/miniz, tag 3.1.2, commit 77d0dce86277).
# All files vendored byte-for-byte from that tag except:
#  - miniz_export.h, which upstream generates during its own CMake configure; this
#    static build just leaves MINIZ_EXPORT and MINIZ_NO_EXPORT empty since the
#    archive/stdio APIs are disabled above.
#  - miniz.h's MZ_FORCEINLINE for _MSC_VER, changed from __forceinline to __inline
#    because the zlib-compat layer writes "static MZ_FORCEINLINE" and older MSVC C
#    rejects "static __forceinline".
# P1b extracts miniz into a real static target so both the engine and the
# dependency-free VSSNAP container layer can link the same objects without
# duplicating deflate symbols.
add_library(butterscotch_miniz STATIC
    vendor/miniz/miniz.c
    vendor/miniz/miniz_tdef.c
    vendor/miniz/miniz_tinfl.c
)
target_include_directories(butterscotch_miniz SYSTEM PUBLIC vendor/miniz)
target_compile_definitions(butterscotch_miniz PUBLIC MINIZ_NO_ARCHIVE_APIS MINIZ_NO_STDIO)
if(NOT MSVC)
    target_compile_options(butterscotch_miniz PRIVATE -w)
endif()

# Enable AddressSanitizer by default in Debug builds. The INTERFACE target is
# defined before every library/executable that may consume it; host tests link
# engine sources directly and otherwise receive no instrumentation.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(ENABLE_ASAN_DEFAULT ON)
else()
    set(ENABLE_ASAN_DEFAULT OFF)
endif()
set(ENABLE_ASAN ${ENABLE_ASAN_DEFAULT} CACHE BOOL "Enable AddressSanitizer")
add_library(butterscotch_asan_opts INTERFACE)
if(ENABLE_ASAN AND NOT WIN32 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Haiku")
    target_compile_options(butterscotch_asan_opts INTERFACE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(butterscotch_asan_opts INTERFACE -fsanitize=address)
endif()

# Layer-1 VSSNAP container codec. This target is deliberately dependency-free
# apart from butterscotch_miniz: no engine runtime, SDL, GL, audio, or platform
# objects. Keep the source list explicit so spike/host-only files cannot leak in
# through the flat engine glob.
add_library(butterscotch_vssnap STATIC
    src/snapshot/sha256.c
    src/snapshot/digs.c
    src/snapshot/vssnap.c
    src/snapshot/vssnap_chunks.c
    src/snapshot/vssnap_json.c
)
target_include_directories(butterscotch_vssnap PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(butterscotch_vssnap PUBLIC butterscotch_miniz)
if(TARGET butterscotch_asan_opts)
    target_link_libraries(butterscotch_vssnap PRIVATE butterscotch_asan_opts)
endif()

# Host inspection tool for VSSNAP1 containers. It is deliberately outside the
# engine src glob and links the dependency-free layer-1 wire library only:
# JSON rendering is diagnostic output, never an authoritative decode/restore path.
add_executable(snapdump tools/snapdump.c)
target_link_libraries(snapdump PRIVATE butterscotch_vssnap)

# Layer-2 production object-graph adapter. This library intentionally contains
# only snapshot/*.c production translation units; engine model objects stay in
# the main engine target and are supplied at final link time.
add_library(butterscotch_snapshot_core STATIC
    src/snapshot/graph_encode.c
    src/snapshot/graph_decode.c
    src/snapshot/capture_runner.c
    src/snapshot/capture_pools.c
    src/snapshot/capture_render.c
    src/snapshot/capture_file.c
    src/snapshot/capture_time.c
    src/snapshot/capture_input.c
    src/snapshot/capture_layers.c
    src/snapshot/capture_vspc.c
    src/snapshot/capture_surfaces.c
    src/snapshot/capture_surfaces_meta.c
  src/snapshot/capture_audio.c
    src/snapshot/capture_semantic.c
    src/snapshot/install.c
    src/snapshot/install_fault.c
    src/snapshot/teardown.c
    src/snapshot/failure_report.c
)
target_include_directories(butterscotch_snapshot_core PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/vendor/stb/ds
)
target_link_libraries(butterscotch_snapshot_core PUBLIC butterscotch_vssnap)
if(TARGET butterscotch_asan_opts)
    target_link_libraries(butterscotch_snapshot_core PRIVATE butterscotch_asan_opts)
endif()
target_link_libraries(butterscotch PRIVATE butterscotch_snapshot_core butterscotch_vssnap butterscotch_miniz)

# Video playback source
if(BUTTERSCOTCH_FFMPEG)
    target_sources(butterscotch PRIVATE src/video/ffmpeg/ffmpeg.c)
elseif(BUTTERSCOTCH_VIDEO_NULL)
    target_sources(butterscotch PRIVATE src/video/null_video.c)
endif()

# Spatial grid logs
option(ENABLE_SPATIAL_GRID_LOGS "Enable Spatial Grid logs" OFF)
if(ENABLE_SPATIAL_GRID_LOGS)
    add_compile_definitions(ENABLE_SPATIAL_GRID_LOGS)
endif()

# VM Exceptions logs
option(ENABLE_VM_EXCEPTIONS_LOGS "Enable VM Exceptions logs" OFF)
if(ENABLE_VM_EXCEPTIONS_LOGS)
    add_compile_definitions(ENABLE_VM_EXCEPTIONS_LOGS)
endif()

if(PLATFORM STREQUAL "cli" OR PLATFORM STREQUAL "vita" OR PLATFORM STREQUAL "switch" OR PLATFORM STREQUAL "webos" OR PLATFORM STREQUAL "web")
    if(PLATFORM STREQUAL "webos")
        set(VM_GML_PROFILER_DEFAULT OFF)
        set(VM_TRACING_DEFAULT OFF)
        set(VM_OPCODE_PROFILER_DEFAULT OFF)
        set(VM_STUB_LOGS_DEFAULT OFF)
        set(ENABLE_FILE_PICKER OFF)
    elseif(PLATFORM STREQUAL "vita")
        # Normally, __VITA__ should already be defined, but for some reason,
        # in my case, this didn't really work... so just in case, when we're
        # building for the Vita, just force-feed these...
        add_compile_definitions(__VITA__)
        add_compile_definitions(PLATFORM_VITA)

        set(VM_GML_PROFILER_DEFAULT OFF)
        set(VM_TRACING_DEFAULT OFF)
        set(VM_OPCODE_PROFILER_DEFAULT OFF)
        set(VM_STUB_LOGS_DEFAULT OFF)
        set(ENABLE_FILE_PICKER OFF)
    elseif(PLATFORM STREQUAL "switch")
        add_compile_definitions(PLATFORM_SWITCH)

        set(VM_GML_PROFILER_DEFAULT OFF)
        set(VM_TRACING_DEFAULT OFF)
        set(VM_OPCODE_PROFILER_DEFAULT OFF)
        set(VM_STUB_LOGS_DEFAULT OFF)
        set(ENABLE_FILE_PICKER OFF)
    elseif(PLATFORM STREQUAL "web")
        add_compile_definitions(PLATFORM_WEB)
        target_sources(butterscotch PRIVATE src/cli/args.c)
    else()
        set(VM_GML_PROFILER_DEFAULT ON)
        set(VM_TRACING_DEFAULT ON)
        set(VM_OPCODE_PROFILER_DEFAULT ON)
        set(VM_STUB_LOGS_DEFAULT ON)
        set(ENABLE_FILE_PICKER ON)
    endif()
    # Matches the GitHub Actions container flags (FORTIFY requires building with optimizations enabled!)
    target_compile_options(butterscotch PRIVATE "$<$<CONFIG:Release,RelWithDebInfo>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=2>")

    if(NOT ENABLE_LEGACY_GL AND NOT ENABLE_MODERN_GL AND NOT ENABLE_NOOP_RENDERER)
        message(FATAL_ERROR "You must enable at least one renderer!")
    endif()
    file(GLOB GL_SOURCES src/image/*.c src/gl_common/*.c)
    if(ENABLE_LEGACY_GL)
        file(GLOB GL_SOURCES ${GL_SOURCES} src/gl_legacy/*.c)
        target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src/gl_legacy)
    endif()
    if(ENABLE_MODERN_GL)
        file(GLOB GL_SOURCES ${GL_SOURCES} src/gl/*.c)
    endif()
    target_sources(butterscotch PRIVATE ${GL_SOURCES})
    target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src/gl)
    target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src/gl_common)
    target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src/image)

    if (MSVC)
        target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/compat/getopt)
        add_compile_definitions(NO_STRTOK_R)
        add_compile_definitions(NO_STRCASECMP)
    endif()

    # Butterscotch VM/interpreter profiler
    option(ENABLE_VM_GML_PROFILER "Enable Butterscotch VM/interpreter profiler" ${VM_GML_PROFILER_DEFAULT})
    if(ENABLE_VM_GML_PROFILER)
        add_compile_definitions(ENABLE_VM_GML_PROFILER)
    endif()

    # Butterscotch VM/interpreter tracing
    option(ENABLE_VM_TRACING "Enable Butterscotch VM/interpreter tracing checks" ${VM_TRACING_DEFAULT})
    if(ENABLE_VM_TRACING)
        add_compile_definitions(ENABLE_VM_TRACING)
    endif()

    # Butterscotch VM opcode count profiler
    option(ENABLE_VM_OPCODE_PROFILER "Enable Butterscotch VM opcode count profiler" ${VM_OPCODE_PROFILER_DEFAULT})
    if(ENABLE_VM_OPCODE_PROFILER)
        add_compile_definitions(ENABLE_VM_OPCODE_PROFILER)
    endif()

    # VM unknown/stubbed function logs
    option(ENABLE_VM_STUB_LOGS "Enable VM unknown/stubbed function logs" ${VM_STUB_LOGS_DEFAULT})
    if(ENABLE_VM_STUB_LOGS)
        add_compile_definitions(ENABLE_VM_STUB_LOGS)
    endif()

    # File Picker
    option(ENABLE_FILE_PICKER "Enable file picker" ${VM_STUB_LOGS_DEFAULT})
    if(ENABLE_FILE_PICKER)
        add_compile_definitions(ENABLE_FILE_PICKER)
    endif()

    # stb_image
    target_include_directories(butterscotch PUBLIC vendor/stb/image)

    if (ENABLE_FILE_PICKER)
        # tinyfd
        target_sources(butterscotch PRIVATE vendor/tinyfd/tinyfiledialogs.c)
        target_include_directories(butterscotch PUBLIC vendor/tinyfiledialogs)
    endif()

    set(PLATFORM_LIBRARIES bzip2 stb_ds sha1 stb_vorbis)
    if(NOT PLATFORM STREQUAL "vita" AND NOT PLATFORM STREQUAL "switch")
        # GLAD
        add_library(glad STATIC vendor/glad/src/glad.c)
        target_include_directories(glad PUBLIC vendor/glad/include)
        target_compile_options(glad PRIVATE -Wno-unused-but-set-variable)
        set(PLATFORM_LIBRARIES ${PLATFORM_LIBRARIES} glad)
    endif()
    if(NOT MSVC)
        set(PLATFORM_LIBRARIES ${PLATFORM_LIBRARIES} m)
    endif()
    if(WIN32)
        set(PLATFORM_LIBRARIES ${PLATFORM_LIBRARIES} opengl32 gdi32 winmm)
    elseif(NOT PLATFORM STREQUAL "vita" AND NOT PLATFORM STREQUAL "switch")
        set(PLATFORM_LIBRARIES ${PLATFORM_LIBRARIES} ${CMAKE_DL_LIBS})
    endif()

    if(BACKEND STREQUAL "glfw3")
        add_compile_definitions(USE_GLFW3)

        if(MINGW)
            find_package(glfw3 CONFIG REQUIRED)

            # Target Windows 7+ (avoids referencing newer APIs like MapViewOfFileNuma2 that MinGW import libs don't provide)
            # https://github.com/mirror/mingw-w64/blob/master/mingw-w64-headers/include/sdkddkver.h
            target_compile_definitions(butterscotch PRIVATE _WIN32_WINNT=0x0601 NTDDI_VERSION=0x06010000 WIN32_LEAN_AND_MEAN)
            target_link_options(butterscotch PRIVATE -static)
            set(BACKEND_LIBRARIES glfw opengl32 gdi32 winmm)
        elseif(MSVC)
            target_compile_definitions(butterscotch PRIVATE WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
            find_package(glfw3 CONFIG REQUIRED)
            set(BACKEND_LIBRARIES glfw opengl32 gdi32 winmm)
        else()
            find_package(PkgConfig REQUIRED)
            pkg_check_modules(GLFW3 REQUIRED glfw3)
            target_include_directories(butterscotch PRIVATE ${GLFW3_INCLUDE_DIRS})
            target_link_directories(butterscotch PRIVATE ${GLFW3_LIBRARY_DIRS})
            set(BACKEND_LIBRARIES ${GLFW3_LIBRARIES})
        endif()
    elseif(BACKEND STREQUAL "glfw2")
        add_compile_definitions(USE_GLFW2)

        find_package(PkgConfig REQUIRED)
        pkg_check_modules(GLFW2 REQUIRED libglfw)
        target_include_directories(butterscotch PRIVATE ${GLFW2_INCLUDE_DIRS})
        target_link_directories(butterscotch PRIVATE ${GLFW2_LIBRARY_DIRS})
        set(BACKEND_LIBRARIES ${GLFW2_LIBRARIES})
    elseif(BACKEND STREQUAL "sdl1")
        add_compile_definitions(USE_SDL1)

        find_package(SDL REQUIRED)
        target_include_directories(butterscotch PUBLIC ${SDL_INCLUDE_DIR})
        set(BACKEND_LIBRARIES ${SDL_LIBRARY})
    elseif(BACKEND STREQUAL "sdl2")
        add_compile_definitions(USE_SDL2)

        find_package(PkgConfig REQUIRED)
        pkg_check_modules(SDL2 REQUIRED sdl2)
        target_include_directories(butterscotch PRIVATE ${SDL2_INCLUDE_DIRS})
        target_link_directories(butterscotch PRIVATE ${SDL2_LIBRARY_DIRS})
        set(BACKEND_LIBRARIES ${SDL2_LIBRARIES})
    elseif(BACKEND STREQUAL "sdl3")
        add_compile_definitions(USE_SDL3)

        find_package(PkgConfig REQUIRED)
        pkg_check_modules(SDL3 REQUIRED sdl3)
        target_include_directories(butterscotch PRIVATE ${SDL3_INCLUDE_DIRS})
        target_link_directories(butterscotch PRIVATE ${SDL3_LIBRARY_DIRS})
        set(BACKEND_LIBRARIES ${SDL3_LIBRARIES})
    elseif(BACKEND STREQUAL "appkit")
        add_compile_definitions(USE_APPKIT)
        target_compile_definitions(butterscotch PRIVATE GL_SILENCE_DEPRECATION)
        set(BACKEND_LIBRARIES "-framework Cocoa" "-framework GameController")
    elseif(BACKEND STREQUAL "noop")
        if(NOT ENABLE_NOOP_RENDERER)
            message(FATAL_ERROR "BACKEND=noop requires ENABLE_NOOP_RENDERER=ON")
        endif()
        add_compile_definitions(USE_NOOP)
        set(BACKEND_LIBRARIES "")
    endif()
    if (PLATFORM STREQUAL "vita")
        set(BUTTERSCOTCH_CONSOLE_LIBS
            ${BACKEND_LIBRARIES}
            ${AUDIO_LIBRARIES}
            ${PLATFORM_LIBRARIES}
            vitaGL
            stdc++
            SceShaccCgExt
            taihen_stub
            SceShaccCg_stub
        )
    elseif (PLATFORM STREQUAL "switch")
        set(BUTTERSCOTCH_CONSOLE_LIBS
            ${BACKEND_LIBRARIES}
            ${AUDIO_LIBRARIES}
            ${PLATFORM_LIBRARIES}
            GLESv2
            stdc++
        )
    else()
        set(BUTTERSCOTCH_CONSOLE_LIBS ${BACKEND_LIBRARIES} ${AUDIO_LIBRARIES} ${PLATFORM_LIBRARIES})
    endif()

    # Console SDKs link pre-built static archives alongside the platform
    # libraries. Deduplicate the combined list so each archive is passed once:
    # without this, LTO + duplicated libpthread resolves the same archive
    # member twice and fails with a multiple definition error.
    if (BUTTERSCOTCH_CONSOLE_LIBS)
        list(REMOVE_DUPLICATES BUTTERSCOTCH_CONSOLE_LIBS)
    endif()
    target_link_libraries(butterscotch PRIVATE ${BUTTERSCOTCH_CONSOLE_LIBS})

    # FFmpeg's pkg-config files list external codecs as raw -l flags, so the
    # transitive dependencies of those codecs (e.g. libmp3lame -> libmpg123)
    # are not expanded by --static. Add the known gap and rescan the whole
    # closure through a linker group so static ordering/cycles resolve no
    # matter where each archive appears.
    if (BUTTERSCOTCH_FFMPEG_STATIC_LIBS)
        find_library(BUTTERSCOTCH_MPG123_LIBRARY NAMES mpg123 libmpg123)
        if (BUTTERSCOTCH_MPG123_LIBRARY)
            list(APPEND BUTTERSCOTCH_FFMPEG_STATIC_LIBS mpg123)
        endif()
        list(REMOVE_DUPLICATES BUTTERSCOTCH_FFMPEG_STATIC_LIBS)
        target_link_libraries(butterscotch PRIVATE
            "-Wl,--start-group"
            ${BUTTERSCOTCH_FFMPEG_STATIC_LIBS}
            "-Wl,--end-group"
        )
    endif()

    # Duplicate system archives pulled in by both the platform and FFmpeg
    # pkg-config closures are harmless but rejected by the LTO plugin.
    if(CMAKE_INTERPROCEDURAL_OPTIMIZATION AND (PLATFORM STREQUAL "vita" OR PLATFORM STREQUAL "switch"))
        target_link_options(butterscotch PRIVATE "-Wl,--allow-multiple-definition")
    endif()

    if (PLATFORM STREQUAL "vita")
        vita_create_self(eboot.bin butterscotch UNSAFE)
        vita_create_vpk(Butterscotch.vpk ${VITA_TITLEID} eboot.bin
            VERSION ${VITA_VERSION}
            NAME ${VITA_APP_NAME}
        )
    elseif (PLATFORM STREQUAL "switch")
        nx_generate_nacp(OUTPUT Butterscotch.nacp NAME "Butterscotch" AUTHOR "Butterscotch" VERSION "1.0.0")
        set(ROMFS_DIR "${CMAKE_CURRENT_BINARY_DIR}/romfs")
        if (EXISTS "${ROMFS_DIR}" AND IS_DIRECTORY "${ROMFS_DIR}")
            nx_create_nro(butterscotch NACP Butterscotch.nacp ROMFS "${ROMFS_DIR}")
        else()
            nx_create_nro(butterscotch NACP Butterscotch.nacp)
        endif()
    elseif (PLATFORM STREQUAL "web")
        set_target_properties(butterscotch PROPERTIES SUFFIX ".mjs")

        target_link_options(
                butterscotch
                PRIVATE
                "-sMODULARIZE=1"
                "-sEXPORT_ES6=1"
                "-sENVIRONMENT=web"
                "-sWASMFS=1"
                "-sEXPORTED_RUNTIME_METHODS=['HEAP8', 'HEAPU8', 'HEAPF32', 'ccall', 'cwrap', 'specialHTMLTargets', 'UTF8ToString', 'stringToNewUTF8', 'setValue', 'FS']"
                "-sEXPORTED_FUNCTIONS=['_malloc', '_free', '_startRunner', '_mountOpfs', '_parseDataWin', '_getGameName', '_getGameDisplayName', '_freeDataWin', '_onKeyDown', '_onKeyUp', '_onMouseDown', '_onMouseUp', '_onMouseMove', '_requestRunnerExit']"
                "-sMIN_WEBGL_VERSION=2"
                "-sMAX_WEBGL_VERSION=2"
                "-sFULL_ES3=1"
                "-sALLOW_MEMORY_GROWTH"
                "-sINVOKE_RUN=0"
                "-sJSPI"
                "-sJSPI_EXPORTS=['startRunner', 'parseDataWin', 'mountOpfs']"
                # Useful to know when a stack overflow (that is, the WASM stack) happens
                "-sSTACK_OVERFLOW_CHECK=2"
                # Increases the stack size, needed because for some reason MiniAudio causes a stack overflow in DELTARUNE
                # "Aborted(stack overflow (Attempt to set SP to 0xfffff640, with stack limits [0x00000000 - 0x00010000]). If you require more stack space build with -sSTACK_SIZE=<bytes>)"
                "-sSTACK_SIZE=1MB"
                # We need this if we want to access "FS" from JavaScript (Module.FS.writeFile)
                "-sFORCE_FILESYSTEM=1"
                # "explicitSwapControl" and "renderViaOffscreenBackBuffer", see the web.c file
                "-sOFFSCREEN_FRAMEBUFFER=1"
        )
    endif()
    if(BACKEND STREQUAL "appkit")
        target_sources(butterscotch PRIVATE src/backends/${BACKEND}.m)
    else()
        target_sources(butterscotch PRIVATE src/backends/${BACKEND}.c)
    endif()

    if(ENABLE_ASAN AND NOT WIN32 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Haiku")
        target_link_libraries(butterscotch PRIVATE butterscotch_asan_opts)
    endif()

    #gamecontrollerdb
    add_custom_command(TARGET butterscotch POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_SOURCE_DIR}/vendor/gamecontrollerdb.txt
            $<TARGET_FILE_DIR:butterscotch>/gamecontrollerdb.txt
    )
elseif(PLATFORM STREQUAL "android")
    if (NOT ENABLE_MODERN_GL)
        message(FATAL_ERROR "Android requires modern gl!")
    endif()
    file(GLOB GL_SOURCES src/gl/*.c src/gl_common/*.c src/image/*.c)
    target_sources(butterscotch PRIVATE ${GL_SOURCES})
    target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src/gl)
    target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src/gl_common)
    target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src/image)
    add_compile_definitions(ENABLE_GLES PLATFORM_ANDROID)

    # Butterscotch VM/interpreter profiler
    option(ENABLE_VM_GML_PROFILER "Enable Butterscotch VM/interpreter profiler" ON)
    if(ENABLE_VM_GML_PROFILER)
        add_compile_definitions(ENABLE_VM_GML_PROFILER)
    endif()

    # Butterscotch VM/interpreter tracing
    option(ENABLE_VM_TRACING "Enable Butterscotch VM/interpreter tracing checks" ON)
    if(ENABLE_VM_TRACING)
        add_compile_definitions(ENABLE_VM_TRACING)
    endif()

    # Butterscotch VM opcode count profiler
    option(ENABLE_VM_OPCODE_PROFILER "Enable Butterscotch VM opcode count profiler" OFF)
    if(ENABLE_VM_OPCODE_PROFILER)
        add_compile_definitions(ENABLE_VM_OPCODE_PROFILER)
    endif()

    # Spatial grid logs
    option(ENABLE_SPATIAL_GRID_LOGS "Enable Spatial Grid logs" OFF)
    if(ENABLE_SPATIAL_GRID_LOGS)
        add_compile_definitions(ENABLE_SPATIAL_GRID_LOGS)
    endif()

    # VM unknown/stubbed function logs
    option(ENABLE_VM_STUB_LOGS "Enable VM unknown/stubbed function logs" ON)
    if(ENABLE_VM_STUB_LOGS)
        add_compile_definitions(ENABLE_VM_STUB_LOGS)
    endif()

    # stb_image
    target_include_directories(butterscotch PUBLIC vendor/stb/image)
    # stb_vorbis (for miniaudio's OGG decoding)
    target_include_directories(butterscotch PUBLIC vendor/stb/vorbis)
    # bzip2
    target_link_libraries(butterscotch PRIVATE bzip2)

    # Android NDK system libraries:
    # - log: __android_log_*
    # - GLESv3: OpenGL ES 3.0 functions
    # - OpenSLES: miniaudio's OpenSL ES backend (it dlopen's libaaudio.so at runtime when available, so no link-time aaudio dep)
    target_link_libraries(butterscotch PRIVATE log GLESv3 OpenSLES bzip2 stb_ds sha1 stb_vorbis)
elseif(PLATFORM STREQUAL "ps2")
    # The PS2 EE has a single-precision FPU only, so double is software-emulated
    add_compile_definitions(USE_FLOAT_REALS)
    # By disabling Int64 support, we can fit the entire RValue struct in 8 bytes, improving performance and memory usage
    add_compile_definitions(NO_RVALUE_INT64)

    # Butterscotch VM/interpreter profiler
    option(ENABLE_VM_GML_PROFILER "Enable Butterscotch VM/interpreter profiler" OFF)
    if(ENABLE_VM_GML_PROFILER)
        add_compile_definitions(ENABLE_VM_GML_PROFILER)
    endif()

    # Butterscotch VM/interpreter tracing
    option(ENABLE_VM_TRACING "Enable Butterscotch VM/interpreter tracing checks" OFF)
    if(ENABLE_VM_TRACING)
        add_compile_definitions(ENABLE_VM_TRACING)
    endif()

    # Butterscotch VM opcode count profiler
    option(ENABLE_VM_OPCODE_PROFILER "Enable Butterscotch VM opcode count profiler" OFF)
    if(ENABLE_VM_OPCODE_PROFILER)
        add_compile_definitions(ENABLE_VM_OPCODE_PROFILER)
    endif()

    # Spatial grid logs
    option(ENABLE_SPATIAL_GRID_LOGS "Enable Spatial Grid logs" OFF)
    if(ENABLE_SPATIAL_GRID_LOGS)
        add_compile_definitions(ENABLE_SPATIAL_GRID_LOGS)
    endif()

    # VM unknown/stubbed function logs
    option(ENABLE_VM_STUB_LOGS "Enable VM unknown/stubbed function logs" OFF)
    if(ENABLE_VM_STUB_LOGS)
        add_compile_definitions(ENABLE_VM_STUB_LOGS)
    endif()

    # Platform identifier for PS2-specific code paths (e.g., scratchpad allocation)
    add_compile_definitions(PLATFORM_PS2)

    # PS2 renderer hot path logs
    option(ENABLE_PS2_RENDERER_LOGS "Enable hot path logs in the PS2 renderer" OFF)
    if(ENABLE_PS2_RENDERER_LOGS)
        add_compile_definitions(ENABLE_PS2_RENDERER_LOGS)
    endif()

    # -fsingle-precision-constant: Treat unsuffixed float constants as single-precision to avoid accidental  float->double promotions on platforms with no hardware double
    # -Werror=double-promotion: Warn when something is being promoted to a double
    # -Wno-format: because there are too many formatting issues that, at the end of the day, do not matter
    target_compile_options(butterscotch PRIVATE -fsingle-precision-constant -Werror=double-promotion -Wno-format)

    if(PS2)
        # Compiling on the Docker container
        target_include_directories(butterscotch PRIVATE $ENV{PS2SDK}/ee/include $ENV{PS2SDK}/common/include $ENV{PS2DEV}/ee/include $ENV{GSKIT}/include)
        target_link_directories(butterscotch PRIVATE $ENV{PS2SDK}/ee/lib $ENV{GSKIT}/lib)
        target_link_libraries(butterscotch PRIVATE ${AUDIO_LIBRARIES} gskit dmakit audsrv pad mc kbd patches kernel c m stb_ds sha1)

        # Embed ps2sdk IRX modules (freesio2, freepad) as C arrays via bin2c
        # This avoids loading from rom0: which has compatibility issues between fat/slim PS2
        set(IRX_DIR $ENV{PS2SDK}/iop/irx)
        set(IRX_GEN_DIR ${CMAKE_BINARY_DIR}/generated/irx)
        file(MAKE_DIRECTORY ${IRX_GEN_DIR})

        add_custom_command(
            OUTPUT ${IRX_GEN_DIR}/freesio2_irx.c
            COMMAND $ENV{PS2SDK}/bin/bin2c ${IRX_DIR}/freesio2.irx ${IRX_GEN_DIR}/freesio2_irx.c freesio2_irx
            DEPENDS ${IRX_DIR}/freesio2.irx
            COMMENT "Embedding freesio2.irx"
        )
        add_custom_command(
            OUTPUT ${IRX_GEN_DIR}/mcman_irx.c
            COMMAND $ENV{PS2SDK}/bin/bin2c ${IRX_DIR}/mcman.irx ${IRX_GEN_DIR}/mcman_irx.c mcman_irx
            DEPENDS ${IRX_DIR}/mcman.irx
            COMMENT "Embedding mcman.irx"
        )
        add_custom_command(
            OUTPUT ${IRX_GEN_DIR}/mcserv_irx.c
            COMMAND $ENV{PS2SDK}/bin/bin2c ${IRX_DIR}/mcserv.irx ${IRX_GEN_DIR}/mcserv_irx.c mcserv_irx
            DEPENDS ${IRX_DIR}/mcserv.irx
            COMMENT "Embedding mcserv.irx"
        )
        add_custom_command(
            OUTPUT ${IRX_GEN_DIR}/freepad_irx.c
            COMMAND $ENV{PS2SDK}/bin/bin2c ${IRX_DIR}/freepad.irx ${IRX_GEN_DIR}/freepad_irx.c freepad_irx
            DEPENDS ${IRX_DIR}/freepad.irx
            COMMENT "Embedding freepad.irx"
        )
        # We need the USB mass storage IRX modules for writing gmon.out when not running from host: and for keyboard support
        add_custom_command(
            OUTPUT ${IRX_GEN_DIR}/usbd_irx.c
            COMMAND $ENV{PS2SDK}/bin/bin2c ${IRX_DIR}/usbd.irx ${IRX_GEN_DIR}/usbd_irx.c usbd_irx
            DEPENDS ${IRX_DIR}/usbd.irx
            COMMENT "Embedding usbd.irx"
        )
        add_custom_command(
            OUTPUT ${IRX_GEN_DIR}/ps2kbd_irx.c
            COMMAND $ENV{PS2SDK}/bin/bin2c ${IRX_DIR}/ps2kbd.irx ${IRX_GEN_DIR}/ps2kbd_irx.c ps2kbd_irx
            DEPENDS ${IRX_DIR}/ps2kbd.irx
            COMMENT "Embedding ps2kbd.irx"
        )
        if(AUDIO_BACKEND STREQUAL "ps2")
            add_custom_command(
                OUTPUT ${IRX_GEN_DIR}/freesd_irx.c
                COMMAND $ENV{PS2SDK}/bin/bin2c ${IRX_DIR}/freesd.irx ${IRX_GEN_DIR}/freesd_irx.c freesd_irx
                DEPENDS ${IRX_DIR}/freesd.irx
                COMMENT "Embedding freesd.irx"
            )
            add_custom_command(
                OUTPUT ${IRX_GEN_DIR}/audsrv_irx.c
                COMMAND $ENV{PS2SDK}/bin/bin2c ${IRX_DIR}/audsrv.irx ${IRX_GEN_DIR}/audsrv_irx.c audsrv_irx
                DEPENDS ${IRX_DIR}/audsrv.irx
                COMMENT "Embedding audsrv.irx"
            )
        endif()

        target_sources(butterscotch PRIVATE ${IRX_GEN_DIR}/freesio2_irx.c ${IRX_GEN_DIR}/mcman_irx.c ${IRX_GEN_DIR}/mcserv_irx.c ${IRX_GEN_DIR}/freepad_irx.c ${IRX_GEN_DIR}/usbd_irx.c ${IRX_GEN_DIR}/ps2kbd_irx.c)
        if(AUDIO_BACKEND STREQUAL "ps2")
            target_sources(butterscotch PRIVATE ${IRX_GEN_DIR}/freesd_irx.c ${IRX_GEN_DIR}/audsrv_irx.c)
        endif()
        target_include_directories(butterscotch PRIVATE ${IRX_GEN_DIR})

        # ===[ gprof Profiling Support ]===
        option(ENABLE_GPROF_PROFILING "Enable gprof profiling for PS2" OFF)
        if(ENABLE_GPROF_PROFILING)
            add_compile_definitions(GPROF_PROFILING)
            target_compile_options(butterscotch PRIVATE -pg)
            target_link_options(butterscotch PRIVATE -pg)

            add_custom_command(
                OUTPUT ${IRX_GEN_DIR}/bdm_irx.c
                COMMAND $ENV{PS2SDK}/bin/bin2c ${IRX_DIR}/bdm.irx ${IRX_GEN_DIR}/bdm_irx.c bdm_irx
                DEPENDS ${IRX_DIR}/bdm.irx
                COMMENT "Embedding bdm.irx (profiler)"
            )
            add_custom_command(
                OUTPUT ${IRX_GEN_DIR}/bdmfs_fatfs_irx.c
                COMMAND $ENV{PS2SDK}/bin/bin2c ${IRX_DIR}/bdmfs_fatfs.irx ${IRX_GEN_DIR}/bdmfs_fatfs_irx.c bdmfs_fatfs_irx
                DEPENDS ${IRX_DIR}/bdmfs_fatfs.irx
                COMMENT "Embedding bdmfs_fatfs.irx (profiler)"
            )
            add_custom_command(
                OUTPUT ${IRX_GEN_DIR}/usbmass_bd_irx.c
                COMMAND $ENV{PS2SDK}/bin/bin2c ${IRX_DIR}/usbmass_bd.irx ${IRX_GEN_DIR}/usbmass_bd_irx.c usbmass_bd_irx
                DEPENDS ${IRX_DIR}/usbmass_bd.irx
                COMMENT "Embedding usbmass_bd.irx (profiler)"
            )
            target_sources(butterscotch PRIVATE
                ${IRX_GEN_DIR}/bdm_irx.c
                ${IRX_GEN_DIR}/bdmfs_fatfs_irx.c
                ${IRX_GEN_DIR}/usbmass_bd_irx.c
            )
        endif()
    else()
        # This block is for when we are developing Butterscotch with CLion!
        # ps2sdk and gsKit scatter headers across per-module subdirectories;
        # the flat include/ layout only exists after building the SDK.
        # We use file(GLOB) to discover all include dirs automatically.
        file(GLOB PS2SDK_EE_INCLUDES ${CMAKE_SOURCE_DIR}/ps2sdk/ee/*/include)
        file(GLOB PS2SDK_EE_RPC_INCLUDES ${CMAKE_SOURCE_DIR}/ps2sdk/ee/rpc/*/include)
        file(GLOB PS2SDK_EE_NETWORK_INCLUDES ${CMAKE_SOURCE_DIR}/ps2sdk/ee/network/*/include)
        file(GLOB GSKIT_INCLUDES ${CMAKE_SOURCE_DIR}/gsKit/ee/*/include)

        # _EE is normally set by the PS2 toolchain; without it, tamtypes.h
        # refuses to define u64/u32/etc. We set it so CLion can resolve them.
        target_compile_definitions(butterscotch PRIVATE _EE)

        target_include_directories(butterscotch PRIVATE
                ${PS2SDK_EE_INCLUDES}
                ${PS2SDK_EE_RPC_INCLUDES}
                ${PS2SDK_EE_NETWORK_INCLUDES}
                ${CMAKE_SOURCE_DIR}/ps2sdk/common/include
                ${GSKIT_INCLUDES}
                # Newlib and GCC built-in headers are build artifacts (not in any repo),
                # so these are still extracted from Docker by setup.sh.
                ${CMAKE_SOURCE_DIR}/ps2dev-headers/newlib-include
                ${CMAKE_SOURCE_DIR}/ps2dev-headers/gcc-include
        )
    endif()
elseif(PLATFORM STREQUAL "ps3")
    if (NOT ENABLE_LEGACY_GL)
        message(FATAL_ERROR "PS3 requires legacy gl!")
    endif()
    file(GLOB GL_SOURCES src/gl_common/*.c src/gl_legacy/*.c src/image/*.c)
    target_sources(butterscotch PRIVATE ${GL_SOURCES})
    target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src/gl_legacy)
    target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src/image)
    target_include_directories(butterscotch PRIVATE ${CMAKE_SOURCE_DIR}/src/gl_common)

    # ps3gl
    file(GLOB PS3GL_SOURCES vendor/ps3gl/*.c)
    add_library(ps3gl STATIC ${PS3GL_SOURCES})
    target_include_directories(ps3gl SYSTEM PUBLIC vendor/ps3gl)
    target_compile_options(ps3gl PRIVATE -w)

    # mojoal
    add_library(mojoal STATIC vendor/mojoal/mojoal.c)
    target_include_directories(mojoal SYSTEM PUBLIC vendor/mojoal)
    target_compile_definitions(mojoal PRIVATE AL_LIBTYPE_STATIC)
    target_compile_options(mojoal PRIVATE -w)

    # Butterscotch VM/interpreter profiler
    option(ENABLE_VM_GML_PROFILER "Enable Butterscotch VM/interpreter profiler" OFF)
    if(ENABLE_VM_GML_PROFILER)
        add_compile_definitions(ENABLE_VM_GML_PROFILER)
    endif()

    # Butterscotch VM/interpreter tracing
    option(ENABLE_VM_TRACING "Enable Butterscotch VM/interpreter tracing checks" OFF)
    if(ENABLE_VM_TRACING)
        add_compile_definitions(ENABLE_VM_TRACING)
    endif()

    # Butterscotch VM opcode count profiler
    option(ENABLE_VM_OPCODE_PROFILER "Enable Butterscotch VM opcode count profiler" OFF)
    if(ENABLE_VM_OPCODE_PROFILER)
        add_compile_definitions(ENABLE_VM_OPCODE_PROFILER)
    endif()

    # Spatial grid logs
    option(ENABLE_SPATIAL_GRID_LOGS "Enable Spatial Grid logs" OFF)
    if(ENABLE_SPATIAL_GRID_LOGS)
        add_compile_definitions(ENABLE_SPATIAL_GRID_LOGS)
    endif()

    # VM unknown/stubbed function logs
    option(ENABLE_VM_STUB_LOGS "Enable VM unknown/stubbed function logs" OFF)
    if(ENABLE_VM_STUB_LOGS)
        add_compile_definitions(ENABLE_VM_STUB_LOGS)
    endif()

    # stb_image
    target_include_directories(butterscotch PUBLIC vendor/stb/image)

    # Platform identifier for PS3-specific code paths
    add_compile_definitions(PLATFORM_PS3)
    add_compile_definitions(AL_LIBTYPE_STATIC)

    set(CMAKE_EXE_LINKER_FLAGS "-mhard-float -fmodulo-sched -Wl,--gc-sections -L$ENV{PS3DEV}/ppu/lib -L$ENV{PS3DEV}/portlibs/ppu/lib")

    find_package(SDL2 REQUIRED)
    target_include_directories(butterscotch PRIVATE ${SDL2_INCLUDE_DIRS})
    # mojoal calls SDL atomics/threads, so SDL2 must link after it (static link order)
    target_link_libraries(mojoal PUBLIC ${SDL2_LIBRARIES})
    target_link_libraries(butterscotch PRIVATE bzip2 sha1 ps3gl mojoal ${SDL2_LIBRARIES} gcm_sys rsx sysutil io audio rt lv2 m stb_ds stb_vorbis)
elseif(PLATFORM STREQUAL "vita")
else()
    message(FATAL_ERROR "Unknown platform! ${PLATFORM}")
endif()

# Host-side unit tests. These intentionally link only the input-recording
# implementation and its small state/JSON dependencies, not the full runner.
if(PLATFORM STREQUAL "cli")
    enable_testing()
    add_executable(test_input_recording
        tests/test_input_recording.c
        src/input_recording.c
        src/json_reader.c
        src/json_writer.c
        src/log.c
        src/gettime.c
        src/runner_time.c
        src/runner_gamepad.c
        src/runner_keyboard.c
        src/runner_mouse.c
        src/random.c
        src/string_builder.c
        src/stb_ds.c
    )
    target_include_directories(test_input_recording PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    if(NOT MSVC)
        target_link_libraries(test_input_recording PRIVATE m)
    endif()
    add_test(NAME input_recording COMMAND test_input_recording)

    add_executable(test_time_replay
        tests/test_time_replay.c
        src/input_recording.c
        src/json_reader.c
        src/json_writer.c
        src/log.c
        src/gettime.c
        src/runner_time.c
        src/runner_gamepad.c
        src/runner_keyboard.c
        src/runner_mouse.c
        src/random.c
        src/string_builder.c
        src/stb_ds.c
    )
    target_include_directories(test_time_replay PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    if(NOT MSVC)
        target_link_libraries(test_time_replay PRIVATE m)
    endif()
    add_test(NAME time_replay COMMAND test_time_replay)

    # P1b Phase 4 hermetic audio harness. The direct lane links the real
    # miniaudio backend with only tiny DataWin/FMOD linkage stubs, while the
    # blackbox lane spawns the engine binary from this same build. The donor
    # fixture is external to the engine checkout, so incomplete checkouts get an
    # explicit CTest skip rather than a misleading runner failure.
    if(AUDIO_BACKEND STREQUAL "miniaudio")
        get_filename_component(AUDIO_NULL_DONOR_DIR "${CMAKE_SOURCE_DIR}/../original" REALPATH)
        add_executable(test_audio_null_device
            tests/test_audio_null_device.c
            src/audio/miniaudio/ma_audio_system.c
            src/log.c
            src/stb_ds.c
        )
        add_dependencies(test_audio_null_device butterscotch)
        target_include_directories(test_audio_null_device PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/audio/miniaudio
            ${CMAKE_SOURCE_DIR}/vendor/miniaudio
            ${CMAKE_SOURCE_DIR}/vendor/stb/ds
            ${CMAKE_SOURCE_DIR}/vendor/stb/vorbis
        )
        target_compile_definitions(test_audio_null_device PRIVATE
            AUDIO_NULL_ENGINE_BIN="$<TARGET_FILE:butterscotch>"
            AUDIO_NULL_DONOR_DIR="${AUDIO_NULL_DONOR_DIR}"
            AUDIO_NULL_OUT_DIR="${CMAKE_CURRENT_BINARY_DIR}/audio-null-e2e"
        )
        if(TARGET butterscotch_asan_opts)
            target_link_libraries(test_audio_null_device PRIVATE butterscotch_asan_opts)
        endif()
        if(NOT MSVC)
            target_link_libraries(test_audio_null_device PRIVATE m pthread ${CMAKE_DL_LIBS})
        endif()
        set(AUDIO_NULL_FIXTURES_PRESENT TRUE)
        foreach(AUDIO_NULL_FIXTURE IN ITEMS
            "${AUDIO_NULL_DONOR_DIR}/data.win"
            "${AUDIO_NULL_DONOR_DIR}/audiogroup1.dat"
            "${AUDIO_NULL_DONOR_DIR}/audiogroup2.dat"
            "${AUDIO_NULL_DONOR_DIR}/voidstranger_data.csv"
        )
            if(NOT EXISTS "${AUDIO_NULL_FIXTURE}")
                set(AUDIO_NULL_FIXTURES_PRESENT FALSE)
            endif()
        endforeach()
        if(AUDIO_NULL_FIXTURES_PRESENT)
            add_test(NAME audio_null_device COMMAND test_audio_null_device)
        else()
            add_test(NAME audio_null_device
                COMMAND ${CMAKE_COMMAND} -E echo "SKIP: audio_null_device requires the complete pinned donor fixture set")
            set_tests_properties(audio_null_device PROPERTIES
                SKIP_REGULAR_EXPRESSION "^SKIP:")
        endif()
    endif()

    add_executable(test_audio_restore
        tests/test_audio_restore.c
        src/snapshot/capture_audio.c
        src/snapshot/install_fault.c
        src/audio/miniaudio/ma_audio_system.c
        src/noop_audio_system.c
        src/log.c
        src/stb_ds.c
    )
    target_include_directories(test_audio_restore PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/audio/miniaudio
        ${CMAKE_SOURCE_DIR}/vendor/miniaudio
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
        ${CMAKE_SOURCE_DIR}/vendor/stb/vorbis
    )
    if(TARGET butterscotch_asan_opts)
        target_link_libraries(test_audio_restore PRIVATE butterscotch_asan_opts)
    endif()
    target_link_libraries(test_audio_restore PRIVATE butterscotch_vssnap)
    if(NOT MSVC)
        target_link_libraries(test_audio_restore PRIVATE m pthread ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME audio_restore COMMAND test_audio_restore)

    # P1b Phase 2 Task 4 loop-reconciliation blackbox harness. Forks the real
    # engine binary from this same build against the donor game and drives the
    # v2 restore control-plane file protocol from an in-process controller
    # thread, proving frame-count continuity, recorder reload lineage,
    # consumed[] rewind immunity, and held-input neutralization end to end.
    get_filename_component(LOOP_RECON_DONOR_DIR "${CMAKE_SOURCE_DIR}/../original" REALPATH)
    get_filename_component(LOOP_RECON_INPUTS "${CMAKE_SOURCE_DIR}/../tests/corpus/mid-battle-inputs.v2.json" REALPATH)
    get_filename_component(LOOP_RECON_TIMELOG "${CMAKE_SOURCE_DIR}/../tests/corpus/mid-battle-time.v2.json" REALPATH)
    add_executable(test_loop_reconciliation
        tests/test_loop_reconciliation.c
        src/input_recording.c
        src/json_reader.c
        src/json_writer.c
        src/log.c
        src/gettime.c
        src/runner_time.c
        src/runner_gamepad.c
        src/runner_keyboard.c
        src/runner_mouse.c
        src/random.c
        src/string_builder.c
        src/stb_ds.c
    )
    add_dependencies(test_loop_reconciliation butterscotch)
    target_include_directories(test_loop_reconciliation PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    target_compile_definitions(test_loop_reconciliation PRIVATE
        LOOP_RECON_ENGINE_BIN="$<TARGET_FILE:butterscotch>"
        LOOP_RECON_DONOR_DIR="${LOOP_RECON_DONOR_DIR}"
        LOOP_RECON_INPUTS="${LOOP_RECON_INPUTS}"
        LOOP_RECON_TIMELOG="${LOOP_RECON_TIMELOG}"
        LOOP_RECON_OUT_DIR="${CMAKE_BINARY_DIR}/loop-recon-e2e"
    )
    # Scenario B drives physical keys through the desktop SDL2 event pump
    # (--test-post-handback-input-key, see cli/args.c validation). Other
    # backends reject the flag at startup, so mark the capability explicitly
    # and let the test skip that scenario instead of failing structurally.
    if(BACKEND STREQUAL "sdl2")
        target_compile_definitions(test_loop_reconciliation PRIVATE
            LOOP_RECON_INPUT_PUMP_SDL2=1
        )
    endif()
    # Scenario D requires the real miniaudio backend because it launches with
    # --headless-audio-null. Non-miniaudio builds still compile and run the
    # harness, but the scenario reports an explicit capability skip instead of
    # failing after loop.c falls back to the incapable noop backend.
    if(AUDIO_BACKEND STREQUAL "miniaudio")
        target_compile_definitions(test_loop_reconciliation PRIVATE
            LOOP_RECON_AUDIO_NULL_MINIAUDIO=1
        )
    endif()
    target_link_libraries(test_loop_reconciliation PRIVATE
        butterscotch_vssnap
    )
    if(NOT MSVC)
        target_link_libraries(test_loop_reconciliation PRIVATE m pthread)
    endif()
    add_test(NAME loop_reconciliation COMMAND test_loop_reconciliation)

    add_executable(test_restore_file_state
        tests/test_restore_file_state.c
        src/restore_file_state.c
        src/ini.c
        src/log.c
        src/stb_ds.c
    )
    target_include_directories(test_restore_file_state PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    if(NOT MSVC)
        target_link_libraries(test_restore_file_state PRIVATE m)
    endif()
    add_test(NAME restore_file_state COMMAND test_restore_file_state)

    add_executable(test_vssnap_container
        tests/test_vssnap_container.c
    )
    target_link_libraries(test_vssnap_container PRIVATE butterscotch_vssnap)
    add_test(NAME vssnap_container COMMAND test_vssnap_container)
    # Focused integration assertion for the P1b donor identity field. Keep this
    # target outside the dependency-free vssnap layer: it intentionally links
    # the real DataWin parser closure and parses a committed donor fixture with
    # every load type.
    get_filename_component(DATAWIN_SHA256_FIXTURE "${CMAKE_SOURCE_DIR}/tests/loritta-and-the-stars/data.win" REALPATH)
    add_executable(test_datawin_sha256
        tests/test_datawin_sha256.c
        src/data_win.c
        src/binary_reader.c
        src/log.c
        src/stb_ds.c
        src/snapshot/sha256.c
    )
    target_include_directories(test_datawin_sha256 PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    target_compile_definitions(test_datawin_sha256 PRIVATE
        DATAWIN_SHA256_FIXTURE="${DATAWIN_SHA256_FIXTURE}"
    )
    add_test(NAME datawin_sha256 COMMAND test_datawin_sha256)

    # Test-only engine-model closure helper for layer-2 graph tests. This is the
    # same minimal host-test closure proven by the Phase-0 spike tests; unlike
    # those targets it links no spike translation units.
    add_library(p1b_test_engine_model STATIC
        src/gml_array.c
        src/gml_method.c
        src/instance.c
        src/int_rvalue_hashmap.c
        ${PHYSICS_SOURCES}
        src/log.c
        src/stb_ds.c
        src/gettime.c
        src/runner_time.c
        src/d3d_state.c
        src/runtime_layer_ownership.c
        src/ini.c
        src/restore_file_state.c
        src/spatial_grid.c
        src/runner_object_lists.c
        src/data_win.c
        src/binary_reader.c
        src/snapshot/sha256.c
    )
    target_include_directories(p1b_test_engine_model PUBLIC
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    if(TARGET butterscotch_asan_opts)
        target_link_libraries(p1b_test_engine_model PRIVATE butterscotch_asan_opts)
    endif()
    if(ENABLE_PHYSICS)
        target_link_libraries(p1b_test_engine_model PUBLIC butterscotch_box2d)
    endif()

    add_executable(test_graph_roundtrip
        tests/test_graph_roundtrip.c
    )
    target_include_directories(test_graph_roundtrip PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    target_link_libraries(test_graph_roundtrip PRIVATE
        butterscotch_snapshot_core
        p1b_test_engine_model
    )
    if(NOT MSVC)
        target_link_libraries(test_graph_roundtrip PRIVATE m)
    endif()
    add_test(NAME graph_roundtrip COMMAND test_graph_roundtrip)

    add_executable(test_capture_instances
        tests/test_capture_instances.c
    )
    target_include_directories(test_capture_instances PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    target_link_libraries(test_capture_instances PRIVATE
        butterscotch_snapshot_core
        p1b_test_engine_model
    )
    if(NOT MSVC)
        target_link_libraries(test_capture_instances PRIVATE m)
    endif()
    add_test(NAME capture_instances COMMAND test_capture_instances)

    add_executable(test_capture_pools
        tests/test_capture_pools.c
    )
    target_include_directories(test_capture_pools PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    target_link_libraries(test_capture_pools PRIVATE
        butterscotch_snapshot_core
        p1b_test_engine_model
    )
    if(NOT MSVC)
        target_link_libraries(test_capture_pools PRIVATE m)
    endif()
    add_test(NAME capture_pools COMMAND test_capture_pools)

    add_executable(test_capture_semantic
        tests/test_capture_semantic.c
    )
    target_include_directories(test_capture_semantic PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    target_compile_definitions(test_capture_semantic PRIVATE
        CAPTURE_SEMANTIC_ENGINE_BIN="${CMAKE_SOURCE_DIR}/build/butterscotch"
        CAPTURE_SEMANTIC_DONOR_DIR="${CMAKE_SOURCE_DIR}/../original"
        CAPTURE_SEMANTIC_INPUTS="${CMAKE_SOURCE_DIR}/../tests/corpus/mid-battle-inputs.v2.json"
        CAPTURE_SEMANTIC_TIMELOG="${CMAKE_SOURCE_DIR}/../tests/corpus/mid-battle-time.v2.json"
        CAPTURE_SEMANTIC_OUT_DIR="${CMAKE_BINARY_DIR}/capture-semantic-e2e"
    )
    target_link_libraries(test_capture_semantic PRIVATE
        butterscotch_snapshot_core
        p1b_test_engine_model
    )
    if(NOT MSVC)
        target_link_libraries(test_capture_semantic PRIVATE m)
    endif()
    add_test(NAME capture_semantic COMMAND test_capture_semantic)

    add_executable(test_capture_completeness
        tests/test_capture_completeness.c
    )
    target_include_directories(test_capture_completeness PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/tests
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    target_link_libraries(test_capture_completeness PRIVATE
        butterscotch_snapshot_core
        p1b_test_engine_model
    )
    if(NOT MSVC)
        target_link_libraries(test_capture_completeness PRIVATE m)
    endif()
    add_test(NAME capture_completeness COMMAND test_capture_completeness)

    # Tilemap copy-on-write, rebind validation, and persistent inactive-room
    # choreography oracle. vm_builtins is compiled into this target with dead
    # stripping so the test invokes the real builtin implementations while the
    # test supplies only the tiny runner lookup closure.
    add_executable(test_tilemap_persistent
        tests/test_tilemap_persistent.c
        src/vm_builtins.c
    )
    target_include_directories(test_tilemap_persistent PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/video
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
        ${CMAKE_SOURCE_DIR}/vendor/stb/vorbis
        ${CMAKE_SOURCE_DIR}/vendor/box2d/include
        ${CMAKE_SOURCE_DIR}/vendor/md5
        ${CMAKE_SOURCE_DIR}/vendor/sha1
        ${CMAKE_SOURCE_DIR}/vendor/base64
        ${CMAKE_SOURCE_DIR}/vendor/miniz
    )
    target_compile_definitions(test_tilemap_persistent PRIVATE
        BUTTERSCOTCH_TILEMAP_TEST_HOOKS
    )
    if(NOT MSVC)
        target_compile_options(test_tilemap_persistent PRIVATE
            -ffunction-sections -fdata-sections
        )
        if(APPLE)
            target_link_options(test_tilemap_persistent PRIVATE -Wl,-dead_strip)
        else()
            target_link_options(test_tilemap_persistent PRIVATE -Wl,--gc-sections)
        endif()
    endif()
    target_link_libraries(test_tilemap_persistent PRIVATE
        butterscotch_snapshot_core
        p1b_test_engine_model
    )
    if(TARGET butterscotch_asan_opts)
        target_link_libraries(test_tilemap_persistent PRIVATE butterscotch_asan_opts)
    endif()
    if(NOT MSVC)
        target_link_libraries(test_tilemap_persistent PRIVATE m)
    endif()
    add_test(NAME tilemap_persistent COMMAND test_tilemap_persistent)

    add_executable(test_paths_refer_to_same_file
        tests/test_paths_refer_to_same_file.c
        src/cli/path_utils.c
    )
    target_include_directories(test_paths_refer_to_same_file PRIVATE
        ${CMAKE_SOURCE_DIR}/src
    )
    add_test(NAME paths_refer_to_same_file COMMAND test_paths_refer_to_same_file)

    add_executable(test_overlay_hermetic
        tests/test_overlay_hermetic.c
        src/overlay_file_system.c
        src/log.c
    )
    target_include_directories(test_overlay_hermetic PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    add_test(NAME overlay_hermetic COMMAND test_overlay_hermetic)

    # Natural surface-install failure proof: drives the production chain
    # install_surfaces_meta -> vtable installSurfaceTable ->
    # GLCommon_installSurfaceTable in a hidden GL window with a serialized
    # slot whose driver-illegal dimensions (positive, wire-valid, below
    # INT32_MAX, above GL_MAX_TEXTURE_SIZE) make the driver itself refuse
    # construction mid-build. No fault hooks anywhere in the chain; asserts
    # verbatim diagnostic propagation and byte-identical live-table
    # fail-close. Same hidden-window GL harness shape as the spike pixel
    # proof, so it is sdl2-backend only.
    if(BACKEND STREQUAL "sdl2")
        add_executable(test_install_surface_natural_failure
            tests/test_install_surface_natural_failure.c
            src/gl/gl_renderer.c
            src/gl_common/gl_common.c
            src/snapshot/capture_surfaces.c
            src/snapshot/capture_surfaces_meta.c
            src/snapshot/vssnap.c
            src/snapshot/vssnap_chunks.c
            src/snapshot/sha256.c
            src/backends/sdl2.c
            src/default_font/default_font.c
            src/default_font/jetbrains_mono_extrabold_font.c
            src/log.c
            src/gettime.c
        )
        target_include_directories(test_install_surface_natural_failure PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/gl
            ${CMAKE_SOURCE_DIR}/src/gl_common
            ${CMAKE_SOURCE_DIR}/src/image
            ${CMAKE_SOURCE_DIR}/vendor/glad/include
            ${CMAKE_SOURCE_DIR}/vendor/stb/ds
            ${CMAKE_SOURCE_DIR}/vendor/stb/image
            ${SDL2_INCLUDE_DIRS}
        )
        target_link_directories(test_install_surface_natural_failure PRIVATE ${SDL2_LIBRARY_DIRS})
        target_link_libraries(test_install_surface_natural_failure PRIVATE glad butterscotch_miniz ${SDL2_LIBRARIES} ${CMAKE_DL_LIBS})
        if(TARGET butterscotch_asan_opts)
            target_link_libraries(test_install_surface_natural_failure PRIVATE butterscotch_asan_opts)
        endif()
        if(NOT MSVC)
            target_link_libraries(test_install_surface_natural_failure PRIVATE m)
        endif()
        add_test(NAME install_surface_natural_failure COMMAND test_install_surface_natural_failure)
        add_executable(test_surface_restore
            tests/test_surface_restore.c
            src/gl/gl_renderer.c
            src/gl_common/gl_common.c
            src/noop_renderer.c
            src/snapshot/capture_surfaces.c
            src/snapshot/capture_surfaces_meta.c
            src/snapshot/vssnap.c
            src/snapshot/vssnap_chunks.c
            src/snapshot/sha256.c
            src/backends/sdl2.c
            src/default_font/default_font.c
            src/default_font/jetbrains_mono_extrabold_font.c
            src/log.c
            src/gettime.c
        )
        target_include_directories(test_surface_restore PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/gl
            ${CMAKE_SOURCE_DIR}/src/gl_common
            ${CMAKE_SOURCE_DIR}/src/image
            ${CMAKE_SOURCE_DIR}/vendor/glad/include
            ${CMAKE_SOURCE_DIR}/vendor/stb/ds
            ${CMAKE_SOURCE_DIR}/vendor/stb/image
            ${SDL2_INCLUDE_DIRS}
        )
        target_link_directories(test_surface_restore PRIVATE ${SDL2_LIBRARY_DIRS})
        target_link_libraries(test_surface_restore PRIVATE glad butterscotch_miniz ${SDL2_LIBRARIES} ${CMAKE_DL_LIBS})
        if(TARGET butterscotch_asan_opts)
            target_link_libraries(test_surface_restore PRIVATE butterscotch_asan_opts)
        endif()
        if(NOT MSVC)
            target_link_libraries(test_surface_restore PRIVATE m)
        endif()
        add_test(NAME surface_restore COMMAND test_surface_restore)

        add_executable(test_render_state
            tests/test_render_state.c
            src/gl/gl_renderer.c
            src/gl_common/gl_common.c
            src/noop_renderer.c
            src/d3d_state.c
            src/snapshot/sha256.c
            src/backends/sdl2.c
            src/default_font/default_font.c
            src/default_font/jetbrains_mono_extrabold_font.c
            src/log.c
            src/gettime.c
        )
        target_include_directories(test_render_state PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/gl
            ${CMAKE_SOURCE_DIR}/src/gl_common
            ${CMAKE_SOURCE_DIR}/src/image
            ${CMAKE_SOURCE_DIR}/vendor/glad/include
            ${CMAKE_SOURCE_DIR}/vendor/stb/ds
            ${CMAKE_SOURCE_DIR}/vendor/stb/image
            ${SDL2_INCLUDE_DIRS}
        )
        target_link_directories(test_render_state PRIVATE ${SDL2_LIBRARY_DIRS})
        target_link_libraries(test_render_state PRIVATE butterscotch_snapshot_core glad ${SDL2_LIBRARIES} ${CMAKE_DL_LIBS})
        if(TARGET butterscotch_asan_opts)
            target_link_libraries(test_render_state PRIVATE butterscotch_asan_opts)
        endif()
        if(NOT MSVC)
            target_link_libraries(test_render_state PRIVATE m)
        endif()
        add_test(NAME render_state COMMAND test_render_state)

        add_executable(test_legacy_render_state
            tests/test_legacy_render_state.c
            src/gl_legacy/gl_legacy_renderer.c
            src/gl_common/gl_common.c
            src/backends/sdl2.c
            src/default_font/default_font.c
            src/default_font/jetbrains_mono_extrabold_font.c
            src/log.c
            src/gettime.c
        )
        target_include_directories(test_legacy_render_state PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/gl_legacy
            ${CMAKE_SOURCE_DIR}/src/gl_common
            ${CMAKE_SOURCE_DIR}/src/image
            ${CMAKE_SOURCE_DIR}/vendor/glad/include
            ${CMAKE_SOURCE_DIR}/vendor/stb/ds
            ${CMAKE_SOURCE_DIR}/vendor/stb/image
            ${SDL2_INCLUDE_DIRS}
        )
        target_link_directories(test_legacy_render_state PRIVATE ${SDL2_LIBRARY_DIRS})
        target_link_libraries(test_legacy_render_state PRIVATE glad butterscotch_miniz ${SDL2_LIBRARIES} ${CMAKE_DL_LIBS})
        if(TARGET butterscotch_asan_opts)
            target_link_libraries(test_legacy_render_state PRIVATE butterscotch_asan_opts)
        endif()
        if(NOT MSVC)
            target_link_libraries(test_legacy_render_state PRIVATE m)
        endif()
        add_test(NAME legacy_render_state COMMAND test_legacy_render_state)
    endif()

    # rr2-C-P1-10: compile every install/teardown workload translation unit
    # directly into this target. Linking the precompiled snapshot/model static
    # libraries would leave their malloc/calloc/realloc/free/strdup calls
    # unremapped and make the in-process alloc-delta oracle vacuous.
    add_executable(test_install_teardown
        tests/test_install_teardown.c
        src/snapshot/spike_counted_alloc.c
        src/snapshot/sha256.c
        src/snapshot/digs.c
        src/snapshot/vssnap.c
        src/snapshot/vssnap_chunks.c
        src/snapshot/vssnap_json.c
        src/snapshot/graph_encode.c
        src/snapshot/graph_decode.c
        src/snapshot/capture_runner.c
        src/snapshot/capture_pools.c
        src/snapshot/capture_render.c
        src/snapshot/capture_file.c
        src/snapshot/capture_time.c
        src/snapshot/capture_input.c
        src/snapshot/capture_layers.c
        src/snapshot/capture_vspc.c
        src/snapshot/capture_surfaces.c
        src/snapshot/capture_surfaces_meta.c
        src/snapshot/capture_semantic.c
        src/snapshot/install.c
        src/snapshot/install_fault.c
        src/snapshot/teardown.c
        src/gml_array.c
        src/gml_method.c
        src/instance.c
        src/int_rvalue_hashmap.c
        ${PHYSICS_SOURCES}
        src/log.c
        src/stb_ds.c
        src/gettime.c
        src/runner_time.c
        src/d3d_state.c
        src/runtime_layer_ownership.c
        src/ini.c
        src/restore_file_state.c
        src/spatial_grid.c
        src/runner_object_lists.c
        src/data_win.c
        src/binary_reader.c
    )
    target_include_directories(test_install_teardown PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    target_compile_definitions(test_install_teardown PRIVATE
        malloc=spike_counted_malloc
        calloc=spike_counted_calloc
        realloc=spike_counted_realloc
        free=spike_counted_free
        strdup=spike_counted_strdup
    )
    target_link_libraries(test_install_teardown PRIVATE
        butterscotch_miniz
    )
    if(TARGET butterscotch_asan_opts)
        target_link_libraries(test_install_teardown PRIVATE butterscotch_asan_opts)
    endif()
    if(ENABLE_PHYSICS)
        target_link_libraries(test_install_teardown PRIVATE butterscotch_box2d)
    endif()
    if(NOT MSVC)
        target_link_libraries(test_install_teardown PRIVATE m)
    endif()
    add_test(NAME install_teardown COMMAND test_install_teardown)

if(P1B_SPIKES_ENABLED)
    add_executable(test_spike_graph
        tests/test_spike_graph.c
        src/snapshot/spike_graph.c
        src/gml_array.c
        src/gml_method.c
        src/instance.c
        src/int_rvalue_hashmap.c
        ${PHYSICS_SOURCES}
        src/log.c
        src/stb_ds.c
        src/gettime.c
    )
    target_include_directories(test_spike_graph PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    if(ENABLE_PHYSICS)
        target_link_libraries(test_spike_graph PRIVATE butterscotch_box2d)
    endif()
    if(NOT MSVC)
        target_link_libraries(test_spike_graph PRIVATE m)
    endif()
    add_test(NAME spike_graph COMMAND test_spike_graph)

    # P1b Phase 0 Task 2 donor-slice spike harness. Spawns the butterscotch
    # binary from this same spike-enabled build as a child process replaying the
    # mid-battle corpus route, then verifies the dumped graph bytes in-process.
    # The production default binary intentionally cannot do this: it has no
    # spike CLI flags. Paths are baked
    # at configure time because the donor/corpus/output roots live in the
    # Annotated superproject one level above the engine submodule.
    get_filename_component(SPIKE_DONOR_DIR "${CMAKE_SOURCE_DIR}/../original" REALPATH)
    get_filename_component(SPIKE_INPUTS "${CMAKE_SOURCE_DIR}/../tests/corpus/mid-battle-inputs.v2.json" REALPATH)
    get_filename_component(SPIKE_TIMELOG "${CMAKE_SOURCE_DIR}/../tests/corpus/mid-battle-time.v2.json" REALPATH)
    get_filename_component(SPIKE_OUT_DIR "${CMAKE_SOURCE_DIR}/../out/p1b-spike" REALPATH)
    add_executable(test_spike_donor_slice
        tests/test_spike_donor_slice.c
        src/snapshot/spike_graph.c
        src/gml_array.c
        src/gml_method.c
        src/instance.c
        src/int_rvalue_hashmap.c
        ${PHYSICS_SOURCES}
        src/input_recording.c
        src/json_reader.c
        src/json_writer.c
        src/log.c
        src/gettime.c
        src/runner_time.c
        src/runner_gamepad.c
        src/runner_keyboard.c
        src/runner_mouse.c
        src/random.c
        src/string_builder.c
        src/stb_ds.c
    )
    add_dependencies(test_spike_donor_slice butterscotch)
    target_include_directories(test_spike_donor_slice PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    target_compile_definitions(test_spike_donor_slice PRIVATE
        SPIKE_ENGINE_BIN="$<TARGET_FILE:butterscotch>"
        SPIKE_DONOR_DIR="${SPIKE_DONOR_DIR}"
        SPIKE_INPUTS="${SPIKE_INPUTS}"
        SPIKE_TIMELOG="${SPIKE_TIMELOG}"
        SPIKE_DUMP_PATH="${SPIKE_OUT_DIR}/donor-slice-f996.bin"
        SPIKE_RUN_LOG="${SPIKE_OUT_DIR}/donor-slice-run.log"
    )
    if(ENABLE_PHYSICS)
        target_link_libraries(test_spike_donor_slice PRIVATE butterscotch_box2d)
    endif()
    if(NOT MSVC)
        target_link_libraries(test_spike_donor_slice PRIVATE m)
    endif()
    set(P1B_SPIKE_DONOR_FIXTURES_PRESENT TRUE)
    foreach(P1B_SPIKE_FIXTURE IN ITEMS
        "${SPIKE_DONOR_DIR}/data.win"
        "${SPIKE_DONOR_DIR}/audiogroup1.dat"
        "${SPIKE_DONOR_DIR}/audiogroup2.dat"
        "${SPIKE_DONOR_DIR}/voidstranger_data.csv"
        "${SPIKE_INPUTS}"
        "${SPIKE_TIMELOG}"
    )
        if(NOT EXISTS "${P1B_SPIKE_FIXTURE}")
            set(P1B_SPIKE_DONOR_FIXTURES_PRESENT FALSE)
        endif()
    endforeach()
    if(P1B_SPIKE_DONOR_FIXTURES_PRESENT)
        add_test(NAME spike_donor_slice COMMAND test_spike_donor_slice)
    else()
        add_test(NAME spike_donor_slice
            COMMAND ${CMAKE_COMMAND} -E echo "SKIP: spike_donor_slice requires the complete pinned donor fixture set and mid-battle corpus fixtures")
        set_tests_properties(spike_donor_slice PROPERTIES
            SKIP_REGULAR_EXPRESSION "^SKIP:")
    endif()

    # P1b Phase 0 Task 3 lifecycle spike harness: 10k install/teardown
    # iterations over a synthetic-but-real-typed runner state population.
    # Links the same proven host-test closure as test_spike_graph plus ini.c
    # for real INI state. butterscotch_asan_opts carries the ASan
    # instrumentation (interface target, populated when ENABLE_ASAN is on);
    # without it these sources would compile with zero instrumentation.
    add_executable(test_spike_lifecycle_10k
        tests/test_spike_lifecycle_10k.c
        src/snapshot/spike_lifecycle.c
        src/snapshot/spike_counted_alloc.c
        src/gml_array.c
        src/gml_method.c
        src/instance.c
        src/int_rvalue_hashmap.c
        src/ini.c
        ${PHYSICS_SOURCES}
        src/log.c
        src/stb_ds.c
        src/gettime.c
    )
    target_include_directories(test_spike_lifecycle_10k PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/vendor/stb/ds
    )
    # Exact counting-allocator hook: remap the allocation entry points in
    # every workload TU to the spike_counted_* wrappers (the wrapper TU itself
    # #undefs the remap before implementing). See spike_counted_alloc.h.
    target_compile_definitions(test_spike_lifecycle_10k PRIVATE
        malloc=spike_counted_malloc
        calloc=spike_counted_calloc
        realloc=spike_counted_realloc
        free=spike_counted_free
        strdup=spike_counted_strdup
    )
    if(TARGET butterscotch_asan_opts)
        target_link_libraries(test_spike_lifecycle_10k PRIVATE butterscotch_asan_opts)
    endif()
    if(ENABLE_PHYSICS)
        target_link_libraries(test_spike_lifecycle_10k PRIVATE butterscotch_box2d)
    endif()
    if(NOT MSVC)
        target_link_libraries(test_spike_lifecycle_10k PRIVATE m)
    endif()
    add_test(NAME spike_lifecycle_10k COMMAND test_spike_lifecycle_10k)

    # P1b Phase 0 Task 4 surface pixel spike. This target intentionally links
    # the real SDL2 backend and modern-GL renderer rather than mocking surface
    # storage: the proof must exercise hidden-window GL FBOs, append-only ids,
    # tombstones, depth-renderbuffer synchronization, and SetPixels Y-flip logic.
    # Non-SDL2 CLI configurations skip it because platformInit/platformGetProcAddress
    # are supplied here by the SDL2 backend specifically.
    if(BACKEND STREQUAL "sdl2")
        add_executable(test_spike_surface_pixels
            tests/test_spike_surface_pixels.c
            src/gl/gl_renderer.c
            src/gl_common/gl_common.c
            src/backends/sdl2.c
            src/default_font/default_font.c
            src/default_font/jetbrains_mono_extrabold_font.c
            src/log.c
            src/gettime.c
        )
        target_include_directories(test_spike_surface_pixels PRIVATE
            ${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/src/gl
            ${CMAKE_SOURCE_DIR}/src/gl_common
            ${CMAKE_SOURCE_DIR}/src/image
            ${CMAKE_SOURCE_DIR}/vendor/glad/include
            ${CMAKE_SOURCE_DIR}/vendor/stb/ds
            ${CMAKE_SOURCE_DIR}/vendor/stb/image
            ${SDL2_INCLUDE_DIRS}
        )
        target_link_directories(test_spike_surface_pixels PRIVATE ${SDL2_LIBRARY_DIRS})
        target_link_libraries(test_spike_surface_pixels PRIVATE glad ${SDL2_LIBRARIES} ${CMAKE_DL_LIBS})
        if(NOT MSVC)
            target_link_libraries(test_spike_surface_pixels PRIVATE m)
        endif()
        add_test(NAME spike_surface_pixels COMMAND test_spike_surface_pixels)
    endif()
endif()
endif()
