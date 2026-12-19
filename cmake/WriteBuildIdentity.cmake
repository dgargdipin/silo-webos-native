# Run for each build; configure_file preserves the output mtime when its
# contents are unchanged, even if the source worktree was inspected again.
set(stamp_version "0.0.0-dev")
set(stamp_commit "unknown")
set(stamp_dirty 1) # a source archive or unreadable status is not provably clean
set(stamp_git_stamped 0)
if(SILO_GIT AND EXISTS "${SILO_SOURCE_DIR}/.git")
  execute_process(COMMAND "${SILO_GIT}" rev-parse --verify HEAD
    WORKING_DIRECTORY "${SILO_SOURCE_DIR}" OUTPUT_VARIABLE sha
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE sha_status)
  string(LENGTH "${sha}" sha_length)
  if(sha_status EQUAL 0 AND sha MATCHES "^[0-9a-f]+$" AND
      (sha_length EQUAL 40 OR sha_length EQUAL 64))
    set(stamp_commit "${sha}")
    execute_process(COMMAND "${SILO_GIT}" status --porcelain=v1 --untracked-files=normal
      WORKING_DIRECTORY "${SILO_SOURCE_DIR}" OUTPUT_VARIABLE changes
      OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE changes_status)
    if(changes_status EQUAL 0 AND changes STREQUAL "")
      set(stamp_dirty 0)
    endif()
    execute_process(COMMAND "${SILO_GIT}" describe --tags --always --dirty
      WORKING_DIRECTORY "${SILO_SOURCE_DIR}" OUTPUT_VARIABLE description
      OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE description_status)
    if(description_status EQUAL 0 AND NOT description STREQUAL "")
      set(stamp_version "${description}")
      set(stamp_git_stamped 1)
    endif()
  endif()
endif()
# Git ref names allow some characters that need escaping in C++ literals.
string(REPLACE "\\" "\\\\" stamp_version "${stamp_version}")
string(REPLACE "\"" "\\\"" stamp_version "${stamp_version}")
configure_file("${CMAKE_CURRENT_LIST_DIR}/silo_build_identity.hpp.in"
               "${SILO_IDENTITY_HEADER}" @ONLY)
