// Known-answer runner: hash_vectors_tests <fast|extra-blake|extra-groestl|extra-jh|extra-skein> <vector file>
// Vector line format: <expected hash hex> <input hex, or "x" for empty input>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "crypto/hash.h"

namespace {

using HashFunction = void (*)(const void*, size_t, char*);

HashFunction findHashFunction(const std::string& name) {
  if (name == "fast") return Crypto::cn_fast_hash;
  if (name == "extra-blake") return Crypto::hash_extra_blake;
  if (name == "extra-groestl") return Crypto::hash_extra_groestl;
  if (name == "extra-jh") return Crypto::hash_extra_jh;
  if (name == "extra-skein") return Crypto::hash_extra_skein;
  return nullptr;
}

std::vector<char> decodeHex(const std::string& hex) {
  std::vector<char> bytes;
  if (hex == "x") return bytes;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    unsigned value = 0;
    std::sscanf(hex.c_str() + i, "%2x", &value);
    bytes.push_back(static_cast<char>(value));
  }
  return bytes;
}

}  // namespace

int main(int argc, char* argv[]) {
  if (argc != 3) {
    std::cerr << "usage: hash_vectors_tests <function> <vector file>" << std::endl;
    return 2;
  }
  HashFunction hashFunction = findHashFunction(argv[1]);
  if (hashFunction == nullptr) {
    std::cerr << "unknown hash function " << argv[1] << std::endl;
    return 2;
  }
  std::ifstream vectors(argv[2]);
  if (!vectors) {
    std::cerr << "cannot open " << argv[2] << std::endl;
    return 2;
  }

  size_t total = 0;
  size_t mismatched = 0;
  std::string expectedHex, inputHex;
  while (vectors >> expectedHex >> inputHex) {
    ++total;
    std::vector<char> expected = decodeHex(expectedHex);
    std::vector<char> input = decodeHex(inputHex);
    std::vector<char> actual(expected.size());
    hashFunction(input.data(), input.size(), actual.data());
    if (actual != expected) ++mismatched;
  }
  std::cout << argv[1] << ": " << mismatched << " of " << total << " vectors mismatched" << std::endl;
  return (total == 0 || mismatched != 0) ? 1 : 0;
}
