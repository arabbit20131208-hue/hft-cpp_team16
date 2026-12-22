# ─────────────────────────────────────────────────────────────────────────────
# AlgoArena — Team 16 HFT client (Phases 4-5): gateway + strategy processes
#
#   hft_bot    the Gateway process: owns the WebSocket (or --replay stdin/stdout),
#              starts and supervises `strategy`, talks to it over shared memory
#   strategy   the Strategy process: local book, signal, queue-aware quoting
#
# Shared headers from the repo root include/: spsc_ring.hpp, shm_ring.hpp.
# Dependencies via FetchContent: IXWebSocket, nlohmann/json.
#
# Build:  cmake -S hft/cpp_client -B build && cmake --build build -j
# Run:    hft/cpp_client/launch.sh            (live, see README.md)
#         ./build/hft_bot --replay < tape     (offline; starts ./build/strategy itself)
# ─────────────────────────────────────────────────────────────────────────────
cmake_minimum_required(VERSION 3.16)
project(algoarena_hft_client LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(HFT_USE_TLS "Build IXWebSocket with TLS support (needed for wss://)" OFF)
option(HFT_TSAN "Build everything with ThreadSanitizer (-fsanitize=thread)" OFF)
option(HFT_ASAN "Phase 6: build everything with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(HFT_NATIVE "Phase 5: tune our code for this CPU (-march=native / -mcpu=native)" ON)
option(HFT_LTO "Phase 5: link-time optimization (-flto) for our targets" ON)

if(HFT_TSAN)
  add_compile_options(-fsanitize=thread -g -O1)
  add_link_options(-fsanitize=thread)
endif()
if(HFT_ASAN)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g -O1)
  add_link_options(-fsanitize=address,undefined)
endif()

include(FetchContent)
FetchContent_Declare(
  nlohmann_json
  GIT_REPOSITORY https://github.com/nlohmann/json.git
  GIT_TAG        v3.11.3
  GIT_SHALLOW    TRUE
)
if(HFT_USE_TLS)
  if(APPLE)
    set(USE_SECURE_TRANSPORT ON CACHE BOOL "" FORCE)
  else()
    set(USE_OPEN_SSL ON CACHE BOOL "" FORCE)
  endif()
  set(USE_TLS ON CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(
  ixwebsocket
  GIT_REPOSITORY https://github.com/machinezone/IXWebSocket.git
  GIT_TAG        v11.4.5
  GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(nlohmann_json ixwebsocket)
find_package(Threads REQUIRED)

if(MSVC)
  set(HFT_WARNINGS /W4)
else()
  set(HFT_WARNINGS -Wall -Wextra)
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  # GCC 12/13 false positive: it attributes writes into a ring slot (buf_[i & mask])
  # to the neighbouring atomic counter and reports a 0-byte region.
  list(APPEND HFT_WARNINGS -Wno-stringop-overflow)
endif()

# ── Phase 5 build optimizations (our targets only; dependencies keep their flags) ──
include(CheckCXXCompilerFlag)
include(CheckIPOSupported)
set(HFT_NATIVE_FLAG "")
if(HFT_NATIVE AND NOT MSVC)
  check_cxx_compiler_flag(-march=native HFT_HAS_MARCH_NATIVE)
  check_cxx_compiler_flag(-mcpu=native HFT_HAS_MCPU_NATIVE)
  if(HFT_HAS_MARCH_NATIVE)
    set(HFT_NATIVE_FLAG -march=native)
  elseif(HFT_HAS_MCPU_NATIVE)  # Apple clang on arm64
    set(HFT_NATIVE_FLAG -mcpu=native)
  endif()
endif()
set(HFT_IPO_OK FALSE)
if(HFT_LTO AND NOT HFT_TSAN AND NOT HFT_ASAN)
  check_ipo_supported(RESULT HFT_IPO_OK OUTPUT _ipo_msg LANGUAGES CXX)
endif()
message(STATUS "HFT: native flag='${HFT_NATIVE_FLAG}' LTO=${HFT_IPO_OK}")

# -O3 + native tuning + LTO for one target.
function(hft_optimize target)
  if(NOT MSVC AND NOT HFT_TSAN AND NOT HFT_ASAN)
    target_compile_options(${target} PRIVATE $<$<CONFIG:Release>:-O3> ${HFT_NATIVE_FLAG})
  endif()
  if(HFT_IPO_OK)
    set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")  # LTO re-runs codegen at link: same GCC false positive
      target_link_options(${target} PRIVATE -Wno-stringop-overflow)
    endif()
  endif()
endfunction()

set(HFT_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/../../include)

# Phase 6: floating-point std::to_chars / std::from_chars for the order encoder
# (fast_codec.hpp). Older Apple libc++ lacks from_chars(double); fall back then.
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "-std=c++20")
check_cxx_source_compiles("#include <charconv>
int main() { char b[32]; auto r = std::to_chars(b, b + 32, 1.5, std::chars_format::general, 15); return r.ptr == b; }"
  HFT_HAS_FP_TO_CHARS)
check_cxx_source_compiles("#include <charconv>
int main() { double d = 0; const char s[] = \"1.5\"; auto r = std::from_chars(s, s + 3, d); return r.ptr == s; }"
  HFT_HAS_FP_FROM_CHARS)
unset(CMAKE_REQUIRED_FLAGS)
add_compile_definitions(HFT_HAS_FP_TO_CHARS=$<BOOL:${HFT_HAS_FP_TO_CHARS}> HFT_HAS_FP_FROM_CHARS=$<BOOL:${HFT_HAS_FP_FROM_CHARS}>)
message(STATUS "HFT: fp to_chars=${HFT_HAS_FP_TO_CHARS} from_chars=${HFT_HAS_FP_FROM_CHARS}")
# shm_open lives in librt on older glibc; harmless elsewhere.
find_library(RT_LIBRARY rt)
set(HFT_SHM_LIBS Threads::Threads)
if(RT_LIBRARY)
  list(APPEND HFT_SHM_LIBS ${RT_LIBRARY})
endif()

# ── the two processes ───────────────────────────────────────────────────────
add_executable(hft_bot src/gateway.cpp)
target_include_directories(hft_bot PRIVATE ${HFT_INCLUDES})
target_link_libraries(hft_bot PRIVATE ixwebsocket nlohmann_json::nlohmann_json ${HFT_SHM_LIBS})
target_compile_options(hft_bot PRIVATE ${HFT_WARNINGS})

add_executable(strategy src/strategy.cpp)
target_include_directories(strategy PRIVATE ${HFT_INCLUDES})
target_link_libraries(strategy PRIVATE ${HFT_SHM_LIBS})
target_compile_options(strategy PRIVATE ${HFT_WARNINGS})
add_dependencies(hft_bot strategy)  # the gateway starts ./strategy
hft_optimize(hft_bot)
hft_optimize(strategy)

# ── tests, benchmarks, tools ────────────────────────────────────────────────
add_executable(book_test tests/book_test.cpp)
target_include_directories(book_test PRIVATE ${HFT_INCLUDES})
target_link_libraries(book_test PRIVATE nlohmann_json::nlohmann_json)
target_compile_options(book_test PRIVATE ${HFT_WARNINGS} $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)

add_executable(shm_test tests/shm_test.cpp)
target_include_directories(shm_test PRIVATE ${HFT_INCLUDES})
target_link_libraries(shm_test PRIVATE ${HFT_SHM_LIBS})
target_compile_options(shm_test PRIVATE ${HFT_WARNINGS} $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)

add_executable(book_bench tests/book_bench.cpp)
target_include_directories(book_bench PRIVATE ${HFT_INCLUDES})
target_compile_options(book_bench PRIVATE ${HFT_WARNINGS})

add_executable(shm_ipc_bench tools/shm_ipc_bench.cpp)
target_include_directories(shm_ipc_bench PRIVATE ${HFT_INCLUDES})
target_link_libraries(shm_ipc_bench PRIVATE ${HFT_SHM_LIBS})
target_compile_options(shm_ipc_bench PRIVATE ${HFT_WARNINGS})

add_executable(tape_driver tools/tape_driver.cpp)
target_link_libraries(tape_driver PRIVATE Threads::Threads)
target_compile_options(tape_driver PRIVATE ${HFT_WARNINGS})

add_executable(decoder_test tests/decoder_test.cpp)
target_include_directories(decoder_test PRIVATE ${HFT_INCLUDES})
target_link_libraries(decoder_test PRIVATE nlohmann_json::nlohmann_json)
target_compile_options(decoder_test PRIVATE ${HFT_WARNINGS} $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
hft_optimize(decoder_test)

# The decode benchmark three ways, for the optimization log.
foreach(variant native portable noprefetch)
  add_executable(decode_bench_${variant} tools/decode_bench.cpp)
  target_include_directories(decode_bench_${variant} PRIVATE ${HFT_INCLUDES})
  target_link_libraries(decode_bench_${variant} PRIVATE nlohmann_json::nlohmann_json ${HFT_SHM_LIBS})
  target_compile_options(decode_bench_${variant} PRIVATE ${HFT_WARNINGS})
endforeach()
hft_optimize(decode_bench_native)
target_compile_definitions(decode_bench_native PRIVATE "HFT_BUILD_LABEL=\"-O3 native LTO\"")
target_compile_options(decode_bench_portable PRIVATE $<$<CONFIG:Release>:-O3>)
target_compile_definitions(decode_bench_portable PRIVATE "HFT_BUILD_LABEL=\"-O3 portable\"")
hft_optimize(decode_bench_noprefetch)
target_compile_definitions(decode_bench_noprefetch PRIVATE HFT_PREFETCH=0 "HFT_BUILD_LABEL=\"-O3 native LTO\"")

enable_testing()
add_test(NAME local_book COMMAND book_test)
add_test(NAME shm COMMAND shm_test)
add_test(NAME fast_decoder_matches_sax COMMAND decoder_test)

# Phase 5: AVX2 / NEON price->tick pass of LocalBook (include/simd_ticks.hpp).
add_executable(simd_test tests/simd_test.cpp)
target_include_directories(simd_test PRIVATE ${HFT_INCLUDES})
target_link_libraries(simd_test PRIVATE ${HFT_SHM_LIBS})
target_compile_options(simd_test PRIVATE ${HFT_WARNINGS} $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
hft_optimize(simd_test)
add_test(NAME simd_ticks_match_scalar COMMAND simd_test)

# Phase 7: market-making logic (skew, locate cap, markout toxicity, cross-venue cache).
add_executable(mm_test tests/mm_test.cpp)
target_include_directories(mm_test PRIVATE ${HFT_INCLUDES})
target_link_libraries(mm_test PRIVATE ${HFT_SHM_LIBS})
target_compile_options(mm_test PRIVATE ${HFT_WARNINGS} $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME mm_strategy COMMAND mm_test)
add_executable(simd_bench tools/simd_bench.cpp)
target_include_directories(simd_bench PRIVATE ${HFT_INCLUDES})
target_link_libraries(simd_bench PRIVATE nlohmann_json::nlohmann_json ${HFT_SHM_LIBS})
target_compile_options(simd_bench PRIVATE ${HFT_WARNINGS})
hft_optimize(simd_bench)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME replay_two_process
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/replay_test.py
                   $<TARGET_FILE:hft_bot>)
  add_test(NAME strategy_crash_recovery
           COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/resilience_test.py
                   $<TARGET_FILE:hft_bot>)
endif()
