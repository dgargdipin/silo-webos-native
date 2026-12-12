cmake_minimum_required(VERSION 3.16)
project(silo-webos-native CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Cross build (cmake/webos-arm.toolchain.cmake): arm-webos-linux-gnueabi, ELF32.
# Host build (no toolchain file): native x86_64, for host-side tests only.
if(CMAKE_SYSROOT)
  add_compile_definitions(TARGET_WEBOS)
endif()

# TODO(Task 4+): hello Wayland/EGL surface target; FFmpeg/libass bundled static cross-builds.
