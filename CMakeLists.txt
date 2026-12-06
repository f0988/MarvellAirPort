cmake_minimum_required(VERSION 3.16)
project(MarvellAirPortCore C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-Wall -Wextra -Werror -Wno-unused-parameter
                      -Wmissing-prototypes -Wstrict-prototypes)
endif()

# Portable driver core.  This is the only part of the project that can be
# built and executed without macOS: it has no IOKit dependency, and is fully
# exercised by the host tests below.  The kext target (src/kext/) is built
# only on macOS by tools/build-kext.sh.
add_library(mvcore STATIC
  src/core/mv_log.c
  src/core/mv_status.c
  src/core/mv_mem.c
  src/core/mv_pcie.c
  src/core/mv_bd.c
  src/core/mv_fw.c
  src/core/mv_mlan.c
  src/core/mv_scan.c
  src/core/mv_cmd.c
  src/core/mv_bringup.c
  src/core/mv_data.c
  src/core/mv_wpa.c
  src/core/mv_assoc.c
  src/core/mv_station.c
  src/core/mv_fwdl.c
  src/core/mv_dev.c
  src/core/mv_evt.c
  src/crypto/mv_aes.c
  src/crypto/mv_sha1.c
)

target_include_directories(mvcore PUBLIC include)
# The host build has libc: MV_HOST_TEST=1 selects the libc-backed memcpy and
# disables the freestanding replacements in src/core/mv_mem.c.
target_compile_definitions(mvcore PUBLIC MV_HOST_TEST=1)

enable_testing()

add_executable(mv_tests
  tests/test_main.c
  tests/test_types.c
  tests/test_hw.c
  tests/test_fw.c
  tests/test_fw_real.c
  tests/test_log.c
  tests/test_mlan.c
  tests/test_scan.c
  tests/test_bringup.c
  tests/test_data.c
  tests/test_wpa.c
  tests/test_cmd.c
  tests/test_assoc.c
  tests/test_station.c
  tests/test_fwdl.c
  tests/test_crypto.c
  tests/test_dev.c
  tests/test_evt.c
)
target_link_libraries(mv_tests PRIVATE mvcore)
target_compile_definitions(mv_tests PRIVATE MV_HOST_TEST=1)
target_compile_definitions(mvcore PUBLIC MV_HOST_TEST=1)

add_test(NAME mv_tests COMMAND mv_tests)

# Host utility: inspect a firmware image without a card (needs libc/stdio, so
# it is not part of the freestanding core).
add_executable(mv_fwinfo tools/fw_inspect.c)
target_link_libraries(mv_fwinfo PRIVATE mvcore)
