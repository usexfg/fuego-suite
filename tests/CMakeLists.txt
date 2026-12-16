# Empty file to appease CMake add_subdirectory

# Known-answer vectors for the CryptoNight finalizers and the fast hash.
# hash_extra_jh (src/crypto/jh.c) type-puns its bitslice state: GCC 13 at -O3
# miscompiles it unless -fno-strict-aliasing is in the C flags, and a wrong
# finalizer hash rejects roughly 1 in 4 valid blocks. These vectors run in the
# build's own flags, so dropping the flag fails extra-jh.
add_executable(hash_vectors_tests Hash/HashVectorsMain.cpp)
target_link_libraries(hash_vectors_tests PRIVATE Crypto Common)
foreach(hash_name fast extra-blake extra-groestl extra-jh extra-skein)
  add_test(NAME hash_vectors_${hash_name}
           COMMAND hash_vectors_tests ${hash_name} ${CMAKE_CURRENT_SOURCE_DIR}/Hash/tests-${hash_name}.txt)
endforeach()

# Windows has no __int128: consensus 128-bit math there runs on Common/Int128Emulated.h.
# Every operator and conversion must match the native types bit for bit, or a Windows
# node forks. Needs a compiler with __int128, so it runs on the Linux and macOS jobs.
if(NOT MSVC)
  add_executable(int128_differential_tests UnitTests/Int128DifferentialTest.cpp)
  target_include_directories(int128_differential_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
  add_test(NAME int128_differential_tests COMMAND int128_differential_tests)
  set_tests_properties(int128_differential_tests PROPERTIES TIMEOUT 600)
endif()

# getblocktemplate returns blockhashing_blob, the bytes the daemon hashes into the
# merge-mining commitment (get_block_hashing_blob). Real testnet core.
add_executable(getblocktemplate_blob_tests UnitTests/GetBlockTemplateHashingBlobTest.cpp)
target_include_directories(getblocktemplate_blob_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(getblocktemplate_blob_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES} gtest gtest_main)
add_test(NAME getblocktemplate_blob_tests COMMAND getblocktemplate_blob_tests)
set_tests_properties(getblocktemplate_blob_tests PROPERTIES TIMEOUT 600)

# get_network_summary (HTTP route and JSON-RPC method) composes the heat, amm, treasury and
# price groups; each equals the standalone endpoint's response. Real testnet core.
add_executable(network_summary_rpc_tests UnitTests/NetworkSummaryRpcTest.cpp)
target_include_directories(network_summary_rpc_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(network_summary_rpc_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES} gtest gtest_main)
add_test(NAME network_summary_rpc_tests COMMAND network_summary_rpc_tests)
set_tests_properties(network_summary_rpc_tests PROPERTIES TIMEOUT 600)

# Epoch state is the same on a running node, after rebuildCache, after a block cache
# load, and after popping the boundary block; no API can add swap fees to it.
add_executable(epoch_swap_fee_tests CoreTests/EpochSwapFeeStateTests.cpp)
target_include_directories(epoch_swap_fee_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(epoch_swap_fee_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES})
add_test(NAME epoch_swap_fee_tests COMMAND epoch_swap_fee_tests)
set_tests_properties(epoch_swap_fee_tests PROPERTIES TIMEOUT 600)

# A few declared bytes must not make a deserializer allocate the declared size.
# Each case runs in a forked child: the exception must stay "Failed to read" and
# the child's peak RSS growth must stay under 64 MiB.
add_executable(alloc_bound_tests Serialization/AllocationBoundTests.cpp)
target_include_directories(alloc_bound_tests PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(alloc_bound_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES})
add_test(NAME alloc_bound_tests COMMAND alloc_bound_tests)
set_tests_properties(alloc_bound_tests PROPERTIES TIMEOUT 600)

# Parses seeded structured, mutated and random blobs and prints one digest per blob.
# Built from the base commit and from the fix, the two digest files must be identical.
add_executable(serialization_differential Serialization/SerializationDifferential.cpp)
target_include_directories(serialization_differential PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(serialization_differential PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES})

# Below v11, blocks and the pool refuse every transaction type 1.10.x shipped for
# Heatwave (docs/plans/v10-refusal-set.md), and the first transaction of a block
# is balance-checked like the rest.
add_executable(heatwave_refusal_tests CoreTests/HeatwaveRefusalTests.cpp)
target_include_directories(heatwave_refusal_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(heatwave_refusal_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES})
add_test(NAME heatwave_refusal_tests COMMAND heatwave_refusal_tests)
set_tests_properties(heatwave_refusal_tests PROPERTIES TIMEOUT 600)
