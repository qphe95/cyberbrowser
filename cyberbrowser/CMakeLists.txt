# CyberBrowser
# A browser built from HTML parsing, CSS layout, QuickJS, and a Vulkan renderer.

cmake_minimum_required(VERSION 3.16)
project(cyberbrowser VERSION 1.0.0 LANGUAGES C)

# compile_commands.json, used by tools/gc_store_check.py
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# GNU C17: the code uses GNU extensions (statement expressions, __typeof__,
# __attribute__((cleanup)), range designators) supported by GCC and Clang.
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

# MSVC's own C compiler does not implement those extensions. With Visual
# Studio, build with the bundled Clang toolset instead:
#   cmake .. -G "Visual Studio 17 2022" -A x64 -T ClangCL
if(MSVC AND NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR
        "cyberbrowser is written in GNU C and needs GCC or Clang. "
        "With Visual Studio use the ClangCL toolset (-T ClangCL), or build with MinGW.")
endif()

# With MinGW, every executable links its runtime (libgcc, libwinpthread)
# statically: each is one file that runs on any Windows, needing only the
# DLLs Windows has.
if(MINGW)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static")
endif()

# =============================================================================
# Options
# =============================================================================
option(BE_BUILD_TESTS "Build tests" ON)
option(BE_BUILD_SHARED "Build as shared library" OFF)
option(BE_BUILD_VULKAN "Build Vulkan renderer backend" OFF)
# JS values are 8 bytes, NaN-boxed (JS_PERF_DESIGN.md section 5.1, N3); ON
# keeps the 16-byte layout, the reference the 8-byte one was checked against.
option(QJS_VALUE16 "16-byte JS values instead of 8-byte NaN-boxed ones" OFF)
if(NOT QJS_VALUE16)
    add_compile_definitions(QJS_VALUE8)
endif()

# =============================================================================
# Platform detection
# =============================================================================
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(BE_PLATFORM_MACOS ON)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Android")
    set(BE_PLATFORM_ANDROID ON)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(BE_PLATFORM_WINDOWS ON)
else()
    set(BE_PLATFORM_LINUX ON)
endif()

# =============================================================================
# Find dependencies
# =============================================================================
find_package(Threads REQUIRED)

# =============================================================================
# Source files
# =============================================================================
set(BE_SOURCES
    src/html_media_extract.c
    src/js_quickjs.c
    src/code_cache.c
    src/browser/crypto_api.c
    src/browser/webcrypto.c
    src/browser/storage_api.c
    src/browser/css_api.c
    src/browser/css_style_decl.c
    src/browser/dom_token_list.c
    src/browser/url_classes.c
    src/browser/event_path.c
    src/browser/traversal.c
    src/browser/encoding.c
    src/browser/character_data.c
    src/browser/document_api.c
    src/browser/node_namespaces.c
    src/xml_parse.c
    src/browser/computed_style.c
    src/browser/service_worker_api.c
    src/browser/geolocation_api.c
    src/browser/console_api.c
    src/browser/dom_api.c
    src/browser/image_api.c
    src/browser/layout_api.c
    src/browser/html_element_api.c
    src/browser/canvas2d.c
    src/browser/event_api.c
    src/browser/shadow_dom_api.c
    src/browser/misc_api.c
    src/browser/media_source_api.c
    src/media/media_buffer.c
    src/media/audio_out.c
    src/svg_render.c
    src/browser/url_api.c
    src/browser/platform_api.c
    src/browser/icu_api.c
    src/browser/realm_api.c
    src/browser/live_list.c
    src/browser/dom_string_map.c
    src/browser/webgpu_api.c
    src/browser/frame_api.c
    src/browser/fetch_api.c
    src/browser/timer_api.c
    src/browser/range_api.c
    src/browser/idl_shape.c
    src/browser/worker_api.c
    src/browser/worker_thread.c
    src/browser/anim_api.c
    src/browser_api_impl.c
    src/html_dom.c
    src/preorder_compaction_array.c
    src/css_parser.c
    src/css_style.c
    src/frame_arena.c
    src/job_system.c
    src/cyber_env.c
    src/det_clock.c
    src/dom_store.c
    src/dom_range.c
    src/dom_parse.c
    src/dom_snapshot.c
    src/dom_wrap.c
    src/dom_query.c
    src/dom_fetch.c
    src/url_whatwg.c
    src/import_map.c
    src/css_props.c
    src/css_layout.c
    src/style_share.c
    src/css_counter_style.c
    src/css_anim.c
    src/display_list.c
    src/text_shaper.c
    src/glyph_atlas.c
    src/css_charset.c
    src/encoding_std.c
    src/css_tokenizer.c
    src/bidi.c
    src/font_loader.c
    src/font_instance.c
    src/font_registry.c
    src/image_cache.c
    src/avif_decode.c
    src/lockfree_hash_table.c
    src/url_analyzer.c
    src/cyber_profile.c
    src/cyber_sampler.c
    src/session_state.c
    src/page_engine.c
    src/svg_filter.c
    src/hyphen.c
    src/tls_client.c
    src/proc/net_policy.c
    src/http_download.c
    src/inflate_stream.c
    
    # Platform abstraction
    src/platform/platform.c
    src/platform/platform_http.c
)

# Platform-specific sources
if(BE_PLATFORM_MACOS OR BE_PLATFORM_LINUX)
    list(APPEND BE_SOURCES
        src/platform/platform_posix.c
    )
elseif(BE_PLATFORM_ANDROID)
    list(APPEND BE_SOURCES
        src/platform/platform_android.c
    )
elseif(BE_PLATFORM_WINDOWS)
    list(APPEND BE_SOURCES
        src/platform/platform_windows.c
        src/win32/win32_time.c          # clock_gettime, nanosleep: no winpthreads
    )
endif()

# Vulkan renderer backend (optional)
if(BE_BUILD_VULKAN)
    list(APPEND BE_SOURCES
        src/vulkan_renderer.c
        src/vulkan_font_stub.c
    )
endif()

# QuickJS sources
set(QUICKJS_SOURCES
    src/quickjs/quickjs.c
    src/quickjs/libregexp.c
    src/quickjs/libunicode.c
    src/quickjs/cutils.c
    src/quickjs/dtoa.c
    src/quickjs/quickjs_gc_unified.c
    src/quickjs/gc_collector.c
    src/quickjs/gc_concurrent.c
    src/quickjs/gc_platform.c
    src/quickjs/job_pool.c
    src/quickjs/js_atom_cache.c
    src/quickjs/js_fast_dispatch.c
    src/quickjs/js_struct_index.c
    src/quickjs/quickjs_jit.c
    src/quickjs/quickjs_t2.c
)

# mbedtls sources (for TLS on macOS/Linux)
if(BE_PLATFORM_MACOS OR BE_PLATFORM_LINUX OR BE_PLATFORM_WINDOWS)
    file(GLOB MBEDTLS_SOURCES 
        src/mbedtls/library/*.c
        src/mbedtls/tf-psa-crypto/core/*.c
        src/mbedtls/tf-psa-crypto/drivers/builtin/src/*.c
    )
    list(FILTER MBEDTLS_SOURCES EXCLUDE REGEX "mbedtls_config\\.c$")
endif()

# =============================================================================
# Library target
# =============================================================================
set(BE_ALL_SOURCES ${BE_SOURCES} ${QUICKJS_SOURCES})
if(BE_PLATFORM_MACOS OR BE_PLATFORM_LINUX OR BE_PLATFORM_WINDOWS)
    list(APPEND BE_ALL_SOURCES ${MBEDTLS_SOURCES})
endif()

if(BE_BUILD_SHARED)
    add_library(cyberbrowser_lib SHARED ${BE_ALL_SOURCES})
else()
    add_library(cyberbrowser_lib STATIC ${BE_ALL_SOURCES})
endif()

# =============================================================================
# Include directories
# =============================================================================
target_include_directories(cyberbrowser_lib
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/quickjs
        ${CMAKE_CURRENT_SOURCE_DIR}/src/stb
        ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/plutosvg
        ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/plutovg/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mbedtls/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mbedtls
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mbedtls/tf-psa-crypto/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mbedtls/tf-psa-crypto
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mbedtls/tf-psa-crypto/core
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mbedtls/tf-psa-crypto/drivers/builtin/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src/mbedtls/tf-psa-crypto/drivers/builtin/src
)

if(BE_PLATFORM_WINDOWS)
    # The Win32 <pthread.h> (src/win32/pthread.h) for the library and all who
    # use it: no MinGW winpthreads in any executable.
    target_include_directories(cyberbrowser_lib BEFORE PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/win32>
    )
endif()

if(BE_BUILD_VULKAN)
    find_package(Vulkan REQUIRED)
    target_include_directories(cyberbrowser_lib PRIVATE ${Vulkan_INCLUDE_DIRS})
    target_link_libraries(cyberbrowser_lib PRIVATE ${Vulkan_LIBRARIES})
endif()

# =============================================================================
# Compile definitions
# =============================================================================
target_compile_definitions(cyberbrowser_lib PRIVATE
    CONFIG_VERSION=\"2024-02-14\"
    CONFIG_ALL_UNICODE
    _GNU_SOURCE
)

if(BE_PLATFORM_MACOS)
    target_compile_definitions(cyberbrowser_lib PRIVATE BE_PLATFORM_MACOS)
elseif(BE_PLATFORM_ANDROID)
    target_compile_definitions(cyberbrowser_lib PRIVATE BE_PLATFORM_ANDROID)
elseif(BE_PLATFORM_WINDOWS)
    target_compile_definitions(cyberbrowser_lib PRIVATE BE_PLATFORM_WINDOWS)
else()
    target_compile_definitions(cyberbrowser_lib PRIVATE BE_PLATFORM_LINUX)
endif()

# =============================================================================
# Compile options
# =============================================================================
set(CYBER_OPT "-O2" CACHE STRING "the library's optimization level (gcc/clang), e.g. -O2 or -O3")
if(NOT MSVC)
    target_compile_options(cyberbrowser_lib PRIVATE
        -Wall
        -Wextra
        ${CYBER_OPT}
        -g
    )
else()
    target_compile_options(cyberbrowser_lib PRIVATE
        /W4
        /O2
        /Zi
    )
endif()

# Profile-guided optimization (gcc): CYBER_PGO=gen builds the library to write profiles into
# CYBER_PGO_DIR (at a process's exit, or __gcov_dump: tab_main.c); CYBER_PGO=use builds with them.
set(CYBER_PGO "" CACHE STRING "profile-guided optimization: gen, use or empty")
set(CYBER_PGO_DIR "" CACHE PATH "where gen writes and use reads the profiles")
if(NOT MSVC AND CYBER_PGO STREQUAL "gen")
    target_compile_options(cyberbrowser_lib PRIVATE -fprofile-generate -fprofile-update=atomic "-fprofile-dir=${CYBER_PGO_DIR}")
    target_link_options(cyberbrowser_lib PUBLIC -fprofile-generate)
    target_compile_definitions(cyberbrowser_lib PRIVATE CYBER_PGO_GEN=1)
endif()
# CYBER_LTO=ON: link-time optimization of the library into the browser (inlining across its files)
option(CYBER_LTO "link-time optimization of cyberbrowser_lib" OFF)
if(NOT MSVC AND CYBER_LTO)
    target_compile_options(cyberbrowser_lib PRIVATE -flto=auto)
    target_link_options(cyberbrowser_lib PUBLIC -flto=auto)
    set(CMAKE_AR gcc-ar)
    set(CMAKE_C_ARCHIVE_CREATE "<CMAKE_AR> qcs <TARGET> <LINK_FLAGS> <OBJECTS>")
    set(CMAKE_C_ARCHIVE_FINISH "")
endif()
if(NOT MSVC AND CYBER_PGO STREQUAL "use")
    target_compile_options(cyberbrowser_lib PRIVATE -fprofile-use -fprofile-partial-training -fprofile-correction -Wno-missing-profile -Wno-coverage-mismatch "-fprofile-dir=${CYBER_PGO_DIR}")
endif()

# Disable some warnings for QuickJS
if(NOT MSVC)
    set_source_files_properties(${QUICKJS_SOURCES} PROPERTIES
        COMPILE_FLAGS "-Wno-sign-compare -Wno-unused-parameter -Wno-unused-variable -fno-tree-slp-vectorize"
    )
else()
    set_source_files_properties(${QUICKJS_SOURCES} PROPERTIES
        COMPILE_FLAGS "/wd4018 /wd4100 /wd4189"
    )
endif()

# Mbed TLS / PSA crypto are used from several threads (the script fetch pool,
# parallel range downloads), so they need their threading layer.
if(BE_PLATFORM_MACOS OR BE_PLATFORM_LINUX OR BE_PLATFORM_WINDOWS)
    target_compile_definitions(cyberbrowser_lib PUBLIC MBEDTLS_THREADING_C MBEDTLS_THREADING_PTHREAD)
endif()

# =============================================================================
# Image codecs (vendored under src/third_party)
#   libjpeg-turbo: SIMD JPEG decoding with DCT-domain downscaling.  Its build
#     system does not support add_subdirectory(), so it is built as an
#     ExternalProject; SIMD is used when NASM is installed (otherwise the
#     portable C code paths are compiled).
#   libwebp: decoder-only library through its own CMake project.
# =============================================================================
include(ExternalProject)
set(LJT_PREFIX ${CMAKE_BINARY_DIR}/libjpeg-turbo)
if(MSVC)
    set(LJT_LIB ${LJT_PREFIX}/lib/turbojpeg-static.lib)
else()
    set(LJT_LIB ${LJT_PREFIX}/lib/libturbojpeg.a)
endif()
set(LJT_CMAKE_ARGS
    -DCMAKE_INSTALL_PREFIX=${LJT_PREFIX}
    -DCMAKE_INSTALL_LIBDIR=lib
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DENABLE_SHARED=OFF
    -DENABLE_STATIC=ON
    -DWITH_TURBOJPEG=ON
    -DWITH_JAVA=OFF
    -DREQUIRE_SIMD=OFF
)
if(CMAKE_TOOLCHAIN_FILE)
    list(APPEND LJT_CMAKE_ARGS -DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE})
endif()
if(CMAKE_ASM_NASM_COMPILER)
    list(APPEND LJT_CMAKE_ARGS -DCMAKE_ASM_NASM_COMPILER=${CMAKE_ASM_NASM_COMPILER})
endif()
ExternalProject_Add(libjpeg_turbo_ext
    SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/libjpeg-turbo
    BINARY_DIR ${CMAKE_BINARY_DIR}/libjpeg-turbo-build
    CMAKE_ARGS ${LJT_CMAKE_ARGS}
    BUILD_COMMAND ${CMAKE_COMMAND} --build <BINARY_DIR> --config $<CONFIG>
    INSTALL_COMMAND ${CMAKE_COMMAND} --build <BINARY_DIR> --config $<CONFIG> --target install
    BUILD_BYPRODUCTS ${LJT_LIB}
)
add_library(turbojpeg_static STATIC IMPORTED GLOBAL)
set_target_properties(turbojpeg_static PROPERTIES IMPORTED_LOCATION ${LJT_LIB})
add_dependencies(cyberbrowser_lib libjpeg_turbo_ext)
target_include_directories(cyberbrowser_lib PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/libjpeg-turbo)

foreach(_opt WEBP_BUILD_ANIM_UTILS WEBP_BUILD_CWEBP WEBP_BUILD_DWEBP WEBP_BUILD_GIF2WEBP
        WEBP_BUILD_IMG2WEBP WEBP_BUILD_VWEBP WEBP_BUILD_WEBPINFO WEBP_BUILD_LIBWEBPMUX
        WEBP_BUILD_WEBPMUX WEBP_BUILD_EXTRAS WEBP_BUILD_WEBP_JS)
    set(${_opt} OFF CACHE BOOL "" FORCE)
endforeach()
add_subdirectory(src/third_party/libwebp EXCLUDE_FROM_ALL)
target_include_directories(cyberbrowser_lib PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/libwebp/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/libwebp)
# (animated WebP: the demuxer and the animation decoder, over the decoder library)
target_sources(cyberbrowser_lib PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/libwebp/src/demux/demux.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/libwebp/src/demux/anim_decode.c)

# =============================================================================
# Link libraries
# =============================================================================
target_link_libraries(cyberbrowser_lib
    PUBLIC
        Threads::Threads
        turbojpeg_static
        webpdecoder
)

# PlutoSVG + plutovg (MIT, C99): SVG parsing and rasterization (svg_render.c).
file(GLOB PLUTOVG_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/plutovg/source/*.c)
add_library(plutosvg_static STATIC
    ${PLUTOVG_SOURCES}
    ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/plutosvg/plutosvg.c)
target_include_directories(plutosvg_static PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/plutosvg>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/plutovg/include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/plutovg/source)
target_compile_definitions(plutosvg_static
    PUBLIC PLUTOVG_BUILD_STATIC PLUTOSVG_BUILD_STATIC
    PRIVATE PLUTOVG_BUILD PLUTOSVG_BUILD)
if(NOT MSVC)
    target_compile_options(plutosvg_static PRIVATE -O2 -w)
endif()
target_link_libraries(cyberbrowser_lib PUBLIC plutosvg_static)

# Brotli decoder (MIT, C99): WOFF2 web fonts (font_loader.c).
file(GLOB BROTLI_DEC_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/brotli/common/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/brotli/dec/*.c)
add_library(brotlidec_static STATIC ${BROTLI_DEC_SOURCES})
target_include_directories(brotlidec_static PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/third_party/brotli/include>)
if(NOT MSVC)
    target_compile_options(brotlidec_static PRIVATE -O2 -w)
endif()
target_link_libraries(cyberbrowser_lib PUBLIC brotlidec_static)

# ffmpeg (video demux + decode): the minimal static LGPL build made by
# tools/build_ffmpeg.sh.  Without it <video> plays nothing (media segments
# are not parsed, so nothing is ever buffered).
set(CYBER_FFMPEG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg/install"
    CACHE PATH "Install prefix of the static ffmpeg build")
if(EXISTS "${CYBER_FFMPEG_DIR}/lib/libavcodec.a")
    message(STATUS "ffmpeg: ${CYBER_FFMPEG_DIR}")
    target_include_directories(cyberbrowser_lib PRIVATE "${CYBER_FFMPEG_DIR}/include")
    target_compile_definitions(cyberbrowser_lib PRIVATE CYBER_HAVE_FFMPEG)
    target_link_libraries(cyberbrowser_lib PUBLIC
        "${CYBER_FFMPEG_DIR}/lib/libavformat.a"
        "${CYBER_FFMPEG_DIR}/lib/libavcodec.a"
        "${CYBER_FFMPEG_DIR}/lib/libswscale.a"
        "${CYBER_FFMPEG_DIR}/lib/libswresample.a"
        "${CYBER_FFMPEG_DIR}/lib/libavutil.a")
    # (AV1: an ffmpeg built with libdav1d (tools/build_ffmpeg.sh) needs it, static)
    if(EXISTS "${CYBER_FFMPEG_DIR}/lib/pkgconfig/libavcodec.pc")
        file(READ "${CYBER_FFMPEG_DIR}/lib/pkgconfig/libavcodec.pc" _cyber_avcodec_pc)
        if(_cyber_avcodec_pc MATCHES "dav1d")
            find_library(CYBER_DAV1D_LIB NAMES libdav1d.a dav1d)
            if(CYBER_DAV1D_LIB)
                message(STATUS "ffmpeg: AV1 through ${CYBER_DAV1D_LIB}")
                target_link_libraries(cyberbrowser_lib PUBLIC "${CYBER_DAV1D_LIB}")
            else()
                message(WARNING "ffmpeg was built with libdav1d, but libdav1d.a isn't found")
            endif()
        endif()
    endif()
    if(BE_PLATFORM_WINDOWS)
        target_link_libraries(cyberbrowser_lib PUBLIC bcrypt ole32 user32)
    endif()
    target_link_libraries(cyberbrowser_lib PUBLIC atomic)
else()
    message(STATUS "ffmpeg: not found (run tools/build_ffmpeg.sh); video decoding disabled")
endif()

if(NOT BE_PLATFORM_WINDOWS)
    target_link_libraries(cyberbrowser_lib PUBLIC m)
endif()

if(BE_PLATFORM_MACOS)
    # CoreFoundation for macOS-specific features
    find_library(COREFOUNDATION_LIBRARY CoreFoundation)
    target_link_libraries(cyberbrowser_lib PRIVATE ${COREFOUNDATION_LIBRARY})
elseif(BE_PLATFORM_WINDOWS)
    target_link_libraries(cyberbrowser_lib PRIVATE ws2_32 crypt32 shell32 bcrypt synchronization winmm)
    if(MSVC)
        # Static-link MSVC runtime for a portable executable
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
endif()

# =============================================================================
# The single-process harness, cb_harness.exe (start-page loader; defaults to
# Wikipedia, URL via argv[1] or CYBER_START_URL): the replays and tests run
# it.  cyberbrowser.exe is the browser (below).
# =============================================================================
add_executable(cb_harness
    src/cyberbrowser_main.c
)

target_include_directories(cb_harness
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/quickjs
        ${CMAKE_CURRENT_SOURCE_DIR}/src/stb
)

target_link_libraries(cb_harness
    PRIVATE
        cyberbrowser_lib
)

if(BE_PLATFORM_WINDOWS)
    target_include_directories(cb_harness BEFORE PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/win32
    )
    # Give the main executable the same generous C stack that the test
    # executables use.  YouTube's minified bundles can recurse deeply
    # through nested IIFEs during both parsing and execution; a 64 MiB
    # stack prevents C stack overflow in JS_Eval.
    if(MINGW)
        target_link_options(cb_harness PRIVATE "-Wl,--stack,67108864")
    endif()
endif()

# test262 runner (tests/t262): the engine alone, plus browser/intl.js
add_executable(cb_t262 tests/t262/t262_runner.c)
target_include_directories(cb_t262 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/quickjs)
target_link_libraries(cb_t262 PRIVATE cyberbrowser_lib)
if(MINGW)
    target_link_options(cb_t262 PRIVATE "-Wl,--stack,67108864")
endif()

# multi-thread JS stress test (tests/jsmt): runtimes on several threads at once
add_executable(cb_jsmt tests/jsmt/jsmt.c)
target_include_directories(cb_jsmt PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/quickjs)
target_link_libraries(cb_jsmt PRIVATE cyberbrowser_lib)
if(MINGW)
    target_link_options(cb_jsmt PRIVATE "-Wl,--stack,67108864")
endif()

# =============================================================================
# Flame graph viewer (Vulkan window showing flamegraph.png)
# =============================================================================
# Self-contained: compiles vulkan_renderer.c directly (independent of
# BE_BUILD_VULKAN) and links the system Vulkan loader + cyberbrowser_lib
# (for stb_image and the text-shaper symbols the renderer references).
if(BE_PLATFORM_WINDOWS)
    add_executable(flamegraph_viewer
        src/flamegraph_viewer.c
        src/vulkan_renderer.c
        src/vulkan_font_stub.c
        shaders/embedded_shaders.c
    )

    target_include_directories(flamegraph_viewer
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/src/quickjs
            ${CMAKE_CURRENT_SOURCE_DIR}/src/stb
            ${CMAKE_CURRENT_SOURCE_DIR}/shaders
    )

    # MinGW ships the Vulkan headers + import library; fall back to the
    # Vulkan SDK package layout when not on MinGW.
    find_package(Vulkan)
    if(Vulkan_FOUND)
        target_include_directories(flamegraph_viewer PRIVATE ${Vulkan_INCLUDE_DIRS})
        target_link_libraries(flamegraph_viewer PRIVATE ${Vulkan_LIBRARIES})
    else()
        target_link_libraries(flamegraph_viewer PRIVATE vulkan-1)
    endif()

    target_link_libraries(flamegraph_viewer
        PRIVATE
            cyberbrowser_lib
    )
endif()

# =============================================================================
# The multi-process browser (SANDBOX_DESIGN.md): cyberbrowser.exe, the
# coordinator, starts the UI and a process per tab, each as itself again
# (--type=ui, --type=tab, ...).
# =============================================================================
if(BE_PLATFORM_WINDOWS)
    # libchan and starting child processes: no engine, so the coordinator and
    # the UI link only this.
    add_library(cb_ipc STATIC
        src/ipc/chan.c
        src/ipc/chan_ring.c
        src/ipc/bigmsg.c
        src/ipc/big_core.c
        src/proc/spawn.c
    )
    target_include_directories(cb_ipc PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/ipc
        ${CMAKE_CURRENT_SOURCE_DIR}/src/proc
    )
    target_compile_options(cb_ipc PRIVATE -Wall -Wextra)

    add_executable(chan_bench src/proc/chan_bench.c)
    target_link_libraries(chan_bench PRIVATE cb_ipc)

    # The GPU process's shaders, compiled to SPIR-V and embedded (glslc, from MSYS2's
    # shaderc or the Vulkan SDK).
    find_program(GLSLC glslc REQUIRED)
    set(GPU_SHADER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src/proc/shaders)
    set(GPU_SHADER_OUT ${CMAKE_CURRENT_BINARY_DIR}/shaders)
    set(GPU_SHADER_INCS)
    foreach(s gpu.vert gpu.frag mask.frag fx.vert fx.frag vec.frag can.frag yuv.comp yuvb.comp)
        add_custom_command(
            OUTPUT ${GPU_SHADER_OUT}/${s}.inc
            COMMAND ${CMAKE_COMMAND} -E make_directory ${GPU_SHADER_OUT}
            COMMAND ${GLSLC} -O -mfmt=c -o ${GPU_SHADER_OUT}/${s}.inc ${GPU_SHADER_DIR}/${s}
            DEPENDS ${GPU_SHADER_DIR}/${s} ${GPU_SHADER_DIR}/common.glsl
            VERBATIM)
        list(APPEND GPU_SHADER_INCS ${GPU_SHADER_OUT}/${s}.inc)
    endforeach()
    # (the harness's screenshots: the same backend in its own process, page_gpu.c)
    target_sources(cb_harness PRIVATE src/proc/gpu_vk.c src/page_gpu.c ${GPU_SHADER_INCS})
    target_include_directories(cb_harness PRIVATE ${GPU_SHADER_OUT} ${CMAKE_CURRENT_SOURCE_DIR}/src/proc ${CMAKE_CURRENT_SOURCE_DIR}/src/ipc)
    target_link_libraries(cb_harness PRIVATE gdi32 user32)

    # cyberbrowser.exe: the whole browser, one executable (src/proc/cb_main.c).
    # With no --type it is the coordinator (coordinator.c: what a user opens);
    # it starts itself again as each of the other processes, each in its own
    # sandbox: --type=ui (windows and input), tab (the page engine, with no
    # network or files of its own), net (HTTP and TLS, no JS), store (the
    # storage service), loop (the loopback relay: connections to 127.0.0.1
    # and ::1 for the network process, which can't reach loopback from its
    # AppContainer), gpu (the verified decoder, then Vulkan, loaded at run
    # time from System32) or webgpu (a site's web-GPU process, section 5.7).
    # One image: the engine the tab and the network process both run, the C
    # runtime and the IPC library are in it once.
    # Its parts, each with its own includes.  Those with no engine:
    add_library(cbp_plain OBJECT src/proc/cb_main.c src/proc/coordinator.c src/proc/coord_core.c
                src/proc/coord_plan.c src/proc/sandbox.c src/proc/site.c src/proc/ui_main.c src/proc/ui_core.c
                src/proc/store_main.c src/proc/store_core.c src/proc/loop_main.c src/proc/loop_core.c)
    target_link_libraries(cbp_plain PRIVATE cb_ipc)
    target_compile_options(cbp_plain PRIVATE -Wall -Wextra)
    # The engine's: the tab and the network process (its policy core,
    # net_policy.c, is in the library: tls_client.c applies PNA with it).
    add_library(cbp_engine OBJECT src/proc/tab_main.c src/proc/gpu_client.c src/proc/mem_sites.c
                src/proc/net_main.c src/proc/loop_client.c src/proc/net_decode.c src/proc/net_cache.c)
    target_include_directories(cbp_engine PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/quickjs
    )
    target_include_directories(cbp_engine BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/win32)
    target_link_libraries(cbp_engine PRIVATE cyberbrowser_lib cb_ipc)
    # The GPU process's: no page engine, no CPU rasterizer.
    add_library(cbp_gpu OBJECT src/proc/gpu_main.c src/proc/gpu_decode.c src/proc/gpu_input.c src/proc/gpu_vk.c
                ${GPU_SHADER_INCS})
    target_include_directories(cbp_gpu PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/quickjs
        ${GPU_SHADER_OUT}
    )
    target_include_directories(cbp_gpu BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/win32)
    target_link_libraries(cbp_gpu PRIVATE cb_ipc)
    target_compile_options(cbp_gpu PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
    # The web-GPU process's: WebGL on ANGLE and WebGPU on wgpu-native, loaded
    # at run time from webgpu\ next to the executable.  tools/fetch_prebuilt.sh
    # fetches and checks them into third_party/prebuilt/files; the build
    # copies them there.
    set(PREBUILT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/prebuilt/files)
    add_library(cbp_webgpu OBJECT src/proc/webgpu_main.c src/proc/webgl_backend.c src/proc/webgl_gen.c
                src/proc/webgl_decode.c src/proc/webgpu_wgpu.c src/proc/webgpu_decode.c src/proc/gpu_blocklist.c)
    target_include_directories(cbp_webgpu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${PREBUILT_DIR})
    target_link_libraries(cbp_webgpu PRIVATE cb_ipc)
    target_compile_options(cbp_webgpu PRIVATE -Wall -Wextra -Wno-missing-field-initializers)

    add_executable(cyberbrowser WIN32 $<TARGET_OBJECTS:cbp_plain> $<TARGET_OBJECTS:cbp_engine>
                   $<TARGET_OBJECTS:cbp_gpu> $<TARGET_OBJECTS:cbp_webgpu>)
    if(MINGW)
        # The DLLs of windows and drawing (USER32, GDI32, WINMM) and USERENV,
        # delay-loaded: read in by the first call into them, in the processes
        # that make one (the UI, the GPU process, the coordinator).  The tab,
        # the network process, the storage service and the relay run with
        # win32k system calls disabled (sandbox.c), where those DLLs fail
        # their initialization (STATUS_DLL_INIT_FAILED, "the application was
        # unable to start correctly") when the executable imports them.
        # Their delay-load import libraries are made here from the toolchain's
        # import libraries (every name each one exports).
        find_program(CB_DLLTOOL NAMES dlltool x86_64-w64-mingw32-dlltool REQUIRED)
        set(CB_DELAY_DIR ${CMAKE_CURRENT_BINARY_DIR}/delayload)
        file(MAKE_DIRECTORY ${CB_DELAY_DIR})
        set(CB_DELAY_LIBS)
        foreach(d user32 gdi32 winmm userenv)
            find_library(CB_IMPLIB_${d} NAMES ${d} REQUIRED)
            if(NOT EXISTS ${CB_DELAY_DIR}/lib${d}_delay.a OR ${CB_IMPLIB_${d}} IS_NEWER_THAN ${CB_DELAY_DIR}/lib${d}_delay.a)
                execute_process(COMMAND ${CMAKE_NM} ${CB_IMPLIB_${d}} OUTPUT_VARIABLE syms RESULT_VARIABLE rc)
                string(REGEX MATCHALL "__imp_[A-Za-z0-9_]+" imps "${syms}")
                list(REMOVE_DUPLICATES imps)
                list(LENGTH imps nimps)
                if(NOT rc EQUAL 0 OR nimps LESS 10)
                    message(FATAL_ERROR "No exports read from ${CB_IMPLIB_${d}} for its delay-load library")
                endif()
                list(TRANSFORM imps REPLACE "^__imp_" "")
                string(REPLACE ";" "\n" body "${imps}")
                file(WRITE ${CB_DELAY_DIR}/${d}.def "LIBRARY ${d}.dll\nEXPORTS\n${body}\n")
                execute_process(COMMAND ${CB_DLLTOOL} --input-def ${CB_DELAY_DIR}/${d}.def
                                        --output-delaylib ${CB_DELAY_DIR}/lib${d}_delay.a RESULT_VARIABLE rc)
                if(NOT rc EQUAL 0)
                    message(FATAL_ERROR "dlltool could not make ${d}'s delay-load library")
                endif()
            endif()
            list(APPEND CB_DELAY_LIBS ${CB_DELAY_DIR}/lib${d}_delay.a)
        endforeach()
        # (before the toolchain's own user32 and the rest, which come last)
        target_link_libraries(cyberbrowser PRIVATE cyberbrowser_lib cb_ipc bcrypt ws2_32 ${CB_DELAY_LIBS} delayimp)
        # Sandboxed processes can't read DLLs outside System32 (the MinGW
        # runtime in C:\msys64 included), so it links everything else statically.
        target_link_options(cyberbrowser PRIVATE -static "-Wl,--stack,67108864" "-Wl,-Map=cyberbrowser.map"
            # (mem_sites.c: the C heap's live blocks by call stack, CYBER_MEM_SITES=1)
            "-Wl,--wrap=malloc,--wrap=free,--wrap=calloc,--wrap=realloc,--wrap=strdup,--wrap=_strdup")
        # Its manifest (src/proc/tab.manifest): the segment heap, which returns freed memory.
        find_program(CB_WINDRES NAMES windres x86_64-w64-mingw32-windres)
        if(CB_WINDRES)
            add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/tab_manifest.o
                COMMAND ${CB_WINDRES} -I ${CMAKE_CURRENT_SOURCE_DIR}/src/proc
                        ${CMAKE_CURRENT_SOURCE_DIR}/src/proc/tab.rc -O coff -o ${CMAKE_CURRENT_BINARY_DIR}/tab_manifest.o
                DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/proc/tab.rc ${CMAKE_CURRENT_SOURCE_DIR}/src/proc/tab.manifest)
            target_sources(cyberbrowser PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/tab_manifest.o)
        endif()
        # Shipped without its symbols; cyberbrowser.dbg beside it is the same
        # image with them (addr2line -e cyberbrowser.dbg, base 0x140000000).
        add_custom_command(TARGET cyberbrowser POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:cyberbrowser> $<TARGET_FILE_DIR:cyberbrowser>/cyberbrowser.dbg
            COMMAND ${CMAKE_STRIP} --strip-all $<TARGET_FILE:cyberbrowser>)
    else()
        target_link_libraries(cyberbrowser PRIVATE cyberbrowser_lib cb_ipc userenv bcrypt user32 gdi32 winmm ws2_32)
    endif()
    if(EXISTS ${PREBUILT_DIR}/wgpu_native.dll)
        foreach(f wgpu_native.dll libEGL.dll libGLESv2.dll libgcc_s_seh-1.dll libstdc++-6.dll libwinpthread-1.dll zlib1.dll)
            add_custom_command(TARGET cyberbrowser POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:cyberbrowser>/webgpu
                COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PREBUILT_DIR}/${f} $<TARGET_FILE_DIR:cyberbrowser>/webgpu/${f})
        endforeach()
    else()
        message(WARNING "No prebuilt web-GPU libraries: run tools/fetch_prebuilt.sh (WebGL and WebGPU stay unavailable)")
    endif()

    # Tests of the pure parts: sites, the storage rules, the coordinator's core
    # and plans, the relay's core, the GPU process's decoder and uploads, the
    # UI's reading of tabs, the network policy and decoder, the web-GPU
    # process's decoders.
    add_executable(proc_tests src/proc/proc_tests.c src/proc/coord_core.c src/proc/coord_plan.c src/proc/site.c
                   src/proc/store_core.c src/proc/loop_core.c src/proc/gpu_decode.c src/proc/gpu_input.c
                   src/proc/ui_core.c src/proc/net_policy.c src/proc/net_decode.c src/proc/webgl_decode.c
                   src/proc/webgpu_decode.c)
    target_link_libraries(proc_tests PRIVATE cb_ipc)
    target_compile_options(proc_tests PRIVATE -Wall -Wextra)

    # Its record decoders under random records (tests/webgpu/webgpu_fuzz.c),
    # unsandboxed, next to cyberbrowser.exe so it finds the same libraries.
    add_executable(cb_webgpu_fuzz tests/webgpu/webgpu_fuzz.c src/proc/webgl_backend.c src/proc/webgl_gen.c
                   src/proc/webgl_decode.c src/proc/webgpu_wgpu.c src/proc/webgpu_decode.c src/proc/gpu_blocklist.c)
    target_include_directories(cb_webgpu_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${PREBUILT_DIR})
    target_compile_options(cb_webgpu_fuzz PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
    target_link_options(cb_webgpu_fuzz PRIVATE -static)

    # A hostile tab for the escape tests (SANDBOX_DESIGN.md section 11.1): run
    # in a tab's sandbox, it tries to get out and reports what it reached.
    add_executable(cb_escape src/proc/escape_main.c src/proc/site.c)
    target_link_libraries(cb_escape PRIVATE cb_ipc ws2_32)
    target_include_directories(cb_escape PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(cb_escape PRIVATE -Wall -Wextra)

    if(MINGW)
        target_link_options(cb_escape PRIVATE -static)
    endif()
endif()

# =============================================================================
# Tests
# =============================================================================
if(BE_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# Static check that every store of a GC reference sets its dirty flag
# (CONCURRENT_GC.md, section 6).  Needs Python 3 and libclang:
#   cmake --build . --target gc_store_check
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_custom_target(gc_store_check
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/gc_store_check.py
                ${CMAKE_BINARY_DIR}/compile_commands.json
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking GC reference stores for dirty flags"
        VERBATIM)
endif()

# =============================================================================
# Installation
# =============================================================================
include(GNUInstallDirs)

# The static libraries cyberbrowser_lib links publicly go in its export set.
install(TARGETS cyberbrowser_lib plutosvg_static brotlidec_static
    EXPORT cyberbrowser-targets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

# Public headers (formerly include/, now alongside the sources in src/)
install(FILES
    src/browser_api_impl.h
    src/browser_api_impl_handle_helpers.h
    src/browser_api_impl_internal.h
    src/browser_api_impl_types.h
    src/css_layout.h
    src/css_parser.h
    src/cyber_profile.h
    src/display_list.h
    src/gc_handle_access.h
    src/gc_value_helpers.h
    src/html_dom.h
    src/html_media_extract.h
    src/http_download.h
    src/image_cache.h
    src/js_quickjs.h
    src/lockfree_hash_table.h
    src/platform.h
    src/preorder_compaction_array.h
    src/session_state.h
    src/text_shaper.h
    src/tls_client.h
    src/url_analyzer.h
    src/url_utils.h
    src/utf8_filename.h
    src/vulkan_font_stub.h
    src/win32_compat.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(EXPORT cyberbrowser-targets
    FILE cyberbrowser-targets.cmake
    NAMESPACE cyberbrowser::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cyberbrowser
)
