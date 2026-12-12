# webOS cross toolchain — Task 1 (M0), filled from tools/probe-sysroot.sh findings.
# Target (Lead ruling, NOT aarch64): arm-webos-linux-gnueabi, ELF32 softfp, /lib/ld-linux.so.3.
# SDK root overridable with -DWEBOS_SDK_ROOT=... or env WEBOS_SDK_ROOT.
if(NOT DEFINED WEBOS_SDK_ROOT)
  if(DEFINED ENV{WEBOS_SDK_ROOT})
    set(WEBOS_SDK_ROOT $ENV{WEBOS_SDK_ROOT})
  else()
    set(WEBOS_SDK_ROOT "$ENV{HOME}/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot")
  endif()
endif()
if(NOT EXISTS "${WEBOS_SDK_ROOT}/bin/arm-webos-linux-gnueabi-g++")
  message(FATAL_ERROR "webOS SDK not found at '${WEBOS_SDK_ROOT}' — see docs/kodi-reference.md SDK provenance (Task 1) and tools/probe-sysroot.sh")
endif()

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR armv7l)
set(CMAKE_SYSROOT "${WEBOS_SDK_ROOT}/arm-webos-linux-gnueabi/sysroot")
set(CMAKE_C_COMPILER "${WEBOS_SDK_ROOT}/bin/arm-webos-linux-gnueabi-gcc")
set(CMAKE_CXX_COMPILER "${WEBOS_SDK_ROOT}/bin/arm-webos-linux-gnueabi-g++")
set(CMAKE_FIND_ROOT_PATH "${CMAKE_SYSROOT}")
# Optional ccache (Task 5 Step 0): SILO_CCACHE=1 + ccache on PATH wires
# compiler launchers for cross builds; cache dir via CCACHE_DIR env.
if(DEFINED ENV{SILO_CCACHE} AND "$ENV{SILO_CCACHE}" STREQUAL "1")
  find_program(SILO_CCACHE_EXE ccache)
  if(SILO_CCACHE_EXE)
    set(CMAKE_C_COMPILER_LAUNCHER "${SILO_CCACHE_EXE}")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${SILO_CCACHE_EXE}")
  endif()
endif()
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# Upstream Buildroot file sets the same values from its own location; include for its flag defaults.
include("${WEBOS_SDK_ROOT}/share/buildroot/toolchainfile.cmake")
