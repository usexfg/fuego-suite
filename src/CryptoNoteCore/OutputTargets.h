#pragma once

#include <cstdint>
#include <optional>

#include <boost/variant/get.hpp>

#include "CryptoNote.h"
#include "CryptoNoteConfig.h"

namespace CryptoNote {

struct TermKeyOutput {
  uint8_t scheme;
  Crypto::PublicKey key;
  uint32_t term;
};

inline std::optional<TermKeyOutput> termKeyOutputOf(const TransactionOutputTarget& target) {
  if (const auto* note = boost::get<TransactionOutputNote>(&target)) {
    return TermKeyOutput{note->scheme, note->key, note->term};
  }
  if (const auto* legacy = boost::get<TransactionOutputCommitment>(&target)) {
    return TermKeyOutput{Crypto::SIGNATURE_SCHEME_ED25519, legacy->commitKey, legacy->term};
  }
  return std::nullopt;
}

inline bool isTermKeyOutput(const TransactionOutputTarget& target) {
  return termKeyOutputOf(target).has_value();
}

inline bool isTermKeyOutputWithKnownScheme(const TransactionOutputTarget& target) {
  const auto output = termKeyOutputOf(target);
  return output && Crypto::isKnownSignatureScheme(output->scheme);
}

inline std::optional<uint32_t> termOf(const TransactionOutputTarget& target) {
  const auto output = termKeyOutputOf(target);
  if (!output) return std::nullopt;
  return output->term;
}

inline bool termKeyOutputAllowedAt(const TransactionOutputTarget& target, uint8_t blockMajorVersion) {
  if (boost::get<TransactionOutputNote>(&target)) {
    return noteOutputsAllowed(blockMajorVersion) && isTermKeyOutputWithKnownScheme(target);
  }
  if (boost::get<TransactionOutputCommitment>(&target)) {
    return legacyCommitmentOutputsAllowed(blockMajorVersion);
  }
  return true;
}

inline bool transactionTermKeyOutputsAllowedAt(const TransactionPrefix& tx, uint8_t blockMajorVersion) {
  for (const TransactionOutput& output : tx.outputs) {
    if (!termKeyOutputAllowedAt(output.target, blockMajorVersion)) return false;
  }
  return true;
}

// The one output-type rule of regular and coinbase transactions: term-and-key tags
// by version, and no swap escrow output below v11.
inline bool transactionOutputsAllowedAt(const TransactionPrefix& tx, uint8_t blockMajorVersion) {
  if (!transactionTermKeyOutputsAllowedAt(tx, blockMajorVersion)) return false;
  if (blockMajorVersion >= BLOCK_MAJOR_VERSION_11) return true;
  for (const TransactionOutput& output : tx.outputs) {
    if (boost::get<TransactionOutputSwapEscrow>(&output.target) != nullptr) return false;
  }
  return true;
}

inline bool retiredOutputType(const TransactionOutputTarget& target) {
  return boost::get<TransactionOutputUnified>(&target) != nullptr || boost::get<TransactionOutputOrder>(&target) != nullptr ||
         boost::get<TransactionOutputSwapEscrow>(&target) != nullptr;
}

inline bool retiredInputType(const TransactionInput& input) {
  return boost::get<TransactionInputUnified>(&input) != nullptr ||
         boost::get<TransactionInputSwapEscrow>(&input) != nullptr;
}

inline bool transactionRetiredTypesAllowedAt(const TransactionPrefix& tx, uint8_t blockMajorVersion) {
  if (retiredTransactionTypesAllowed(blockMajorVersion)) return true;
  for (const TransactionInput& input : tx.inputs) {
    if (retiredInputType(input)) return false;
  }
  for (const TransactionOutput& output : tx.outputs) {
    if (retiredOutputType(output.target)) return false;
  }
  return true;
}

}  // namespace CryptoNote
