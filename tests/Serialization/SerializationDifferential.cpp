#include <sys/resource.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "Common/MemoryInputStream.h"
#include "Common/StringTools.h"
#include "CryptoNote.h"
#include "CryptoNoteCore/CryptoNoteBasicImpl.h"
#include "CryptoNoteCore/CryptoNoteSerialization.h"
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/Currency.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "Logging/ConsoleLogger.h"
#include "Serialization/BinaryInputStreamSerializer.h"
#include "Common/VectorOutputStream.h"
#include "Serialization/KVBinaryInputStreamSerializer.h"
#include "Serialization/KVBinaryOutputStreamSerializer.h"
#include "Serialization/SerializationOverloads.h"

namespace {

using Bytes = std::vector<uint8_t>;
using CryptoNote::BinaryInputStreamSerializer;

constexpr uint64_t SPECIAL_ADDRESS_SPACE_LIMIT_BYTES = 6ULL << 30;
constexpr uint64_t BULK_ADDRESS_SPACE_LIMIT_BYTES = 256ULL << 20;
constexpr uint64_t BULK_DECLARED_LIMIT = 1ULL << 16;
constexpr uint64_t SPECIAL_DECLARED_MIN = 1ULL << 22;
constexpr uint64_t SPECIAL_DECLARED_MAX = 1ULL << 26;
constexpr size_t SPECIAL_CASE_COUNT = 200;

void setAddressSpaceLimit(uint64_t bytes) {
  rlimit limit{bytes, bytes};
  setrlimit(RLIMIT_AS, &limit);
}

struct Digest {
  uint64_t value = 1469598103934665603ULL;
  void add(const void* data, size_t size) {
    const uint8_t* raw = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) {
      value = (value ^ raw[i]) * 1099511628211ULL;
    }
  }
  void add(const std::string& text) { add(text.data(), text.size()); add("|", 1); }
  void add(uint64_t number) { add(&number, sizeof(number)); }
};

struct Record {
  Digest strict;
  Digest loose;
  std::string text;
};

void recordFailure(Record& record, const char* parser, const std::exception& e) {
  record.strict.add(std::string(parser) + ":" + e.what());
  record.loose.add(std::string(parser) + ":failed");
  record.text += std::string(parser) + " failed " + e.what() + "\n";
}

void recordSuccess(Record& record, const char* parser, uint64_t contentDigest) {
  record.strict.add(std::string(parser) + ":ok");
  record.loose.add(std::string(parser) + ":ok");
  record.strict.add(contentDigest);
  record.loose.add(contentDigest);
  record.text += std::string(parser) + " ok " + std::to_string(contentDigest) + "\n";
}

uint64_t digestOf(const Bytes& bytes) {
  Digest digest;
  digest.add(bytes.data(), bytes.size());
  return digest.value;
}

template <typename Parse>
void runParser(Record& record, const char* parser, const Bytes& input, Parse parse) {
  try {
    Common::MemoryInputStream stream(input.data(), input.size());
    BinaryInputStreamSerializer serializer(stream);
    Digest content;
    parse(serializer, content);
    content.add(static_cast<uint64_t>(stream.endOfStream()));
    recordSuccess(record, parser, content.value);
  } catch (const std::exception& e) {
    recordFailure(record, parser, e);
  }
}

template <typename Object>
void parseObject(Record& record, const char* parser, const Bytes& input) {
  runParser(record, parser, input, [](BinaryInputStreamSerializer& serializer, Digest& content) {
    Object object;
    CryptoNote::serialize(object, serializer);
    content.add(digestOf(CryptoNote::toBinaryArray(object)));
  });
}

void parseKeyValueStorage(Record& record, const Bytes& input) {
  try {
    Common::MemoryInputStream stream(input.data(), input.size());
    CryptoNote::KVBinaryInputStreamSerializer serializer(stream);
    Digest content;
    std::string name;
    uint32_t nonce = 0;
    std::vector<std::string> list;
    std::vector<uint32_t> numbers;
    serializer(name, "name");
    serializer(nonce, "nonce");
    serializer(list, "list");
    serializer(numbers, "numbers");
    content.add(name);
    content.add(nonce);
    for (const std::string& item : list) content.add(item);
    for (uint32_t number : numbers) content.add(number);
    recordSuccess(record, "kv", content.value);
  } catch (const std::exception& e) {
    recordFailure(record, "kv", e);
  }
}

void parseAll(Record& record, const Bytes& input) {
  parseObject<CryptoNote::Transaction>(record, "tx", input);
  parseObject<CryptoNote::Block>(record, "block", input);
  parseObject<CryptoNote::KeyInput>(record, "keyinput", input);
  parseKeyValueStorage(record, input);
  runParser(record, "string", input, [](BinaryInputStreamSerializer& s, Digest& content) {
    std::string value;
    s(value, "s");
    content.add(value);
  });
  runParser(record, "vec_u64", input, [](BinaryInputStreamSerializer& s, Digest& content) {
    std::vector<uint64_t> value;
    s(value, "v");
    for (uint64_t item : value) content.add(item);
  });
  runParser(record, "vec_string", input, [](BinaryInputStreamSerializer& s, Digest& content) {
    std::vector<std::string> value;
    s(value, "v");
    for (const std::string& item : value) content.add(item);
  });
  runParser(record, "map_u32_string", input, [](BinaryInputStreamSerializer& s, Digest& content) {
    std::unordered_map<uint32_t, std::string> value;
    s(value, "m");
    std::map<uint32_t, std::string> ordered(value.begin(), value.end());
    for (const auto& entry : ordered) {
      content.add(entry.first);
      content.add(entry.second);
    }
  });
}

void appendVarint(Bytes& out, uint64_t value) {
  while (value >= 0x80) {
    out.push_back(static_cast<uint8_t>(value | 0x80));
    value >>= 7;
  }
  out.push_back(static_cast<uint8_t>(value));
}

Bytes randomBytes(std::mt19937_64& rng, size_t size) {
  Bytes out(size);
  for (auto& byte : out) byte = static_cast<uint8_t>(rng());
  return out;
}

template <typename Pod>
void fillRandom(std::mt19937_64& rng, Pod& pod) {
  Bytes raw = randomBytes(rng, sizeof(Pod));
  std::memcpy(&pod, raw.data(), sizeof(Pod));
}

CryptoNote::Transaction randomTransaction(std::mt19937_64& rng) {
  CryptoNote::Transaction tx;
  tx.version = 1;
  tx.unlockTime = rng() % 3 == 0 ? rng() : 0;
  const size_t inputCount = rng() % 4;
  for (size_t i = 0; i < inputCount; ++i) {
    if (rng() % 3 == 0) {
      CryptoNote::MultisignatureInput input;
      input.amount = rng();
      input.signatureCount = rng() % 4;
      input.outputIndex = rng();
      input.term = rng();
      tx.inputs.push_back(input);
      tx.signatures.emplace_back(input.signatureCount);
    } else {
      CryptoNote::KeyInput input;
      input.amount = rng();
      input.outputIndexes.resize(rng() % 12);
      for (auto& index : input.outputIndexes) index = rng() % 100000;
      fillRandom(rng, input.keyImage);
      tx.inputs.push_back(input);
      tx.signatures.emplace_back(input.outputIndexes.size());
    }
    for (auto& signature : tx.signatures.back()) fillRandom(rng, signature);
  }
  const size_t outputCount = rng() % 4;
  for (size_t i = 0; i < outputCount; ++i) {
    CryptoNote::TransactionOutput output;
    output.amount = rng();
    CryptoNote::KeyOutput target;
    fillRandom(rng, target.key);
    output.target = target;
    tx.outputs.push_back(output);
  }
  tx.extra = randomBytes(rng, rng() % 40);
  return tx;
}

CryptoNote::Block randomBlock(std::mt19937_64& rng) {
  CryptoNote::Block block;
  block.majorVersion = 1 + rng() % 13;
  block.minorVersion = rng() % 3;
  block.nonce = rng();
  block.timestamp = rng();
  fillRandom(rng, block.previousBlockHash);
  block.baseTransaction = randomTransaction(rng);
  block.baseTransaction.inputs.clear();
  block.baseTransaction.signatures.clear();
  CryptoNote::BaseInput base;
  base.blockIndex = rng() % 100000;
  block.baseTransaction.inputs.push_back(base);
  block.baseTransaction.signatures.emplace_back();
  block.transactionHashes.resize(rng() % 5);
  for (auto& hash : block.transactionHashes) fillRandom(rng, hash);
  block.orderbookClearingPrice = rng();
  block.orderbookNumMatches = rng();
  block.orderbookDepthBidXfg = rng();
  block.orderbookDepthAskXfg = rng();
  block.hearthPoolRatio = rng();
  if (block.majorVersion >= 2) {
    CryptoNote::ParentBlock& parent = block.parentBlock;
    parent.majorVersion = 1;
    parent.minorVersion = 0;
    fillRandom(rng, parent.previousBlockHash);
    parent.transactionCount = 1 + rng() % 200;
    parent.baseTransactionBranch.resize(Crypto::tree_depth(parent.transactionCount));
    for (auto& hash : parent.baseTransactionBranch) fillRandom(rng, hash);
    parent.baseTransaction = randomTransaction(rng);
    parent.baseTransaction.extra.clear();
    CryptoNote::TransactionExtraMergeMiningTag tag;
    tag.depth = rng() % 6;
    fillRandom(rng, tag.merkleRoot);
    CryptoNote::appendMergeMiningTagToExtra(parent.baseTransaction.extra, tag);
    parent.blockchainBranch.resize(tag.depth);
    for (auto& hash : parent.blockchainBranch) fillRandom(rng, hash);
  }
  return block;
}

Bytes randomKeyValueStorage(std::mt19937_64& rng) {
  std::string name(rng() % 20, 'n');
  uint32_t nonce = rng();
  std::vector<std::string> list(rng() % 4);
  for (auto& item : list) item.assign(rng() % 30, 'x');
  std::vector<uint32_t> numbers(rng() % 6);
  for (auto& number : numbers) number = rng();
  Bytes serialized;
  Common::VectorOutputStream stream(serialized);
  CryptoNote::KVBinaryOutputStreamSerializer serializer;
  serializer(name, "name");
  serializer(nonce, "nonce");
  serializer(list, "list");
  serializer(numbers, "numbers");
  serializer.dump(stream);
  return serialized;
}

void loadHashVectorBlobs(const std::string& directory, std::vector<Bytes>& corpus) {
  for (const char* name : {"fast", "extra-blake", "extra-groestl", "extra-jh", "extra-skein", "slow", "tree"}) {
    std::ifstream file(directory + "/tests-" + name + ".txt");
    std::string line;
    while (std::getline(file, line)) {
      const size_t split = line.find(' ');
      if (split == std::string::npos || line.size() - split > 4096) continue;
      Bytes blob;
      if (Common::fromHex(line.substr(split + 1), blob)) corpus.push_back(blob);
    }
  }
}

void addGenesisBlobs(std::vector<Bytes>& corpus) {
  Logging::ConsoleLogger logger;
  for (bool testnet : {false, true}) {
    CryptoNote::Currency currency = CryptoNote::CurrencyBuilder(logger).testnet(testnet).currency();
    corpus.push_back(CryptoNote::toBinaryArray(currency.genesisBlock()));
    corpus.push_back(CryptoNote::toBinaryArray(currency.genesisBlock().baseTransaction));
  }
}

Bytes mutate(std::mt19937_64& rng, Bytes blob, uint64_t declaredLimit, uint64_t declaredMin) {
  if (blob.empty()) return randomBytes(rng, rng() % 16);
  switch (rng() % 8) {
    case 0: blob[rng() % blob.size()] ^= 1 << (rng() % 8); break;
    case 1: blob[rng() % blob.size()] = static_cast<uint8_t>(rng()); break;
    case 2: blob.resize(rng() % (blob.size() + 1)); break;
    case 3: {
      Bytes extra = randomBytes(rng, 1 + rng() % 8);
      blob.insert(blob.begin() + rng() % (blob.size() + 1), extra.begin(), extra.end());
      break;
    }
    case 4: {
      const size_t from = rng() % blob.size();
      blob.erase(blob.begin() + from, blob.begin() + from + rng() % (blob.size() - from + 1));
      break;
    }
    case 5: {
      const size_t from = rng() % blob.size();
      const size_t length = rng() % (blob.size() - from + 1);
      Bytes copy(blob.begin() + from, blob.begin() + from + length);
      blob.insert(blob.begin() + from, copy.begin(), copy.end());
      break;
    }
    case 6: {
      Bytes declared;
      appendVarint(declared, declaredMin + rng() % (declaredLimit - declaredMin));
      const size_t at = rng() % (blob.size() + 1);
      blob.erase(blob.begin() + at, blob.begin() + std::min(blob.size(), at + 1 + rng() % 3));
      blob.insert(blob.begin() + at, declared.begin(), declared.end());
      break;
    }
    default: {
      const size_t from = rng() % blob.size();
      const size_t length = std::min<size_t>(blob.size() - from, 1 + rng() % 2);
      for (size_t i = 0; i < length; ++i) blob[from + i] = 0xff;
      break;
    }
  }
  return blob;
}

}

int main(int argc, char** argv) {
  if (argc < 6) {
    std::cerr << "usage: serialization_differential <hash vector dir> <cases> <seed> <digest out> <text out or ->\n";
    return 2;
  }
  const std::string vectorDirectory = argv[1];
  const uint64_t caseCount = std::stoull(argv[2]);
  std::mt19937_64 rng(std::stoull(argv[3]));
  std::ofstream digestOut(argv[4]);
  std::ofstream textOut;
  const bool verbose = std::string(argv[5]) != "-";
  if (verbose) textOut.open(argv[5]);
  std::set<uint64_t> verboseIndices;
  if (argc > 6) {
    std::ifstream indexFile(argv[6]);
    uint64_t wanted;
    while (indexFile >> wanted) verboseIndices.insert(wanted);
  }

  setAddressSpaceLimit(SPECIAL_ADDRESS_SPACE_LIMIT_BYTES);

  std::vector<Bytes> corpus;
  loadHashVectorBlobs(vectorDirectory, corpus);
  const size_t hashVectorBlobs = corpus.size();
  addGenesisBlobs(corpus);
  for (int i = 0; i < 3000; ++i) corpus.push_back(CryptoNote::toBinaryArray(randomTransaction(rng)));
  for (int i = 0; i < 3000; ++i) corpus.push_back(CryptoNote::toBinaryArray(randomBlock(rng)));
  for (int i = 0; i < 2000; ++i) corpus.push_back(randomKeyValueStorage(rng));
  std::cerr << "corpus: " << hashVectorBlobs << " hash vector blobs, " << corpus.size() - hashVectorBlobs << " structured\n";

  std::map<std::string, uint64_t> outcomeCounts;
  for (uint64_t index = 0; index < caseCount; ++index) {
    const bool special = index < SPECIAL_CASE_COUNT;
    if (index == SPECIAL_CASE_COUNT) setAddressSpaceLimit(BULK_ADDRESS_SPACE_LIMIT_BYTES);
    Bytes blob = corpus[rng() % corpus.size()];
    const uint64_t rounds = 1 + rng() % 3;
    for (uint64_t round = 0; round < rounds; ++round) {
      blob = special ? mutate(rng, blob, SPECIAL_DECLARED_MAX, SPECIAL_DECLARED_MIN)
                     : mutate(rng, blob, BULK_DECLARED_LIMIT, 2);
    }
    if (rng() % 16 == 0) blob = randomBytes(rng, rng() % 200);

    Record record;
    parseAll(record, blob);
    char line[64];
    std::snprintf(line, sizeof(line), "%016llx %016llx\n",
                  static_cast<unsigned long long>(record.strict.value),
                  static_cast<unsigned long long>(record.loose.value));
    digestOut << line;
    const bool allocationFailure = record.text.find("alloc") != std::string::npos ||
                                   record.text.find("vector::") != std::string::npos ||
                                   record.text.find("basic_string") != std::string::npos ||
                                   record.text.find("length_error") != std::string::npos;
    if (verbose && (argc > 6 ? verboseIndices.count(index) > 0 : allocationFailure)) textOut << "case " << index << " size " << blob.size() << "\n" << record.text;
    std::istringstream lines(record.text);
    std::string text;
    while (std::getline(lines, text)) {
      const size_t first = text.find(' ');
      const size_t second = text.find(' ', first + 1);
      ++outcomeCounts[text.substr(0, second)];
    }
  }
  for (const auto& count : outcomeCounts) std::cout << count.first << " " << count.second << "\n";
  return 0;
}
