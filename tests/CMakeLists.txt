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
