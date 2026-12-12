# Optional sanitizers for host builds (tools/run-leak-gate.sh).
# SILO_SANITIZE=address,undefined adds -fsanitize=<value> plus
# -fno-sanitize-recover=all (first UB/leak aborts the test run).
# Host-only: silently ignored for cross (webOS) builds.
set(SILO_SANITIZE "" CACHE STRING "Comma list for -fsanitize, e.g. address,undefined (host only)")
if(SILO_SANITIZE AND NOT CMAKE_CROSSCOMPILING)
  add_compile_options(-fsanitize=${SILO_SANITIZE} -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${SILO_SANITIZE})
endif()

# Leak-gate negative proof: defines PLANTED_LEAK for host tests only
# when explicitly enabled; default builds/ctest never define it.
option(SILO_PLANTED_LEAK "Plant a leak in unit tests (leak-gate negative proof only)" OFF)
if(SILO_PLANTED_LEAK AND NOT CMAKE_CROSSCOMPILING)
  add_compile_definitions(PLANTED_LEAK)
endif()
