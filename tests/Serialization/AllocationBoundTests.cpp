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
  return failures == 0 ? 0 : 1;
}
