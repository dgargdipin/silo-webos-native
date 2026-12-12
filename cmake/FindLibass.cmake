# libass (static, from tools/build-ffmpeg.sh) — imported target Libass::libass.
# Cross: fribidi/harfbuzz bundled static in third_party/deps, freetype/
# fontconfig shared from the webOS sysroot. Host: all deps from the system.
# Non-fatal when not built yet (Libass_FOUND=OFF + warning), like FindFFmpeg.
if(CMAKE_CROSSCOMPILING OR CMAKE_SYSROOT)
  set(_silo_suffix "")
  set(_silo_cross TRUE)
else()
  set(_silo_suffix "-host")
  set(_silo_cross FALSE)
endif()
set(_silo_prefix "${CMAKE_CURRENT_LIST_DIR}/../third_party/libass${_silo_suffix}")

find_path(Libass_INCLUDE_DIR NAMES ass/ass.h
  PATHS "${_silo_prefix}/include" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
find_library(Libass_LIBRARY NAMES ass
  PATHS "${_silo_prefix}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)

if(_silo_cross)
  set(_silo_deps_prefix "${CMAKE_CURRENT_LIST_DIR}/../third_party/deps")
  find_library(_libass_harfbuzz_LIBRARY NAMES harfbuzz
    PATHS "${_silo_deps_prefix}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
  find_library(_libass_fribidi_LIBRARY NAMES fribidi
    PATHS "${_silo_deps_prefix}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
  # CMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY (toolchain) restricts these to the sysroot.
  find_library(_libass_freetype_LIBRARY NAMES freetype)
  find_library(_libass_fontconfig_LIBRARY NAMES fontconfig)
else()
  find_library(_libass_harfbuzz_LIBRARY NAMES harfbuzz)
  find_library(_libass_fribidi_LIBRARY NAMES fribidi)
  find_library(_libass_freetype_LIBRARY NAMES freetype)
  find_library(_libass_fontconfig_LIBRARY NAMES fontconfig)
endif()

if(Libass_INCLUDE_DIR AND Libass_LIBRARY AND _libass_harfbuzz_LIBRARY
   AND _libass_fribidi_LIBRARY AND _libass_freetype_LIBRARY AND _libass_fontconfig_LIBRARY)
  set(Libass_FOUND TRUE)
  if(NOT TARGET Libass::libass)
    add_library(Libass::libass STATIC IMPORTED)
    set_target_properties(Libass::libass PROPERTIES
      IMPORTED_LOCATION "${Libass_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${Libass_INCLUDE_DIR}"
      INTERFACE_LINK_LIBRARIES "${_libass_harfbuzz_LIBRARY};${_libass_fribidi_LIBRARY};${_libass_fontconfig_LIBRARY};${_libass_freetype_LIBRARY};m")
  endif()
else()
  set(Libass_FOUND FALSE)
  if(_silo_suffix)
    set(_silo_hint " --host")
  else()
    set(_silo_hint "")
  endif()
  set(_silo_missing "")
  foreach(_silo_lib IN ITEMS Libass_LIBRARY _libass_harfbuzz_LIBRARY _libass_fribidi_LIBRARY _libass_freetype_LIBRARY _libass_fontconfig_LIBRARY)
    if(NOT ${_silo_lib})
      string(REPLACE "_LIBRARY" "" _silo_name "${_silo_lib}")
      string(REPLACE "_libass_" "" _silo_name "${_silo_name}")
      string(TOLOWER "${_silo_name}" _silo_name)
      string(APPEND _silo_missing " ${_silo_name}")
    endif()
  endforeach()
  message(WARNING "libass not built — missing:${_silo_missing} (${_silo_prefix}) — run tools/build-ffmpeg.sh${_silo_hint}")
  unset(_silo_missing)
  unset(_silo_lib)
  unset(_silo_name)
endif()
unset(_silo_suffix)
unset(_silo_cross)
unset(_silo_prefix)
unset(_silo_deps_prefix)
unset(_silo_hint)
