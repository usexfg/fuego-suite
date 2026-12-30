// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.

#pragma once

#include <cstdint>
#include <functional>
#include <iosfwd>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "CryptoNoteCore/Currency.h"

#include "ChainScanner.h"
#include "LocalBlockSource.h"

namespace CryptoNote {

enum class RingFailureKind {
  MemberUnresolved,
  KeyImageInvalid,
  RingSignatureInvalid,
  KeyImageReused,
};

const char* ringFailureName(RingFailureKind kind);

struct RingFailure {
  uint32_t height = 0;
  Crypto::Hash blockHash;
  Crypto::Hash txHash;
  size_t inputIndex = 0;
  RingFailureKind kind = RingFailureKind::RingSignatureInvalid;
  std::string detail;
};

struct ExpectedBlockHash {
  uint32_t height = 0;
  Crypto::Hash hash;
};

struct VerifyOptions {
  uint32_t fromHeight = 0;
  uint32_t toHeight = UINT32_MAX;
  unsigned threads = 0;
  std::vector<ExpectedBlockHash> checkpoints;
  bool census = false;
};

struct VerifyTotals {
  uint64_t blocks = 0;
  uint64_t transactions = 0;
  uint64_t keyInputs = 0;
  uint32_t firstHeight = 0;
  uint32_t lastHeight = 0;
  uint32_t tipHeight = 0;
  Crypto::Hash tipHash;
  uint64_t checkpointsChecked = 0;
  uint64_t unindexedBytes = 0;
  bool unindexedBlockExtendsTip = false;
  std::map<RingFailureKind, uint64_t> failures;
  std::shared_ptr<OutputCensus> census;

  uint64_t failureCount() const;
  bool isPartial() const;
};

constexpr int EXIT_CLEAN = 0;
constexpr int EXIT_FAILURES = 1;
constexpr int EXIT_INCOMPLETE_RUN = 2;
constexpr int EXIT_CLEAN_BUT_PARTIAL = 3;

using RingFailureReporter = std::function<void(const RingFailure&)>;

VerifyTotals verifyRingSignatures(LocalBlockSource& source, const Currency& currency, const VerifyOptions& options,
                                  const RingFailureReporter& reportFailure, const ProgressReporter& reportProgress);

int runRingSignatureVerification(const std::string& dataDir, const Currency& currency, const VerifyOptions& options,
                                 std::ostream& out, std::ostream& err);

} // namespace CryptoNote
