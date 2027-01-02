cmake_minimum_required(VERSION 3.16)
project(silo-webos-native C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Cross build (cmake/webos-arm.toolchain.cmake): arm-webos-linux-gnueabi, ELF32.
# Host build (no toolchain file): native x86_64, for host-side tests only.
if(CMAKE_SYSROOT)
  add_compile_definitions(TARGET_WEBOS)
endif()

# Optional host sanitizers + planted-leak hook (cmake/sanitizers.cmake).
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/sanitizers.cmake)

# FreeType rasterizes real text for ui::TextEngine. Both profiles already ship
# it (libass resolves fonts through it): the host dev package, the device
# sysroot's freetype2 headers + libfreetype.so.
find_package(Freetype REQUIRED)
find_package(JPEG REQUIRED)
find_package(PNG REQUIRED)

# Version stamp: git describe (fallback for tarball/no-git trees).
# Runs at configure time only; tools/host-build.sh reconfigures every run,
# so the stamp stays fresh without a manual re-cmake.
find_package(Git QUIET)
if(GIT_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
  execute_process(
    COMMAND ${GIT_EXECUTABLE} describe --tags --always --dirty
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE SILO_VERSION
    RESULT_VARIABLE _silo_git_rc
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
  if(_silo_git_rc EQUAL 0 AND SILO_VERSION)
    set(SILO_GIT_STAMPED ON)
  endif()
endif()
if(NOT SILO_VERSION)
  set(SILO_VERSION "0.0.0-dev")
endif()
add_compile_definitions(SILO_VERSION="${SILO_VERSION}")
if(SILO_GIT_STAMPED)
  add_compile_definitions(SILO_GIT_STAMPED=1)
endif()

# Build identity for /diagnostics: the exact commit a report belongs to, and
# whether the tree it was built from was dirty (/diagnostics build{}).
set(SILO_COMMIT "unknown")
set(SILO_DIRTY 0)
if(GIT_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
  execute_process(
    COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE SILO_COMMIT
    RESULT_VARIABLE _silo_commit_rc
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
  if(NOT _silo_commit_rc EQUAL 0 OR NOT SILO_COMMIT)
    set(SILO_COMMIT "unknown")
  endif()
  execute_process(
    COMMAND ${GIT_EXECUTABLE} status --porcelain
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE _silo_status
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
  if(_silo_status)
    set(SILO_DIRTY 1)
  endif()
endif()
add_compile_definitions(SILO_COMMIT="${SILO_COMMIT}" SILO_DIRTY=${SILO_DIRTY})

add_executable(silo src/main.cpp src/player/packet_queue.cpp src/player/adaptive_transport.cpp src/player/load_payload.cpp src/player/io_handoff.cpp
  src/player/dv_fel_session.cpp third_party/felshvc/felshvc.c
  src/player/truehd_mat_packer.cpp src/player/earc_audio_webos.cpp
  src/player/pipeline_adapter.cpp src/ui/element.cpp src/ui/layout.cpp src/ui/focus.cpp src/ui/shell.cpp src/ui/paint.cpp src/ui/shell_paint.cpp src/ui/bitmap_font.cpp src/ui/sources_screen.cpp
  src/ui/text_entry.cpp src/ui/add_source_screen.cpp src/ui/search_screen.cpp src/ui/home_screen.cpp src/ui/detail_screen.cpp src/ui/version_picker.cpp src/ui/qr_code.cpp src/ui/ether_settings_screen.cpp
  src/platform/remote_input.cpp src/platform/crash_handler.cpp src/platform/diagnostics.cpp src/platform/frame_metrics.cpp src/platform/shell_runtime.cpp src/platform/software_frame.cpp
  src/platform/frame_png.cpp src/media/source_resolver.cpp src/media/library_store.cpp src/media/sources_model.cpp src/media/json_store.cpp src/media/redact.cpp src/media/state_directory.cpp src/media/state_worker.cpp src/platform/qa_launch.cpp src/ui/text_layout.cpp src/ui/text_engine.cpp src/player/chapter_navigation.cpp src/player/subtitle_controls.cpp src/ui/chapter_menu.cpp src/ui/subtitle_options.cpp src/ui/track_menu.cpp src/ui/player_hud.cpp src/ui/resume_prompt.cpp src/ui/recovery_sheet.cpp src/platform/application.cpp src/platform/platform_close.cpp src/ui/glyph_atlas.cpp src/ui/display_store.cpp src/ui/exit_confirm.cpp
  src/ether/contract.cpp src/ether/http_client.cpp src/ether/session.cpp src/ether/auth_flow.cpp src/ether/catalog.cpp src/ether/artwork.cpp
  src/ether/direct_play.cpp src/ether/direct_play_renewal.cpp)
target_include_directories(silo PRIVATE src third_party)
target_link_libraries(silo PRIVATE Freetype::Freetype)

# Hello frame (Task 5): Wayland/EGL surface + debug-server skeleton.
# Cross-only: sysroot EGL/GLES are link-only stubs (device provides
# real libs at runtime, R10); host builds keep the version-print demo.
if(CMAKE_SYSROOT)
  target_sources(silo PRIVATE src/platform/surface.cpp src/platform/debug_server.cpp
    src/platform/gles_shell.cpp src/platform/gles_text.cpp src/player/starfish_pipeline.cpp)
  find_library(SILO_PLAYERAPIS_LIBRARY NAMES playerAPIs REQUIRED)
  find_library(SILO_PF_LIBRARY NAMES pf-1.0 REQUIRED)
  find_library(SILO_HELPERS_LIBRARY NAMES helpers REQUIRED)
  target_link_libraries(silo PRIVATE ${SILO_PLAYERAPIS_LIBRARY} ${SILO_PF_LIBRARY} ${SILO_HELPERS_LIBRARY} luna-service2 dl)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(SILO_GLIB2 REQUIRED IMPORTED_TARGET glib-2.0)
  pkg_check_modules(SILO_GSTREAMER REQUIRED IMPORTED_TARGET gstreamer-1.0 gobject-2.0)
  target_link_libraries(silo PRIVATE PkgConfig::SILO_GLIB2 PkgConfig::SILO_GSTREAMER)
  target_link_libraries(silo PRIVATE EGL GLESv2 wayland-client wayland-egl wayland-webos-client)
  # TV firmware libstdc++ is older than the SDK's (GLIBCXX_3.4.32 missing
  # on device, measured Task 5); Kodi likewise ships no libstdc++ NEEDED.
  target_link_options(silo PRIVATE -static-libstdc++ -rdynamic)
  find_package(Threads REQUIRED)
  target_link_libraries(silo PRIVATE Threads::Threads)
else()
  # Host shell (silo --headless): debug API + headless runtime.
  target_sources(silo PRIVATE src/platform/debug_server.cpp src/platform/headless_shell.cpp)
  find_package(Threads REQUIRED)
  target_link_libraries(silo PRIVATE Threads::Threads)
endif()

# FFmpeg/libass static libs from tools/build-ffmpeg.sh (third_party/, not
# committed). Cross builds require both (FATAL_ERROR when missing, so the
# final link provably consumes them — main.cpp calls avformat_version() /
# ass_library_version()); host builds stay optional (warning only, demo
# just prints what is available) so plain host unit-test builds still work.
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
find_package(FFmpeg)
find_package(Libass)
if(FFmpeg_FOUND)
  target_link_libraries(silo PRIVATE FFmpeg::avformat)
  target_compile_definitions(silo PRIVATE SILO_HAVE_FFMPEG=1)
  target_sources(silo PRIVATE src/player/demuxer.cpp src/player/bitstream.cpp src/player/subtitle_decoder.cpp src/player/subtitle_compositor.cpp src/player/subtitle_service.cpp src/player/subtitle_sidecar.cpp src/player/audio_transcode.cpp src/media/player_session.cpp src/player/playback_core.cpp src/platform/playback_evidence.cpp src/player/media_io_worker.cpp)
  if(FFmpeg_HAVE_SWRESAMPLE)
    target_link_libraries(silo PRIVATE FFmpeg::swresample)
    target_compile_definitions(silo PRIVATE SILO_HAVE_SWRESAMPLE=1)
  endif()
elseif(CMAKE_CROSSCOMPILING OR CMAKE_SYSROOT)
  message(FATAL_ERROR "FFmpeg not found for cross build — run tools/build-ffmpeg.sh")
endif()
# libcurl range AVIO (M1 task 12): only with FFmpeg (demuxer) + curl.
find_package(CURL QUIET)
if(FFmpeg_FOUND AND CURL_FOUND)
  target_link_libraries(silo PRIVATE CURL::libcurl)
  target_compile_definitions(silo PRIVATE SILO_HAVE_LIBCURL=1)
  target_sources(silo PRIVATE src/player/range_avio.cpp)
  message(STATUS "silo: libcurl range AVIO enabled")
endif()
if(Libass_FOUND)
  target_link_libraries(silo PRIVATE Libass::libass)
  target_compile_definitions(silo PRIVATE SILO_HAVE_LIBASS=1)
elseif(CMAKE_CROSSCOMPILING OR CMAKE_SYSROOT)
  message(FATAL_ERROR "libass not found for cross build — run tools/build-ffmpeg.sh")
endif()

# Qualification profile: a build that claims media support must contain the
# media stack. Configure with -DSILO_QUALIFIED_BUILD=ON (tools/host-build.sh
# does this) so a silently degraded build cannot report a green suite.
option(SILO_QUALIFIED_BUILD "Require FFmpeg, curl and libass for a qualified build" ON)
if(SILO_QUALIFIED_BUILD)
  if(NOT FFmpeg_FOUND OR NOT CURL_FOUND OR NOT Libass_FOUND)
    message(FATAL_ERROR
      "qualified build requires FFmpeg + curl + libass (run tools/build-ffmpeg.sh); "
      "pass -DSILO_QUALIFIED_BUILD=OFF for a minimal inspection build")
  endif()
  add_compile_definitions(SILO_QUALIFIED_BUILD=1)
endif()

# Host-only unit tests (doctest, vendored single header). Skipped when
# cross-compiling for webOS; run via tools/host-build.sh (Docker).
if(NOT CMAKE_CROSSCOMPILING)
  enable_testing()
  find_package(Threads REQUIRED)
  add_executable(unit tests/unit/test_main.cpp tests/unit/test_smoke.cpp
    tests/unit/test_debugapi_gating.cpp tests/unit/test_player_queue.cpp
    tests/unit/test_load_payload.cpp tests/unit/test_ui_element.cpp tests/unit/test_ui_layout.cpp tests/unit/test_ui_focus.cpp tests/unit/test_shell_debug.cpp tests/unit/test_ui_paint.cpp tests/unit/test_shell_frame.cpp tests/unit/test_media_source.cpp tests/unit/test_library_store.cpp tests/unit/test_sources_model.cpp tests/unit/test_sources_screen.cpp tests/unit/test_redact.cpp tests/unit/test_state_directory.cpp tests/unit/test_state_worker.cpp tests/unit/test_json_store.cpp src/media/source_resolver.cpp src/media/library_store.cpp src/media/sources_model.cpp src/media/json_store.cpp src/media/redact.cpp src/media/state_directory.cpp src/media/state_worker.cpp src/ui/sources_screen.cpp
    src/ui/element.cpp src/ui/layout.cpp src/ui/focus.cpp src/ui/shell.cpp src/ui/paint.cpp src/ui/shell_paint.cpp src/ui/bitmap_font.cpp src/ui/text_engine.cpp src/ui/glyph_atlas.cpp src/ui/display_store.cpp tests/unit/test_glyph_atlas.cpp tests/unit/test_text_engine.cpp src/platform/software_frame.cpp src/platform/frame_png.cpp
    src/platform/remote_input.cpp src/platform/crash_handler.cpp tests/unit/test_crash_handler.cpp src/platform/diagnostics.cpp src/platform/frame_metrics.cpp tests/unit/test_diagnostics.cpp tests/unit/test_frame_metrics.cpp src/platform/shell_runtime.cpp src/platform/debug_server.cpp
    src/platform/application.cpp tests/unit/test_application.cpp tests/unit/test_playback_notice.cpp
    src/player/adaptive_transport.cpp src/player/packet_queue.cpp src/player/load_payload.cpp
    src/player/dv_fel_session.cpp third_party/felshvc/felshvc.c tests/unit/test_dv_fel.cpp
    src/player/truehd_mat_packer.cpp src/player/earc_audio_webos.cpp tests/unit/test_truehd_earc.cpp
    src/player/pipeline_adapter.cpp tests/unit/test_debug_commands.cpp src/platform/qa_launch.cpp tests/unit/test_qa_launch.cpp tests/unit/test_scripted_pipeline.cpp src/player/io_handoff.cpp tests/unit/test_io_handoff.cpp tests/unit/test_pipeline_contract.cpp src/ui/text_entry.cpp tests/unit/test_text_entry.cpp tests/unit/test_playback_capture.cpp src/ether/contract.cpp tests/unit/test_ether_contract.cpp src/ui/text_layout.cpp tests/unit/test_text_layout.cpp src/ether/http_client.cpp tests/unit/test_ether_http.cpp src/ether/session.cpp tests/unit/test_ether_session.cpp tests/unit/test_ether_headers_join.cpp src/ether/catalog.cpp src/ether/artwork.cpp tests/unit/test_ether_catalog.cpp src/ui/add_source_screen.cpp tests/unit/test_add_source_screen.cpp src/ui/search_screen.cpp tests/unit/test_search_screen.cpp src/ui/home_screen.cpp tests/unit/test_home_screen.cpp tests/unit/test_review_type.cpp src/ui/detail_screen.cpp tests/unit/test_detail_screen.cpp src/ui/version_picker.cpp tests/unit/test_version_picker.cpp src/ui/qr_code.cpp src/ui/ether_settings_screen.cpp tests/unit/test_ether_settings_screen.cpp src/ether/auth_flow.cpp tests/unit/test_qr_and_auth.cpp src/ether/playback.cpp tests/unit/test_ether_playback.cpp src/ether/direct_play.cpp tests/unit/test_ether_direct_play.cpp src/ether/direct_play_renewal.cpp tests/unit/test_direct_play_renewal.cpp tests/unit/test_ether_direct_play_service.cpp src/player/chapter_navigation.cpp tests/unit/test_chapter_navigation.cpp src/ui/chapter_menu.cpp tests/unit/test_chapter_menu.cpp src/ui/track_menu.cpp tests/unit/test_track_menu.cpp src/player/subtitle_controls.cpp src/ui/subtitle_options.cpp tests/unit/test_subtitle_options.cpp src/ui/player_hud.cpp tests/unit/test_player_hud.cpp src/ui/resume_prompt.cpp tests/unit/test_resume_prompt.cpp src/ui/recovery_sheet.cpp src/ui/exit_confirm.cpp tests/unit/test_platform_close.cpp src/platform/platform_close.cpp)
  if(FFmpeg_FOUND)
    target_sources(unit PRIVATE src/player/demuxer.cpp src/player/bitstream.cpp src/player/subtitle_decoder.cpp tests/unit/test_demuxer.cpp tests/unit/test_subtitle_decoder.cpp tests/unit/test_bitstream.cpp src/player/audio_transcode.cpp tests/unit/test_audio_transcode.cpp src/media/player_session.cpp tests/unit/test_player_session.cpp tests/unit/test_playback_core.cpp src/player/playback_core.cpp tests/unit/test_audio_selection.cpp src/platform/playback_evidence.cpp tests/unit/test_playback_evidence.cpp src/player/media_io_worker.cpp tests/unit/test_media_io_worker.cpp tests/unit/test_async_session.cpp
      src/player/subtitle_compositor.cpp src/player/subtitle_service.cpp src/player/subtitle_sidecar.cpp tests/unit/test_subtitle_compositor.cpp tests/unit/test_subtitle_service.cpp tests/unit/test_subtitle_sidecar.cpp tests/unit/test_subtitle_session.cpp tests/unit/test_application_e2e.cpp tests/unit/test_direct_play_playback.cpp)
    target_link_libraries(unit PRIVATE FFmpeg::avformat)
    target_compile_definitions(unit PRIVATE SILO_HAVE_FFMPEG=1)
    if(FFmpeg_HAVE_SWRESAMPLE)
      target_link_libraries(unit PRIVATE FFmpeg::swresample)
      target_compile_definitions(unit PRIVATE SILO_HAVE_SWRESAMPLE=1)
    endif()
    if(CURL_FOUND)
      target_sources(unit PRIVATE src/player/range_avio.cpp tests/unit/test_range_avio.cpp
        tests/unit/test_direct_play_live_renewal.cpp tests/unit/test_adaptive_transport.cpp)
      target_link_libraries(unit PRIVATE CURL::libcurl)
      target_compile_definitions(unit PRIVATE SILO_HAVE_LIBCURL=1)
    endif()
  endif()
  if(Libass_FOUND)
    target_link_libraries(unit PRIVATE Libass::libass)
    target_compile_definitions(unit PRIVATE SILO_HAVE_LIBASS=1)
  endif()
  target_link_libraries(unit PRIVATE Threads::Threads Freetype::Freetype)
  # tests/fixtures/DejaVuSans.ttf is the face ui::TextEngine is tested against.
  target_compile_definitions(unit PRIVATE SILO_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_include_directories(unit PRIVATE src third_party third_party/doctest)
  add_test(NAME unit COMMAND unit)

  # M2 golden driver (host-only): Home rects + three shell frames.
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_executable(silo_shell_golden tests/unit/shell_golden_driver.cpp
    src/ui/element.cpp src/ui/layout.cpp src/ui/focus.cpp src/ui/shell.cpp
    src/ui/paint.cpp src/ui/shell_paint.cpp src/ui/bitmap_font.cpp src/ui/text_engine.cpp src/ui/glyph_atlas.cpp src/ui/sources_screen.cpp
    src/ui/text_entry.cpp src/ui/add_source_screen.cpp src/ui/search_screen.cpp src/ui/home_screen.cpp src/ui/detail_screen.cpp src/ui/version_picker.cpp src/media/sources_model.cpp src/media/library_store.cpp src/media/source_resolver.cpp src/media/json_store.cpp src/media/redact.cpp
    src/platform/software_frame.cpp src/platform/frame_png.cpp
    src/platform/crash_handler.cpp src/platform/diagnostics.cpp src/platform/shell_runtime.cpp src/media/state_worker.cpp src/media/state_directory.cpp src/player/pipeline_adapter.cpp src/ui/text_layout.cpp
    src/ui/qr_code.cpp src/ui/ether_settings_screen.cpp src/ui/exit_confirm.cpp src/ui/display_store.cpp src/ether/contract.cpp src/ether/http_client.cpp src/ether/session.cpp src/ether/auth_flow.cpp src/ether/catalog.cpp src/ether/artwork.cpp src/ether/direct_play.cpp src/ether/direct_play_renewal.cpp)
  target_include_directories(silo_shell_golden PRIVATE src third_party tests/unit)
  target_link_libraries(silo_shell_golden PRIVATE Threads::Threads Freetype::Freetype)
  option(SILO_M2_MESA "Build the Mesa llvmpipe golden backend (host experiment)" OFF)
  if(SILO_M2_MESA AND NOT CMAKE_CROSSCOMPILING)
    find_library(EGL_LIBRARY NAMES EGL REQUIRED)
    find_library(GLESV2_LIBRARY NAMES GLESv2 REQUIRED)
    target_sources(silo PRIVATE src/platform/mesa_context.cpp src/platform/gles_shell.cpp src/platform/gles_text.cpp)
    set_source_files_properties(src/platform/headless_shell.cpp PROPERTIES COMPILE_DEFINITIONS SILO_HAVE_MESA=1)
    target_link_libraries(silo PRIVATE ${EGL_LIBRARY} ${GLESV2_LIBRARY})
    target_sources(silo_shell_golden PRIVATE src/platform/mesa_context.cpp src/platform/gles_shell.cpp src/platform/gles_text.cpp)
    target_link_libraries(silo_shell_golden PRIVATE ${EGL_LIBRARY} ${GLESV2_LIBRARY})
    target_compile_definitions(silo_shell_golden PRIVATE SILO_HAVE_MESA=1)
    add_test(NAME m2_shell_mesa COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/check_shell_goldens.py
      --driver $<TARGET_FILE:silo_shell_golden>
      --expected ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/m2
      --actual ${CMAKE_CURRENT_BINARY_DIR}/m2-mesa-actual
      --mesa)
    set_tests_properties(m2_shell_mesa PROPERTIES ENVIRONMENT
      "EGL_PLATFORM=surfaceless;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe")
    add_executable(silo_playback_golden tests/unit/playback_golden_driver.cpp
      src/platform/mesa_context.cpp src/platform/gles_shell.cpp src/platform/frame_png.cpp)
    target_include_directories(silo_playback_golden PRIVATE src third_party)
    target_link_libraries(silo_playback_golden PRIVATE ${EGL_LIBRARY} ${GLESV2_LIBRARY})
    target_compile_definitions(silo_playback_golden PRIVATE SILO_HAVE_MESA=1)
    add_test(NAME v1_playback_mesa COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/check_playback_goldens.py
      --driver $<TARGET_FILE:silo_playback_golden>
      --actual ${CMAKE_CURRENT_BINARY_DIR}/v1-playback-actual
      --mesa)
    set_tests_properties(v1_playback_mesa PROPERTIES ENVIRONMENT
      "EGL_PLATFORM=surfaceless;LIBGL_ALWAYS_SOFTWARE=1;GALLIUM_DRIVER=llvmpipe")
  endif()

  add_test(NAME m2_shell_qa COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tools/tv_assert_shell.py
    --binary $<TARGET_FILE:silo>
    --out ${CMAKE_CURRENT_BINARY_DIR}/m2-qa)

  # QA adversarial tests: opt-in only (-DSILO_QA_TESTS=ON). They are allowed
  # to fail by design (each failure is a finding), so they are never part of
  # the default gate.
  option(SILO_QA_TESTS "Build the adversarial QA test target (not part of ctest)" OFF)
  if(SILO_QA_TESTS AND FFmpeg_FOUND)
    file(GLOB SILO_QA_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/qa/*.cpp)
    add_executable(qa_tests tests/unit/test_main.cpp ${SILO_QA_SOURCES}
      src/player/packet_queue.cpp src/player/load_payload.cpp src/player/pipeline_adapter.cpp
      src/player/playback_core.cpp src/player/demuxer.cpp src/player/bitstream.cpp
      src/media/player_session.cpp src/media/source_resolver.cpp src/media/library_store.cpp
      src/media/sources_model.cpp src/media/json_store.cpp src/media/redact.cpp
      src/media/state_directory.cpp src/ether/contract.cpp src/ether/http_client.cpp
      src/ether/session.cpp src/ether/auth_flow.cpp src/ui/element.cpp src/ui/layout.cpp src/ui/focus.cpp
      src/ui/bitmap_font.cpp src/ui/text_entry.cpp src/ui/text_layout.cpp src/ui/text_engine.cpp src/ui/glyph_atlas.cpp
      src/ui/sources_screen.cpp src/ui/add_source_screen.cpp src/platform/qa_launch.cpp)
    target_sources(qa_tests PRIVATE
      src/player/adaptive_transport.cpp src/player/subtitle_controls.cpp
      src/platform/crash_handler.cpp src/platform/diagnostics.cpp src/platform/frame_metrics.cpp src/platform/playback_evidence.cpp
      src/media/state_worker.cpp
      src/ui/detail_screen.cpp src/ui/version_picker.cpp src/ui/home_screen.cpp src/ui/search_screen.cpp
      src/ui/qr_code.cpp src/ui/ether_settings_screen.cpp src/ui/exit_confirm.cpp src/ui/recovery_sheet.cpp
      src/ui/subtitle_options.cpp src/ui/display_store.cpp src/ether/catalog.cpp src/ether/artwork.cpp)
    target_include_directories(qa_tests PRIVATE src third_party third_party/doctest
      ${CMAKE_CURRENT_SOURCE_DIR})
    # Static archives reference each other (avcodec needs swresample): group
    # them so link order cannot hide a symbol.
    target_link_libraries(qa_tests PRIVATE
      "-Wl,--start-group" FFmpeg::avformat FFmpeg::avcodec FFmpeg::avutil
      "-Wl,--end-group")
    if(FFmpeg_HAVE_SWRESAMPLE)
      target_link_libraries(qa_tests PRIVATE
        "-Wl,--start-group" FFmpeg::avformat FFmpeg::avcodec FFmpeg::avutil
        FFmpeg::swresample "-Wl,--end-group")
      target_compile_definitions(qa_tests PRIVATE SILO_HAVE_SWRESAMPLE=1)
    endif()
    target_compile_definitions(qa_tests PRIVATE SILO_HAVE_FFMPEG=1
      SILO_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    if(CURL_FOUND)
      target_sources(qa_tests PRIVATE src/player/range_avio.cpp src/ether/direct_play_renewal.cpp src/ether/direct_play.cpp)
      target_link_libraries(qa_tests PRIVATE CURL::libcurl)
      target_compile_definitions(qa_tests PRIVATE SILO_HAVE_LIBCURL=1)
    endif()
    find_package(Threads REQUIRED)
    target_link_libraries(qa_tests PRIVATE Threads::Threads Freetype::Freetype)
  endif()

  add_test(NAME m2_shell_goldens COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/check_shell_goldens.py
    --driver $<TARGET_FILE:silo_shell_golden>
    --expected ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/m2
    --actual ${CMAKE_CURRENT_BINARY_DIR}/m2-actual)
endif()


foreach(target silo unit silo_shell_golden qa_tests)
  if(TARGET ${target})
    target_link_libraries(${target} PRIVATE JPEG::JPEG PNG::PNG)
  endif()
endforeach()
