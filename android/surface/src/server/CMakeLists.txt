cmake_minimum_required(VERSION 3.22)
project(ioswine-surface C)

# NDK r28, API 34, arm64 only. Build with:
#   cmake -S src/server -B build/server \
#     -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
#     -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 \
#     -DCMAKE_BUILD_TYPE=Release
# See BUILD.md.

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Experimental EGL texture-upload path (server_egl.c). OFF by default:
# it is written but not compiled/tested on device; see server_egl.c.
option(IOSWINE_USE_EGL "Enable experimental EGL presentation path" OFF)
option(IOSWINE_AHB_SCANOUT "Accept a trusted Metal helper's AHardwareBuffers (API 29+)" OFF)
option(IOSWINE_SCANOUT_TWO_CREDITS "Accept negotiated two-credit IWC1 submissions (API 31+)" OFF)
option(IOSWINE_SCANOUT_TIMING "Tag full-scene buffers with the owning presenter's preferred FrameTimeline" OFF)
set(IOSWINE_TIMING_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../../../../tests/apps/MetalDrawableProbe/timing" CACHE PATH "Directory containing frame_marker.h")

# Guest wire codecs shared with libsystem_kernel; -iquote keeps its errno.h
# away from <errno.h>.
set(IOSWINE_LSK_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../../../../libsystem_kernel/src")

add_library(ioswine-surface SHARED
    server.c
    presenter_jni.c
    document_picker.c
    safari_bridge.c
    media_export_bridge.c
    sysinfo.c
    ../common/protocol.c
    ../common/touch_input.c
    ${IOSWINE_LSK_SRC}/export_share_bridge.c
    ${IOSWINE_LSK_SRC}/photos_bridge.c
)

if(IOSWINE_USE_EGL)
    target_sources(ioswine-surface PRIVATE server_egl.c)
    target_compile_definitions(ioswine-surface PRIVATE IOSWINE_USE_EGL=1)
endif()

if(IOSWINE_AHB_SCANOUT)
    target_sources(ioswine-surface PRIVATE scanout.c)
    target_compile_definitions(ioswine-surface PRIVATE IOSWINE_AHB_SCANOUT=1)
endif()

if(IOSWINE_SCANOUT_TWO_CREDITS)
    if(NOT IOSWINE_AHB_SCANOUT)
        message(FATAL_ERROR "IOSWINE_SCANOUT_TWO_CREDITS requires IOSWINE_AHB_SCANOUT")
    endif()
    target_compile_definitions(ioswine-surface PRIVATE IOSWINE_SCANOUT_TWO_CREDITS=1)
    target_link_libraries(ioswine-surface dl)
endif()

if(IOSWINE_SCANOUT_TIMING)
    if(NOT IOSWINE_AHB_SCANOUT)
        message(FATAL_ERROR "IOSWINE_SCANOUT_TIMING requires IOSWINE_AHB_SCANOUT")
    endif()
    target_sources(ioswine-surface PRIVATE scanout_timing.c)
    target_compile_definitions(ioswine-surface PRIVATE IOSWINE_SCANOUT_TIMING=1)
    target_include_directories(ioswine-surface PRIVATE "${IOSWINE_TIMING_INCLUDE}")
    target_link_libraries(ioswine-surface dl)
endif()

target_include_directories(ioswine-surface PRIVATE
    ../common
)

target_link_libraries(ioswine-surface
    android
    log
    EGL
    GLESv2
)

target_compile_definitions(ioswine-surface PRIVATE ESB_CODEC_ONLY=1 PHOTOS_WIRE_ONLY=1)
target_compile_options(ioswine-surface PRIVATE -Wall -Wextra -O2 -fvisibility=hidden -iquote "${IOSWINE_LSK_SRC}")
