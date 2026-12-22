set(UPNPC_BUILD_STATIC ON CACHE BOOL "Build static library")
set(UPNPC_BUILD_SHARED OFF CACHE BOOL "Build shared library")
set(UPNPC_BUILD_TESTS OFF CACHE BOOL "Build test executables")

add_subdirectory(miniupnpc)

if (DO_TESTS)
  add_subdirectory(gtest)
endif()

set_property(TARGET upnpc-static PROPERTY FOLDER "external")

if(MSVC)
  set_property(TARGET upnpc-static APPEND_STRING PROPERTY COMPILE_FLAGS " -wd4244 -wd4267")
elseif(NOT MSVC)
  set_property(TARGET upnpc-static APPEND_STRING PROPERTY COMPILE_FLAGS " -Wno-undef -Wno-unused-result -Wno-unused-value")
endif()

if(DO_TESTS)
  set_property(TARGET gtest gtest_main PROPERTY FOLDER "external")
endif()

# secp256k1 — required for ETH/BCH signing in SwapDaemon
option(USE_VENDORED_SECP256K1 "Build secp256k1 from external/" ON)
if(USE_VENDORED_SECP256K1)
  set(SECP256K1_BUILD_BENCHMARK           OFF CACHE BOOL "" FORCE)
  set(SECP256K1_BUILD_TESTS               OFF CACHE BOOL "" FORCE)
  set(SECP256K1_BUILD_EXHAUSTIVE_TESTS    OFF CACHE BOOL "" FORCE)
  set(SECP256K1_BUILD_CTIME_TESTS         OFF CACHE BOOL "" FORCE)
  set(SECP256K1_ENABLE_MODULE_RECOVERY    ON  CACHE BOOL "" FORCE)
  set(SECP256K1_ENABLE_MODULE_SCHNORRSIG  ON  CACHE BOOL "" FORCE)
  set(SECP256K1_ENABLE_MODULE_EXTRAKEYS   ON  CACHE BOOL "" FORCE)
  add_subdirectory(secp256k1)
else()
  find_library(SECP256K1_LIB secp256k1 REQUIRED)
  find_path(SECP256K1_INC secp256k1.h REQUIRED)
  add_library(secp256k1 STATIC IMPORTED GLOBAL)
  set_target_properties(secp256k1 PROPERTIES
    IMPORTED_LOCATION "${SECP256K1_LIB}"
    INTERFACE_INCLUDE_DIRECTORIES "${SECP256K1_INC}"
  )
endif()

# SLH-DSA (FIPS 205). Always built from the pinned copy, never from a system library.
add_library(slhdsa STATIC
  slhdsa-c/slh_dsa.c slhdsa-c/slh_shake.c slhdsa-c/sha3_api.c slhdsa-c/sha3_f1600.c)
target_include_directories(slhdsa PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/slhdsa-c)
target_compile_definitions(slhdsa PRIVATE
  sha3=slhdsa_sha3 sha3_init=slhdsa_sha3_init sha3_update=slhdsa_sha3_update sha3_final=slhdsa_sha3_final
  shake=slhdsa_shake shake_out=slhdsa_shake_out
  keccak_f1600=slhdsa_keccak_f1600 keccak_f1600_xor_bytes=slhdsa_keccak_f1600_xor_bytes
  keccak_f1600_extract_bytes=slhdsa_keccak_f1600_extract_bytes)
set_target_properties(slhdsa PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON FOLDER "external")
