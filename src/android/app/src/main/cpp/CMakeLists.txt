cmake_minimum_required(VERSION 3.22.1)
project(minis_native CXX C)

add_library(pty_bridge SHARED pty_bridge.c)

# T283: NDK signal handler for native crashes (SIGSEGV/SIGABRT/...).
# Separate library so loadLibrary() can pull it in independently of
# pty_bridge — the crash handler must be installed before any other
# native lib has a chance to fault.
add_library(minis_crash_handler SHARED crash_handler.cpp)

# [T-android-text-segmenter] CppJieba JNI bridge for TextSegmenter's Chinese
# path. cppjieba is header-only (no static lib to build); this version vendors
# limonp inline, so a single include root (cppjieba/include) is all it needs.
# Headers are included as "cppjieba/<Name>.hpp", so we add the parent dir.
add_library(jieba_jni SHARED jieba_jni.cpp)
target_include_directories(jieba_jni PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/cppjieba/include
)

# [FEAT-261121-07] renameat2(RENAME_NOREPLACE) for the Trash's restore: a
# rename that never replaces. No dependencies.
add_library(minis_fsops SHARED fsops.c)

# Host Wayland server for the Linux display (see wayland/server.h). Speaks
# the Wayland wire protocol itself, so it needs no libwayland/libffi.
add_library(minis_wayland SHARED
    wayland/server.c
    wayland/comp.c
    wayland/output.c
    wayland/shm.c
    wayland/dmabuf.c
    wayland/pool.c
    wayland/xdg.c
    wayland/seat.c
    wayland/helper.c
    wayland/platform_android.c
    wayland/jni_bridge.c
    wayland/protocol/protocol.c
)
target_compile_options(minis_wayland PRIVATE -std=c11 -Wall -Wextra -Wno-unused-parameter -O2)

# Audio host for the sandbox's PipeWire (see audio/audio_host.h): plays the
# guest's sound with AAudio and streams the microphone back.
add_library(minis_audio SHARED
    audio/audio_host.c
    audio/audio_aaudio.c
    audio/audio_jni.c
)
target_compile_options(minis_audio PRIVATE -std=c11 -Wall -Wextra -Wno-unused-parameter -O2)

find_library(log-lib log)
find_library(android-lib android)
find_library(nativewindow-lib nativewindow)
target_link_libraries(pty_bridge ${log-lib})
target_link_libraries(minis_crash_handler ${log-lib})
target_link_libraries(jieba_jni ${log-lib})
target_link_libraries(minis_wayland ${log-lib} ${android-lib} ${nativewindow-lib} dl z)
target_link_libraries(minis_audio ${log-lib} aaudio dl)
