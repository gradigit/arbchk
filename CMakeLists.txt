cmake_minimum_required(VERSION 3.29)
project(arbitrage_checker VERSION 1.10.2 LANGUAGES C CXX)
# C++26 with reflection (P2996). GCC 16 is the only compiler that ships it, so
# it is the only supported compiler; build through toolchain/run.
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
  message(FATAL_ERROR "arb-check needs GCC 16 or newer for C++26 reflection "
                      "(found ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}). "
                      "Build inside the pinned container: toolchain/run cmake --preset release")
endif()
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# No C++ modules yet, so skip the per-file dependency scan.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
include(FetchContent)
include(CTest)
find_package(Threads REQUIRED)
# libcurl, OpenSSL, zlib, nghttp2 and the GCC runtime are linked statically, so
# the executable needs only the C library from the machine it runs on. The
# toolchain image builds a libcurl that carries nothing but HTTPS.
set(OPENSSL_USE_STATIC_LIBS TRUE)
set(ZLIB_USE_STATIC_LIBS ON)
find_package(ZLIB REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(CURL REQUIRED libcurl)
pkg_get_variable(ARB_CURL_LIBDIR libcurl libdir)
execute_process(COMMAND "${PKG_CONFIG_EXECUTABLE}" --variable=supported_protocols libcurl
                OUTPUT_VARIABLE ARB_CURL_PROTOCOLS OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT ARB_CURL_PROTOCOLS STREQUAL "HTTP HTTPS")
  message(FATAL_ERROR "Expected the toolchain image's HTTPS-only libcurl, found one with: ${ARB_CURL_PROTOCOLS}")
endif()
find_library(ARB_CURL_ARCHIVE NAMES libcurl.a PATHS "${ARB_CURL_LIBDIR}" NO_DEFAULT_PATH REQUIRED)
find_library(ARB_NGHTTP2_ARCHIVE NAMES libnghttp2.a REQUIRED)
find_library(ARB_ZSTD_ARCHIVE NAMES libzstd.a REQUIRED) # the image's OpenSSL is built with zstd
# CMake's OpenSSL module passes that dependency on by its bare name, which the linker answers
# with the shared library, ahead of the archive named below. Name the archive there too.
foreach(arb_openssl_target OpenSSL::SSL OpenSSL::Crypto)
  get_target_property(arb_openssl_needs ${arb_openssl_target} INTERFACE_LINK_LIBRARIES)
  if(arb_openssl_needs)
    list(TRANSFORM arb_openssl_needs REPLACE "^zstd$" "${ARB_ZSTD_ARCHIVE}")
    set_target_properties(${arb_openssl_target} PROPERTIES INTERFACE_LINK_LIBRARIES "${arb_openssl_needs}")
  endif()
endforeach()
add_library(arb_curl INTERFACE)
target_include_directories(arb_curl SYSTEM INTERFACE ${CURL_INCLUDE_DIRS})
target_compile_definitions(arb_curl INTERFACE CURL_STATICLIB)
target_link_libraries(arb_curl INTERFACE "${ARB_CURL_ARCHIVE}" "${ARB_NGHTTP2_ARCHIVE}"
  OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB "${ARB_ZSTD_ARCHIVE}")
# io_uring runs the shared server's socket loop. The image builds liburing as a static archive.
find_library(ARB_URING_ARCHIVE NAMES liburing.a PATHS "${ARB_CURL_LIBDIR}" NO_DEFAULT_PATH REQUIRED)
find_path(ARB_URING_INCLUDE NAMES liburing.h PATHS "${ARB_CURL_LIBDIR}/../include" NO_DEFAULT_PATH REQUIRED)
add_library(arb_uring INTERFACE)
target_include_directories(arb_uring SYSTEM INTERFACE "${ARB_URING_INCLUDE}")
target_link_libraries(arb_uring INTERFACE "${ARB_URING_ARCHIVE}")
add_link_options(-static-libstdc++ -static-libgcc -Wl,--as-needed -Wl,--gc-sections)
# Exact integers and rationals. Header-only; only these two Boost libraries are used.
set(ARB_BOOST_VERSION 1.93.0)
FetchContent_Declare(boost_multiprecision
  URL https://codeload.github.com/boostorg/multiprecision/tar.gz/refs/tags/boost-${ARB_BOOST_VERSION}
  URL_HASH SHA256=c8ac482c2376791d46a6109d0678aa91cb91f834e26f3198bc1b23aa6e77210b
  SOURCE_SUBDIR headers-only)
FetchContent_Declare(boost_config
  URL https://codeload.github.com/boostorg/config/tar.gz/refs/tags/boost-${ARB_BOOST_VERSION}
  URL_HASH SHA256=40de758f348a4e1e2623b68fcbbd37794b6c8add4f2f10664ce0c46633a34286
  SOURCE_SUBDIR headers-only)
FetchContent_MakeAvailable(boost_multiprecision boost_config)
# Exchange frames are read with simdjson's on-demand parser. It picks the
# widest instruction set at run time, so the executable stays portable.
FetchContent_Declare(simdjson
  URL https://codeload.github.com/simdjson/simdjson/tar.gz/refs/tags/v5.5.0
  URL_HASH SHA256=303efabe8349b54ff0cb01e2b90d95a5df818680aaa203961d71b0d99a4673ea
  SOURCE_SUBDIR headers-only)
FetchContent_MakeAvailable(simdjson)
add_library(arb_simdjson STATIC "${simdjson_SOURCE_DIR}/singleheader/simdjson.cpp")
target_include_directories(arb_simdjson SYSTEM PUBLIC "${simdjson_SOURCE_DIR}/singleheader")
target_compile_definitions(arb_simdjson PUBLIC SIMDJSON_EXCEPTIONS=0)
target_compile_options(arb_simdjson PRIVATE -w -O3)
# Glaze writes the agent results and their JSON Schemas from plain structs using
# C++26 reflection (P2996). Header-only; only native/src/brief.cpp includes it.
FetchContent_Declare(glaze
  URL https://codeload.github.com/stephenberry/glaze/tar.gz/refs/tags/v9.1.0
  URL_HASH SHA256=55f8a675397c505f9bee6c160e1c26b0085868f185d04d7a7727531fdbff4bd4
  SOURCE_SUBDIR headers-only)
FetchContent_MakeAvailable(glaze)
add_library(arb_glaze INTERFACE)
target_include_directories(arb_glaze SYSTEM INTERFACE "${glaze_SOURCE_DIR}/include")
add_library(arb_boost INTERFACE)
target_include_directories(arb_boost SYSTEM INTERFACE
  "${boost_multiprecision_SOURCE_DIR}/include" "${boost_config_SOURCE_DIR}/include")
find_package(nlohmann_json 3.12.0 EXACT QUIET)
if(NOT nlohmann_json_FOUND)
  set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
  set(JSON_Install OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(nlohmann_json URL https://codeload.github.com/nlohmann/json/tar.gz/refs/tags/v3.12.0
    URL_HASH SHA256=4b92eb0c06d10683f7447ce9406cb97cd4b453be18d7279320f7b2f025c10187
    SYSTEM) # third-party headers are not held to first-party warning levels
  FetchContent_MakeAvailable(nlohmann_json)
endif()
option(ARB_WARNINGS_AS_ERRORS "Treat first-party compiler warnings as errors" OFF)
function(arb_warnings target)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    return()
  endif()
  # Aggregate initialization with default member initializers is intentional
  # throughout the tree.
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
  # C++26 reflection (the agent results in brief.cpp) and contracts (what the
  # fixed-point book owes its callers). Contracts are enforced in every build:
  # a violated one prints where and stops the process.
  target_compile_options(${target} PRIVATE -freflection -fcontracts)
  if(ARB_WARNINGS_AS_ERRORS)
    target_compile_options(${target} PRIVATE -Werror)
  endif()
endfunction()
function(arb_test_warnings target)
  arb_warnings(${target})
  # GCC's heuristic flags a reference into a local container whenever another
  # argument is a temporary string. The test helpers use that pattern.
  target_compile_options(${target} PRIVATE -Wno-dangling-reference)
endfunction()
if(BUILD_TESTING)
  include(native/cmake/ixwebsocket.cmake)
endif()
set(ARB_MODULES transport book_side pricing conversion western asian korean global_a global_b global_c extra_a extra_b extra_c
  funding universe stream scanner display watch kraken_l2 coinbase_l2 quotes regional carry live live_pricing live_output tui_view
  evidence archive_parts transfer route_research capacity mixed_capacity size_closure account_limits fee_profile research_store desk_decision tui_catalog tui_chat tui_routes observe
  opportunity tui_opportunities tui_screener schema fee_defaults keys signing funding_basket options pnl portfolio
  wire wire_korea_ab wire_korea_cd wire_binance wire_okx_bybit wire_bitget_gate wire_kucoin_htx wire_mexc
  wire_cryptocom_bitfinex wire_bingx_xt wire_regionals wire_lbank_bitstamp wire_fast mcp brief uring_server daemon ws_client cli)
set(ARB_SOURCES ${ARB_MODULES})
list(TRANSFORM ARB_SOURCES PREPEND "native/src/")
list(TRANSFORM ARB_SOURCES APPEND ".cpp")
add_library(arbcore STATIC ${ARB_SOURCES} native/src/tui.cpp native/src/tui_canvas.cpp native/src/tui_dashboard.cpp native/src/tui_help.cpp
  native/src/tui_workspace.cpp native/src/tui_routes_capture.cpp native/src/spot_screen.cpp)
arb_warnings(arbcore)
target_compile_definitions(arbcore PUBLIC ARB_LOCAL_ONLY=1)
target_include_directories(arbcore PUBLIC native/include)
# stdc++exp holds the standard handler that reports a violated contract.
target_link_libraries(arbcore PUBLIC nlohmann_json::nlohmann_json arb_boost Threads::Threads stdc++exp
                      PRIVATE arb_curl arb_simdjson arb_glaze arb_uring)
# ccache does not know that #embed reads a file, so it would hand back the object
# built from the old licence texts. This one small file is compiled without it.
add_library(arb_notices OBJECT native/src/notices.cpp)
arb_warnings(arb_notices)
set_target_properties(arb_notices PROPERTIES C_COMPILER_LAUNCHER "" CXX_COMPILER_LAUNCHER "")
add_executable(arb-check native/src/main.cpp $<TARGET_OBJECTS:arb_notices>)
arb_warnings(arb-check)
target_compile_definitions(arb-check PRIVATE ARB_VERSION="${PROJECT_VERSION}")
target_link_libraries(arb-check PRIVATE arbcore)
set(ARB_BIN_DIR bin)
set(ARB_NOTICE_DIR share/arbchk)
if(SKBUILD)
  set(ARB_BIN_DIR "${SKBUILD_SCRIPTS_DIR}")
  set(ARB_NOTICE_DIR "${SKBUILD_DATA_DIR}/share/arbchk")
endif()
install(TARGETS arb-check RUNTIME DESTINATION "${ARB_BIN_DIR}" COMPONENT arbchk)
install(DIRECTORY skills/arbitrage-checker skills/public-market-research
        DESTINATION "${ARB_NOTICE_DIR}/skills" COMPONENT arbchk FILES_MATCHING PATTERN "*.md")
install(FILES LICENSE NOTICE third_party/NOTICES.txt
        DESTINATION "${ARB_NOTICE_DIR}" COMPONENT arbchk)
if(BUILD_TESTING)
  # Hang guards for the slow validators. Sanitizer builds set the scale to
  # keep the same margin without weakening Release and local runs.
  set(ARB_TEST_TIMEOUT_SCALE 1 CACHE STRING "Multiplier for slow validator timeouts (1-999)")
  if(NOT ARB_TEST_TIMEOUT_SCALE MATCHES "^[1-9][0-9]?[0-9]?$")
    message(WARNING "ARB_TEST_TIMEOUT_SCALE must be an integer from 1 to 999; using 1")
    set(ARB_TEST_TIMEOUT_SCALE 1 CACHE STRING "Multiplier for slow validator timeouts (1-999)" FORCE)
  endif()
  math(EXPR ARB_LIVE_SELECTION_TIMEOUT "30 * ${ARB_TEST_TIMEOUT_SCALE}")
  math(EXPR ARB_TUI_PTY_TIMEOUT "35 * ${ARB_TEST_TIMEOUT_SCALE}")
  set(ARB_TEST_SOURCES ${ARB_MODULES})
  list(TRANSFORM ARB_TEST_SOURCES PREPEND "native/tests/")
  list(TRANSFORM ARB_TEST_SOURCES APPEND "_test.cpp")
  add_executable(arb-tests native/tests/runner.cpp native/tests/live_queue_test.cpp native/tests/ladder_test.cpp
                 ${ARB_TEST_SOURCES})
  arb_test_warnings(arb-tests)
  target_link_libraries(arb-tests PRIVATE arbcore ixwebsocket ZLIB::ZLIB OpenSSL::SSL)
  foreach(module IN LISTS ARB_MODULES)
    add_test(NAME ${module} COMMAND arb-tests ${module})
  endforeach()
  # Docker's default seccomp profile refuses io_uring: `toolchain/run --io-uring` allows it,
  # and without that these two report themselves as skipped rather than passed. (ws_client
  # then runs its epoll pass only and says so.)
  set_tests_properties(uring_server daemon PROPERTIES
    SKIP_REGULAR_EXPRESSION "skipped: io_uring is not permitted")
  add_test(NAME live_queue COMMAND arb-tests live_queue)
  add_test(NAME ladder COMMAND arb-tests ladder)
  if(UNIX)
    # A violated contract must say which one and abort the process (status 134).
    # The shell reports the status because CTest fails any test that dies by a signal.
    add_test(NAME contracts-enforced
             COMMAND sh -c "\"$1\" contract_violation 2>&1; echo \"status=$?\"" sh "$<TARGET_FILE:arb-tests>")
    set_tests_properties(contracts-enforced PROPERTIES
      PASS_REGULAR_EXPRESSION "contract violation[^\n]*order\\(\\) != Order::unknown.*status=134")
  endif()
  if(UNIX)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME cli-live-selection COMMAND "${Python3_EXECUTABLE}"
             "${CMAKE_CURRENT_SOURCE_DIR}/native/validation/live_selection.py" --offline
             WORKING_DIRECTORY "$<TARGET_FILE_DIR:arb-check>")
    add_test(NAME cli-diagnostics COMMAND "${Python3_EXECUTABLE}"
             "${CMAKE_CURRENT_SOURCE_DIR}/native/validation/cli_diagnostics.py" --offline
             WORKING_DIRECTORY "$<TARGET_FILE_DIR:arb-check>")
    add_test(NAME live-verifier COMMAND "${Python3_EXECUTABLE}"
             "${CMAKE_CURRENT_SOURCE_DIR}/native/validation/live_events_test.py")
    add_test(NAME tui-pty-parser COMMAND "${Python3_EXECUTABLE}"
             "${CMAKE_CURRENT_SOURCE_DIR}/native/validation/tui_pty_test.py")
    set_tests_properties(cli-live-selection PROPERTIES TIMEOUT ${ARB_LIVE_SELECTION_TIMEOUT})
    add_executable(arb-tui-fixture native/tests/tui_fixture.cpp)
    arb_test_warnings(arb-tui-fixture)
    target_link_libraries(arb-tui-fixture PRIVATE arbcore)
    add_test(NAME tui-pty COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/native/validation/tui_pty.py" --offline
             WORKING_DIRECTORY "$<TARGET_FILE_DIR:arb-tui-fixture>")
    set_tests_properties(tui-pty PROPERTIES TIMEOUT ${ARB_TUI_PTY_TIMEOUT})
    add_test(NAME bench-gate COMMAND sh -c
             "\"$<TARGET_FILE:arb-bench>\" | \"${Python3_EXECUTABLE}\" \"${CMAKE_CURRENT_SOURCE_DIR}/native/validation/bench_gate.py\" --max-p50-us 50000")
    set_tests_properties(bench-gate PROPERTIES TIMEOUT 180)
  endif()
  add_executable(arb-bench native/tests/bench.cpp)
  arb_test_warnings(arb-bench)
  target_link_libraries(arb-bench PRIVATE arbcore)
  add_executable(arb-hotpath-bench native/tests/hotpath_bench.cpp)
  arb_test_warnings(arb-hotpath-bench)
  # It replaces operator new and delete with counting malloc/free wrappers.
  target_compile_options(arb-hotpath-bench PRIVATE -Wno-mismatched-new-delete)
  target_link_libraries(arb-hotpath-bench PRIVATE arbcore ZLIB::ZLIB)
  add_test(NAME hotpath-allocations COMMAND arb-hotpath-bench --check)
  add_executable(arb-live-pricing-bench EXCLUDE_FROM_ALL native/tests/live_pricing_bench.cpp)
  arb_test_warnings(arb-live-pricing-bench)
  target_link_libraries(arb-live-pricing-bench PRIVATE arbcore)
  add_test(NAME cli-help COMMAND arb-check --help)
  set_tests_properties(cli-help PROPERTIES PASS_REGULAR_EXPRESSION "scan ASSET .*arb-check COMMAND --help")
  add_test(NAME cli-help-all COMMAND arb-check help --all)
  set_tests_properties(cli-help-all PROPERTIES PASS_REGULAR_EXPRESSION
    "arb-check live ASSET.*arb-check tui \\[ASSET\\].*arb-check evidence summary FILE")
  # The licence, the NOTICE file and the third-party notices, in that order.
  add_test(NAME cli-notices COMMAND arb-check notices)
  set_tests_properties(cli-notices PROPERTIES PASS_REGULAR_EXPRESSION
    "Apache License.*Exact arithmetic uses the Boost.*Third-party notices for arb-check.*Glaze 9.*liburing 2")
  # The executable asks the machine it runs on for the C library and for nothing else. A
  # sanitized build also loads the sanitizer's runtime, so it is not asked.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_READELF AND NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize")
    add_test(NAME cli-dependencies COMMAND sh -c [==["$1" -d "$2" | grep -q NEEDED &&
      ! "$1" -d "$2" | grep NEEDED | grep -vE '\[(libc|libm|ld-linux-[a-z0-9-]+)\.so\.[0-9]+\]']==]
      sh "${CMAKE_READELF}" "$<TARGET_FILE:arb-check>")
  endif()
  add_test(NAME cli-coverage COMMAND arb-check coverage --json)
  add_test(NAME cli-clock-units COMMAND arb-check scan BTC --max-skew 1 --max-skew-ms 100)
  set_tests_properties(cli-clock-units PROPERTIES WILL_FAIL TRUE)
endif()
