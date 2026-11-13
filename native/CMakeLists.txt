cmake_minimum_required(VERSION 3.20)
project(panfs VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
  add_compile_options(/utf-8 /W3 /permissive- /EHsc)
  add_compile_definitions(UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
  # Static CRT: the helper ships as a single exe without a VC++ redistributable.
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# ---- portable core (also built and tested on Linux) ----
add_library(pancore STATIC
  src/core/types.cpp
  src/core/local_file.cpp
  src/core/vfs.cpp
  src/core/mem_backend.cpp
  src/rpc/jsonrpc.cpp)
find_package(Threads REQUIRED)
target_link_libraries(pancore PUBLIC Threads::Threads)

enable_testing()
add_executable(vfs_tests tests/vfs_tests.cpp)
target_link_libraries(vfs_tests PRIVATE pancore)
add_test(NAME vfs_tests COMMAND vfs_tests)
add_executable(rpc_tests tests/rpc_tests.cpp)
target_link_libraries(rpc_tests PRIVATE pancore)
add_test(NAME rpc_tests COMMAND rpc_tests)

# ---- Windows file system host ----
if(WIN32)
  # WinFsp SDK: taken from an installed WinFsp ("Developer" feature) or from
  # -DWINFSP_SDK=<dir containing inc/ and lib/>. See scripts/fetch-winfsp-sdk.ps1.
  if(NOT WINFSP_SDK)
    foreach(candidate "$ENV{ProgramFiles\(x86\)}/WinFsp" "$ENV{ProgramFiles}/WinFsp"
                      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/winfsp")
      if(EXISTS "${candidate}/inc/winfsp/winfsp.h")
        set(WINFSP_SDK "${candidate}")
        break()
      endif()
    endforeach()
  endif()
  if(NOT WINFSP_SDK OR NOT EXISTS "${WINFSP_SDK}/inc/winfsp/winfsp.h")
    message(FATAL_ERROR "WinFsp SDK not found. Run scripts/fetch-winfsp-sdk.ps1 or pass -DWINFSP_SDK=<dir>.")
  endif()
  message(STATUS "WinFsp SDK: ${WINFSP_SDK}")

  if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64" OR CMAKE_GENERATOR_PLATFORM STREQUAL "ARM64")
    set(WINFSP_ARCH a64)
  else()
    set(WINFSP_ARCH x64)
  endif()

  add_executable(panfs
    src/main.cpp
    src/smh/http.cpp
    src/smh/smh_backend.cpp
    src/winfsp/fs_host.cpp)
  target_include_directories(panfs PRIVATE "${WINFSP_SDK}/inc")
  target_link_libraries(panfs PRIVATE pancore
    "${WINFSP_SDK}/lib/winfsp-${WINFSP_ARCH}.lib" winhttp delayimp)
  # Delay-load so a missing WinFsp installation is reported instead of the
  # process failing to start (FspLoad locates the DLL through the registry).
  target_link_options(panfs PRIVATE "/DELAYLOAD:winfsp-${WINFSP_ARCH}.dll")
endif()
