# FFmpeg (static, from tools/build-ffmpeg.sh) — imported targets
# FFmpeg::avformat / FFmpeg::avcodec / FFmpeg::avutil.
# Cross builds use third_party/ffmpeg, host builds third_party/ffmpeg-host.
# Non-fatal when not built yet (FFmpeg_FOUND=OFF + warning) so host unit
# tests (tools/host-build.sh) do not depend on running the FFmpeg build.
if(CMAKE_CROSSCOMPILING OR CMAKE_SYSROOT)
  set(_siloffmpeg_suffix "")
else()
  set(_siloffmpeg_suffix "-host")
endif()
set(_siloffmpeg_prefix "${CMAKE_CURRENT_LIST_DIR}/../third_party/ffmpeg${_siloffmpeg_suffix}")

find_path(FFmpeg_INCLUDE_DIR NAMES libavformat/avformat.h
  PATHS "${_siloffmpeg_prefix}/include" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
find_library(FFmpeg_avformat_LIBRARY NAMES avformat
  PATHS "${_siloffmpeg_prefix}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
find_library(FFmpeg_avcodec_LIBRARY NAMES avcodec
  PATHS "${_siloffmpeg_prefix}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
find_library(FFmpeg_avutil_LIBRARY NAMES avutil
  PATHS "${_siloffmpeg_prefix}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
find_library(FFmpeg_swresample_LIBRARY NAMES swresample
  PATHS "${_siloffmpeg_prefix}/lib" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)

if(FFmpeg_INCLUDE_DIR AND FFmpeg_avformat_LIBRARY AND FFmpeg_avcodec_LIBRARY AND FFmpeg_avutil_LIBRARY)
  set(FFmpeg_FOUND TRUE)
  if(FFmpeg_swresample_LIBRARY AND NOT TARGET FFmpeg::swresample)
    add_library(FFmpeg::swresample STATIC IMPORTED)
    set_target_properties(FFmpeg::swresample PROPERTIES
      IMPORTED_LOCATION "${FFmpeg_swresample_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${FFmpeg_INCLUDE_DIR}")
    set(FFmpeg_HAVE_SWRESAMPLE TRUE)
  endif()
  find_package(Threads QUIET)
  if(NOT TARGET FFmpeg::avutil)
    add_library(FFmpeg::avutil STATIC IMPORTED)
    set_target_properties(FFmpeg::avutil PROPERTIES
      IMPORTED_LOCATION "${FFmpeg_avutil_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${FFmpeg_INCLUDE_DIR}"
      INTERFACE_LINK_LIBRARIES "m;atomic")
    if(TARGET Threads::Threads)
      target_link_libraries(FFmpeg::avutil INTERFACE Threads::Threads)
    endif()
  endif()
  if(NOT TARGET FFmpeg::avcodec)
    add_library(FFmpeg::avcodec STATIC IMPORTED)
    set_target_properties(FFmpeg::avcodec PROPERTIES
      IMPORTED_LOCATION "${FFmpeg_avcodec_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${FFmpeg_INCLUDE_DIR}"
      INTERFACE_LINK_LIBRARIES "FFmpeg::avutil")
  endif()
  if(NOT TARGET FFmpeg::avformat)
    add_library(FFmpeg::avformat STATIC IMPORTED)
    set_target_properties(FFmpeg::avformat PROPERTIES
      IMPORTED_LOCATION "${FFmpeg_avformat_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${FFmpeg_INCLUDE_DIR}"
      INTERFACE_LINK_LIBRARIES "FFmpeg::avcodec")
  endif()
else()
  set(FFmpeg_FOUND FALSE)
  if(_siloffmpeg_suffix)
    set(_siloffmpeg_hint " --host")
  else()
    set(_siloffmpeg_hint "")
  endif()
  message(WARNING "FFmpeg not built (${_siloffmpeg_prefix}) — run tools/build-ffmpeg.sh${_siloffmpeg_hint}")
endif()
unset(_siloffmpeg_suffix)
unset(_siloffmpeg_prefix)
unset(_siloffmpeg_hint)
