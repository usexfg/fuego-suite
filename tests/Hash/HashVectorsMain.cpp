// Known-answer runner: hash_vectors_tests <fast|extra-blake|extra-groestl|extra-jh|extra-skein> <vector file>
// Vector line format: <expected hash hex> <input hex, or "x" for empty input>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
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

constexpr size_t HASH_SIZE = 32;

bool decodeHex(const std::string& hex, std::vector<char>& bytes) {
  bytes.clear();
  if (hex == "x") return true;
  if (hex.size() % 2 != 0) return false;
  for (size_t i = 0; i < hex.size(); i += 2) {
    if (!std::isxdigit(static_cast<unsigned char>(hex[i])) ||
        !std::isxdigit(static_cast<unsigned char>(hex[i + 1]))) {
      return false;
    }
    bytes.push_back(static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16)));
  }
  return true;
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
  size_t lineNumber = 0;
  std::string line;
  while (std::getline(vectors, line)) {
    ++lineNumber;
    std::istringstream row(line);
    std::string expectedHex, inputHex, extra;
    if (!(row >> expectedHex)) continue;
    if (!(row >> inputHex) || (row >> extra)) {
      std::cerr << argv[2] << ":" << lineNumber << ": row needs exactly <digest hex> <input hex>" << std::endl;
      return 2;
    }
    std::vector<char> expected, input;
    if (!decodeHex(expectedHex, expected) || expected.size() != HASH_SIZE) {
      std::cerr << argv[2] << ":" << lineNumber << ": expected digest must be " << HASH_SIZE << " bytes of hex" << std::endl;
      return 2;
    }
    if (!decodeHex(inputHex, input)) {
      std::cerr << argv[2] << ":" << lineNumber << ": input is not even-length hex or \"x\"" << std::endl;
      return 2;
    }
    ++total;
    std::vector<char> actual(HASH_SIZE);
    hashFunction(input.data(), input.size(), actual.data());
    if (actual != expected) ++mismatched;
  }
  std::cout << argv[1] << ": " << mismatched << " of " << total << " vectors mismatched" << std::endl;
  return (total == 0 || mismatched != 0) ? 1 : 0;
}
