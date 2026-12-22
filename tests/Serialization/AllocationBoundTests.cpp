#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "Common/MemoryInputStream.h"
#include "P2p/LevinProtocol.h"
#include "System/ContextGroup.h"
#include "System/Dispatcher.h"
#include "System/Event.h"
#include "System/Ipv4Address.h"
#include "System/TcpConnection.h"
#include "System/TcpConnector.h"
#include "System/TcpListener.h"
#include "Common/VectorOutputStream.h"
#include "CryptoNoteCore/CryptoNoteSerialization.h"
#include "Serialization/BinaryInputStreamSerializer.h"
#include "Serialization/BinaryOutputStreamSerializer.h"
#include "Serialization/KVBinaryCommon.h"
#include "Serialization/KVBinaryInputStreamSerializer.h"
#include "Serialization/SerializationOverloads.h"
#include "CryptoNote.h"
#include "Rpc/CoreRpcServerCommandsDefinitions.h"
#include "Common/JsonValue.h"
#include "Serialization/SerializationTools.h"
#include <pthread.h>

namespace {

using Bytes = std::vector<uint8_t>;

constexpr long MAX_PEAK_GROWTH_KIB = 64 * 1024;
constexpr char SHORT_READ_MESSAGE[] = "Failed to read from IInputStream";

struct Outcome {
  std::string exceptionMessage;
  long peakGrowthKib;
};

long currentMaxRssKib() {
  rusage usage;
  getrusage(RUSAGE_SELF, &usage);
  return usage.ru_maxrss;
}

Outcome runIsolated(const std::function<void()>& parse) {
  int fds[2];
  if (pipe(fds) != 0) {
    throw std::runtime_error("pipe failed");
  }
  pid_t child = fork();
  if (child == 0) {
    close(fds[0]);
    const long before = currentMaxRssKib();
    std::string message = "no exception";
    try {
      parse();
    } catch (const std::exception& e) {
      message = e.what();
    }
    const long growth = currentMaxRssKib() - before;
    const std::string report = std::to_string(growth) + "\n" + message;
    ssize_t written = write(fds[1], report.data(), report.size());
    _exit(written == static_cast<ssize_t>(report.size()) ? 0 : 1);
  }
  close(fds[1]);
  std::string report;
  char buffer[512];
  ssize_t n;
  while ((n = read(fds[0], buffer, sizeof(buffer))) > 0) {
    report.append(buffer, n);
  }
  close(fds[0]);
  int status = 0;
  waitpid(child, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || report.empty()) {
    return {"child died", -1};
  }
  const size_t split = report.find('\n');
  return {report.substr(split + 1), std::stol(report.substr(0, split))};
}

void appendVarint(Bytes& out, uint64_t value) {
  while (value >= 0x80) {
    out.push_back(static_cast<uint8_t>(value | 0x80));
    value >>= 7;
  }
  out.push_back(static_cast<uint8_t>(value));
}

void appendKvVarint(Bytes& out, uint64_t value) {
  const uint64_t encoded = (value << 2) | CryptoNote::PORTABLE_RAW_SIZE_MARK_INT64;
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<uint8_t>(encoded >> (8 * i)));
  }
}

template <typename T>
void appendPod(Bytes& out, const T& value) {
  const uint8_t* raw = reinterpret_cast<const uint8_t*>(&value);
  out.insert(out.end(), raw, raw + sizeof(T));
}

template <typename Parse>
std::function<void()> overBinaryInput(const Bytes& input, Parse parse) {
  return [input, parse]() {
    Common::MemoryInputStream stream(input.data(), input.size());
    CryptoNote::BinaryInputStreamSerializer serializer(stream);
    parse(serializer);
  };
}

Bytes declaredCount(uint64_t count) {
  Bytes input;
  appendVarint(input, count);
  return input;
}

Bytes keyInputDeclaringOffsets(uint64_t offsetCount) {
  Bytes input;
  appendVarint(input, 1);
  appendVarint(input, offsetCount);
  return input;
}

Bytes portableStorageWithString(uint64_t declaredLength) {
  Bytes input;
  appendPod(input, CryptoNote::PORTABLE_STORAGE_SIGNATUREA);
  appendPod(input, CryptoNote::PORTABLE_STORAGE_SIGNATUREB);
  input.push_back(CryptoNote::PORTABLE_STORAGE_FORMAT_VER);
  appendKvVarint(input, 1);
  input.push_back(1);
  input.push_back('s');
  input.push_back(CryptoNote::BIN_KV_SERIALIZE_TYPE_STRING);
  appendKvVarint(input, declaredLength);
  input.push_back('x');
  return input;
}

Bytes transactionPrefixWithKeyInputOffsets(size_t offsetCount) {
  CryptoNote::Transaction tx;
  tx.version = 1;
  tx.unlockTime = 0;
  CryptoNote::KeyInput keyInput;
  keyInput.amount = 1;
  keyInput.outputIndexes.assign(offsetCount, 0);
  std::memset(&keyInput.keyImage, 0, sizeof(keyInput.keyImage));
  tx.inputs.push_back(keyInput);
  Bytes serialized;
  Common::VectorOutputStream stream(serialized);
  CryptoNote::BinaryOutputStreamSerializer serializer(stream);
  CryptoNote::serialize(static_cast<CryptoNote::TransactionPrefix&>(tx), serializer);
  return serialized;
}

Bytes transactionDeclaringInputs(uint64_t inputCount) {
  Bytes input;
  input.push_back(1);
  appendVarint(input, 0);
  appendVarint(input, inputCount);
  return input;
}

#pragma pack(push, 1)
struct LevinHeader {
  uint64_t signature;
  uint64_t payloadSize;
  bool haveToReturnData;
  uint32_t command;
  int32_t returnCode;
  uint32_t flags;
  uint32_t protocolVersion;
};
#pragma pack(pop)

void levinPeerDeclaringPacketThenClosing(uint64_t declaredPayloadSize, uint16_t port) {
  System::Dispatcher dispatcher;
  System::ContextGroup contexts(dispatcher);
  System::Event finished(dispatcher);
  std::string failure = "reader returned data";

  contexts.spawn([&] {
    try {
      System::TcpConnection connection = System::TcpListener(dispatcher, System::Ipv4Address("127.0.0.1"), port).accept();
      CryptoNote::LevinProtocol protocol(connection);
      CryptoNote::LevinProtocol::Command command;
      if (!protocol.readCommand(command)) {
        failure = "readCommand returned false";
      }
    } catch (const std::exception& e) {
      failure = e.what();
    }
    finished.set();
  });

  contexts.spawn([&] {
    try {
      dispatcher.yield();
      System::TcpConnection connection = System::TcpConnector(dispatcher).connect(System::Ipv4Address("127.0.0.1"), port);
      LevinHeader header = {0x0101010101012101ULL, declaredPayloadSize, true, 1, 0, 1, 1};
      connection.write(reinterpret_cast<const uint8_t*>(&header), sizeof(header));
      const uint8_t payloadStart[10] = {};
      connection.write(payloadStart, sizeof(payloadStart));
    } catch (const std::exception&) {
    }
  });

  finished.wait();
  contexts.interrupt();
  contexts.wait();
  throw std::runtime_error(failure);
}

constexpr size_t KV_NESTING_LIMIT = 32;
constexpr size_t SMALL_COROUTINE_STACK_BYTES = 4 * 1024 * 1024;
constexpr char NESTING_MESSAGE[] = "portable storage nesting is too deep";
constexpr char NO_EXCEPTION[] = "no exception";

Bytes portableStorageHeader() {
  Bytes input;
  appendPod(input, CryptoNote::PORTABLE_STORAGE_SIGNATUREA);
  appendPod(input, CryptoNote::PORTABLE_STORAGE_SIGNATUREB);
  input.push_back(CryptoNote::PORTABLE_STORAGE_FORMAT_VER);
  return input;
}

void appendKvByteVarint(Bytes& out, uint8_t value) {
  out.push_back(static_cast<uint8_t>(value << 2));
}

Bytes portableStorageWithNestedSections(size_t totalDepth) {
  Bytes input = portableStorageHeader();
  for (size_t level = 1; level < totalDepth; ++level) {
    appendKvByteVarint(input, 1);
    input.push_back(1);
    input.push_back('a');
    input.push_back(CryptoNote::BIN_KV_SERIALIZE_TYPE_OBJECT);
  }
  appendKvByteVarint(input, 0);
  return input;
}

Bytes portableStorageWithNestedArrays(size_t totalDepth) {
  Bytes input = portableStorageHeader();
  appendKvByteVarint(input, 1);
  input.push_back(1);
  input.push_back('a');
  input.push_back(CryptoNote::BIN_KV_SERIALIZE_FLAG_ARRAY | CryptoNote::BIN_KV_SERIALIZE_TYPE_ARRAY);
  for (size_t level = 2; level < totalDepth; ++level) {
    appendKvByteVarint(input, 1);
  }
  appendKvByteVarint(input, 0);
  return input;
}

struct StackRun {
  std::function<void()> work;
  std::string exceptionMessage = NO_EXCEPTION;
};

void* runOnThread(void* argument) {
  StackRun* run = static_cast<StackRun*>(argument);
  try {
    run->work();
  } catch (const std::exception& e) {
    run->exceptionMessage = e.what();
  }
  return nullptr;
}

void rethrowFromSmallStack(const std::function<void()>& work) {
  StackRun run{work};
  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setstacksize(&attributes, SMALL_COROUTINE_STACK_BYTES);
  pthread_t thread;
  pthread_create(&thread, &attributes, runOnThread, &run);
  pthread_join(thread, nullptr);
  if (run.exceptionMessage != NO_EXCEPTION) {
    throw std::runtime_error(run.exceptionMessage);
  }
}

std::function<void()> parsePortableStorageOnSmallStack(const Bytes& input) {
  return [input]() {
    rethrowFromSmallStack([&input]() {
      Common::MemoryInputStream stream(input.data(), input.size());
      CryptoNote::KVBinaryInputStreamSerializer serializer(stream);
    });
  };
}

struct DepthWalker {
  const Bytes& bytes;
  size_t position = 0;
  size_t deepest = 0;

  uint8_t next() { return bytes.at(position++); }

  uint64_t varint() {
    const uint8_t first = next();
    const size_t extra = (size_t[]){0, 1, 3, 7}[first & 3];
    uint64_t value = first;
    for (size_t i = 1; i <= extra; ++i) value |= static_cast<uint64_t>(next()) << (8 * i);
    return value >> 2;
  }

  void skipScalar(uint8_t type) {
    static const size_t widths[] = {0, 8, 4, 2, 1, 8, 4, 2, 1, 8, 0, 1};
    if (type == CryptoNote::BIN_KV_SERIALIZE_TYPE_STRING) position += varint();
    else position += widths[type];
  }

  void value(uint8_t type, size_t depth) {
    if (type == CryptoNote::BIN_KV_SERIALIZE_TYPE_OBJECT) section(depth + 1);
    else if (type == CryptoNote::BIN_KV_SERIALIZE_TYPE_ARRAY) array(type, depth + 1);
    else skipScalar(type);
  }

  void array(uint8_t itemType, size_t depth) {
    deepest = std::max(deepest, depth);
    for (uint64_t count = varint(); count > 0; --count) value(itemType, depth);
  }

  void section(size_t depth) {
    deepest = std::max(deepest, depth);
    for (uint64_t count = varint(); count > 0; --count) {
      position += next();
      uint8_t type = next();
      if (type & CryptoNote::BIN_KV_SERIALIZE_FLAG_ARRAY) array(type & ~CryptoNote::BIN_KV_SERIALIZE_FLAG_ARRAY, depth + 1);
      else value(type, depth);
    }
  }
};

size_t deepestNesting(const std::string& storage) {
  Bytes bytes(storage.begin(), storage.end());
  DepthWalker walker{bytes};
  walker.position = sizeof(CryptoNote::KVBinaryStorageBlockHeader);
  walker.section(1);
  return walker.deepest;
}

CryptoNote::BlockShortInfo blockWithEveryInputAndOutputVariant() {
  CryptoNote::TransactionPrefixInfo info;
  std::memset(&info.txHash, 0, sizeof(info.txHash));
  CryptoNote::TransactionPrefix& prefix = info.txPrefix;
  prefix.version = 1;
  prefix.unlockTime = 0;
  prefix.inputs = {CryptoNote::BaseInput{1}, CryptoNote::KeyInput{1, {1, 2}, {}}, CryptoNote::MultisignatureInput{1, 2, 3, 4},
                   CryptoNote::TransactionInputCommitmentSpend{1, {1, 2}, {}, 0},
                   CryptoNote::TransactionInputCommitmentTransfer{1, {1, 2}, {}, 5},
                   CryptoNote::TransactionInputUnified{{1, 2}, {}, {}, {}}};
  CryptoNote::MultisignatureOutput multisignature;
  multisignature.keys.resize(2);
  multisignature.requiredSignatureCount = 2;
  multisignature.term = 1;
  prefix.outputs = {{1, CryptoNote::KeyOutput{}}, {1, multisignature}, {1, CryptoNote::TransactionOutputCommitment{}},
                    {1, CryptoNote::TransactionOutputUnified{}}, {1, CryptoNote::TransactionOutputOrder{}},
                    {1, CryptoNote::TransactionOutputNote{}}};
  CryptoNote::BlockShortInfo block;
  std::memset(&block.blockId, 0, sizeof(block.blockId));
  block.block = "block";
  block.txPrefixes = {info, info};
  return block;
}

bool honestMessagesStayWithinNestingLimit() {
  CryptoNote::COMMAND_RPC_QUERY_BLOCKS_LITE::response lite;
  lite.status = "OK";
  lite.items = {blockWithEveryInputAndOutputVariant()};
  const size_t deepest = deepestNesting(CryptoNote::storeToBinaryKeyValue(lite));
  std::cout << ((deepest <= KV_NESTING_LIMIT) ? "PASS " : "FAIL ") << "deepest honest portable storage nesting (queryblockslite) = "
            << deepest << ", limit " << KV_NESTING_LIMIT << std::endl;
  return deepest <= KV_NESTING_LIMIT;
}

struct CapacityProbe {
  size_t size;
  size_t capacity;
};

template <typename T>
CapacityProbe loadedVectorCapacity(size_t elementCount) {
  Bytes input = declaredCount(elementCount);
  input.resize(input.size() + elementCount * sizeof(T), 7);
  std::vector<T> loaded;
  Common::MemoryInputStream stream(input.data(), input.size());
  CryptoNote::BinaryInputStreamSerializer serializer(stream);
  serializer(loaded, "v");
  return {loaded.size(), loaded.capacity()};
}

bool loadedContainersNeverExceedDeclaredCapacity() {
  const CapacityProbe small = loadedVectorCapacity<uint8_t>(1000003);
  const CapacityProbe large = loadedVectorCapacity<uint64_t>(1000003);
  std::string text = Bytes(1000003, 'x') == Bytes() ? "" : std::string(1000003, 'x');
  Bytes stringInput = declaredCount(text.size());
  stringInput.insert(stringInput.end(), text.begin(), text.end());
  Common::MemoryInputStream stream(stringInput.data(), stringInput.size());
  CryptoNote::BinaryInputStreamSerializer serializer(stream);
  std::string loaded;
  serializer(loaded, "s");
  const bool ok = small.capacity <= small.size && large.capacity <= large.size && loaded.capacity() <= loaded.size();
  std::cout << (ok ? "PASS " : "FAIL ") << "capacity after loading 1000003 elements: uint8 " << small.capacity
            << ", uint64 " << large.capacity << ", string " << loaded.capacity() << std::endl;
  return ok;
}

constexpr size_t JSON_NESTING_LIMIT = Common::JsonValue::MAX_NESTING_DEPTH;
constexpr char JSON_NESTING_MESSAGE[] = "JSON nesting is too deep";

std::string nestedJsonArrays(size_t depth) {
  return std::string(depth, '[') + std::string(depth, ']');
}

std::string nestedJsonObjects(size_t depth) {
  std::string body;
  for (size_t level = 1; level < depth; ++level) body += "{\"a\":";
  body += "{}";
  for (size_t level = 1; level < depth; ++level) body += "}";
  return body;
}

std::string alternatingJsonContainers(size_t depth) {
  std::string opening, closing;
  for (size_t level = 0; level < depth; ++level) {
    opening += level % 2 == 0 ? "[" : "{\"a\":";
    closing = (level % 2 == 0 ? "]" : "}") + closing;
  }
  return opening + "1" + closing;
}

std::function<void()> parseJsonOnSmallStack(const std::string& body) {
  return [body]() {
    rethrowFromSmallStack([&body]() { Common::JsonValue::fromString(body); });
  };
}

size_t nestingOfJsonText(const std::string& text) {
  size_t depth = 0, deepest = 0;
  bool inString = false, escaped = false;
  for (char c : text) {
    if (escaped) { escaped = false; continue; }
    if (c == '\\') { escaped = true; continue; }
    if (c == '"') { inString = !inString; continue; }
    if (inString) continue;
    if (c == '{' || c == '[') deepest = std::max(deepest, ++depth);
    else if ((c == '}' || c == ']') && depth > 0) --depth;
  }
  return deepest;
}

bool honestJsonStaysWithinNestingLimit() {
  CryptoNote::COMMAND_RPC_QUERY_BLOCKS_LITE::response lite;
  lite.status = "OK";
  lite.items = {blockWithEveryInputAndOutputVariant()};
  Common::JsonValue reply(Common::JsonValue::OBJECT);
  reply.insert("jsonrpc", Common::JsonValue("2.0"));
  reply.insert("result", CryptoNote::storeToJsonValue(lite));
  const size_t deepest = nestingOfJsonText(reply.toString());
  std::cout << ((deepest <= JSON_NESTING_LIMIT) ? "PASS " : "FAIL ") << "deepest honest JSON-RPC reply (queryblockslite as JSON) = "
            << deepest << ", limit " << JSON_NESTING_LIMIT << std::endl;
  return deepest <= JSON_NESTING_LIMIT;
}

struct Case {
  const char* name;
  std::function<void()> parse;
  long maxPeakGrowthKib = MAX_PEAK_GROWTH_KIB;
  std::string expectedMessage = SHORT_READ_MESSAGE;
};

std::vector<Case> buildCases() {
  using CryptoNote::BinaryInputStreamSerializer;
  std::vector<Case> cases;

  cases.push_back({"binary string declares 2 GiB", overBinaryInput(declaredCount(1ULL << 31), [](BinaryInputStreamSerializer& s) {
    std::string value;
    s(value, "s");
  })});

  cases.push_back({"binary blob declares 2 GiB", overBinaryInput(declaredCount(1ULL << 31), [](BinaryInputStreamSerializer& s) {
    std::string value;
    s.binary(value, "b");
  })});

  cases.push_back({"portable storage string declares 2 GiB", [input = portableStorageWithString(1ULL << 31)]() {
    Common::MemoryInputStream stream(input.data(), input.size());
    CryptoNote::KVBinaryInputStreamSerializer serializer(stream);
  }});

  cases.push_back({"vector<uint64_t> declares 2^28 elements", overBinaryInput(declaredCount(1ULL << 28), [](BinaryInputStreamSerializer& s) {
    std::vector<uint64_t> value;
    s(value, "v");
  })});

  cases.push_back({"unordered_map declares 2^28 entries", overBinaryInput(declaredCount(1ULL << 28), [](BinaryInputStreamSerializer& s) {
    std::unordered_map<uint32_t, uint32_t> value;
    s(value, "m");
  })});

  cases.push_back({"key input declares 2^29 offsets", overBinaryInput(keyInputDeclaringOffsets(1ULL << 29), [](BinaryInputStreamSerializer& s) {
    CryptoNote::KeyInput value;
    CryptoNote::serialize(value, s);
  })});

  cases.push_back({"transaction declares 2^25 inputs", [input = transactionDeclaringInputs(1ULL << 25)]() {
    CryptoNote::Transaction tx;
    Common::MemoryInputStream stream(input.data(), input.size());
    BinaryInputStreamSerializer serializer(stream);
    CryptoNote::serialize(tx, serializer);
  }});

  cases.push_back({"two million key offsets without signatures", [input = transactionPrefixWithKeyInputOffsets(2000000)]() {
    CryptoNote::Transaction tx;
    Common::MemoryInputStream stream(input.data(), input.size());
    BinaryInputStreamSerializer serializer(stream);
    CryptoNote::serialize(tx, serializer);
  }});

  cases.push_back({"levin packet declares the 20 MiB maximum", []() { levinPeerDeclaringPacketThenClosing(20971520, 38271); }, 4 * 1024, "TcpConnection::read failed: End of file"});

  cases.push_back({"nested sections at the depth limit parse", parsePortableStorageOnSmallStack(portableStorageWithNestedSections(KV_NESTING_LIMIT)), MAX_PEAK_GROWTH_KIB, NO_EXCEPTION});
  cases.push_back({"nested sections one past the depth limit throw", parsePortableStorageOnSmallStack(portableStorageWithNestedSections(KV_NESTING_LIMIT + 1)), MAX_PEAK_GROWTH_KIB, NESTING_MESSAGE});
  cases.push_back({"nested arrays at the depth limit parse", parsePortableStorageOnSmallStack(portableStorageWithNestedArrays(KV_NESTING_LIMIT)), MAX_PEAK_GROWTH_KIB, NO_EXCEPTION});
  cases.push_back({"nested arrays one past the depth limit throw", parsePortableStorageOnSmallStack(portableStorageWithNestedArrays(KV_NESTING_LIMIT + 1)), MAX_PEAK_GROWTH_KIB, NESTING_MESSAGE});
  cases.push_back({"40000 nested arrays on a 4 MiB stack", parsePortableStorageOnSmallStack(portableStorageWithNestedArrays(40000)), MAX_PEAK_GROWTH_KIB, NESTING_MESSAGE});
  cases.push_back({"40000 nested sections on a 4 MiB stack", parsePortableStorageOnSmallStack(portableStorageWithNestedSections(40000)), MAX_PEAK_GROWTH_KIB, NESTING_MESSAGE});

  cases.push_back({"JSON arrays at the depth limit parse", parseJsonOnSmallStack(nestedJsonArrays(JSON_NESTING_LIMIT)), MAX_PEAK_GROWTH_KIB, NO_EXCEPTION});
  cases.push_back({"JSON arrays one past the depth limit throw", parseJsonOnSmallStack(nestedJsonArrays(JSON_NESTING_LIMIT + 1)), MAX_PEAK_GROWTH_KIB, JSON_NESTING_MESSAGE});
  cases.push_back({"JSON objects at the depth limit parse", parseJsonOnSmallStack(nestedJsonObjects(JSON_NESTING_LIMIT)), MAX_PEAK_GROWTH_KIB, NO_EXCEPTION});
  cases.push_back({"JSON objects one past the depth limit throw", parseJsonOnSmallStack(nestedJsonObjects(JSON_NESTING_LIMIT + 1)), MAX_PEAK_GROWTH_KIB, JSON_NESTING_MESSAGE});
  cases.push_back({"JSON mixed at the depth limit parse", parseJsonOnSmallStack(alternatingJsonContainers(JSON_NESTING_LIMIT)), MAX_PEAK_GROWTH_KIB, NO_EXCEPTION});
  cases.push_back({"JSON mixed one past the depth limit throw", parseJsonOnSmallStack(alternatingJsonContainers(JSON_NESTING_LIMIT + 1)), MAX_PEAK_GROWTH_KIB, JSON_NESTING_MESSAGE});
  cases.push_back({"100000 nested JSON arrays on a 4 MiB stack", parseJsonOnSmallStack(std::string(100000, '[')), MAX_PEAK_GROWTH_KIB, JSON_NESTING_MESSAGE});
  cases.push_back({"100000 nested JSON objects on a 4 MiB stack", parseJsonOnSmallStack(nestedJsonObjects(100000)), MAX_PEAK_GROWTH_KIB, JSON_NESTING_MESSAGE});

  return cases;
}

}

int main() {
  int failures = 0;
  for (const Case& testCase : buildCases()) {
    const Outcome outcome = runIsolated(testCase.parse);
    const bool sameFailure = outcome.exceptionMessage == testCase.expectedMessage;
    const bool bounded = outcome.peakGrowthKib >= 0 && outcome.peakGrowthKib < testCase.maxPeakGrowthKib;
    std::cout << (sameFailure && bounded ? "PASS " : "FAIL ") << testCase.name
              << " | message: " << outcome.exceptionMessage
              << " | peak growth KiB: " << outcome.peakGrowthKib << std::endl;
    if (!(sameFailure && bounded)) {
      ++failures;
    }
  }
  if (!honestMessagesStayWithinNestingLimit()) ++failures;
  if (!honestJsonStaysWithinNestingLimit()) ++failures;
  if (!loadedContainersNeverExceedDeclaredCapacity()) ++failures;
  return failures == 0 ? 0 : 1;
}
