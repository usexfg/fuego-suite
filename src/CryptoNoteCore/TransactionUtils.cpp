// Copyright (c) 2017-2022 Fuego Developers
// Copyright (c) 2018-2019 Conceal Network & Conceal Devs
// Copyright (c) 2016-2019 The Karbowanec developers
// Copyright (c) 2012-2018 The CryptoNote developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful, but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You can redistribute it and/or modify it under the terms
// of the GNU General Public License v3 or later versions as published
// by the Free Software Foundation. Fuego includes elements written
// by third parties. See file labeled LICENSE for more details.
// You should have received a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>.

#include "TransactionUtils.h"

#include <unordered_set>

#include "crypto/crypto.h"
#include "CryptoNoteCore/Account.h"
#include "CryptoNoteFormatUtils.h"
#include "TransactionExtra.h"

using namespace Crypto;

namespace CryptoNote {

bool checkInputsKeyimagesDiff(const CryptoNote::TransactionPrefix& tx) {
  std::unordered_set<Crypto::KeyImage> ki;
  for (const auto& in : tx.inputs) {
    if (in.type() == typeid(KeyInput)) {
      if (!ki.insert(boost::get<KeyInput>(in).keyImage).second)
        return false;
    } else if (in.type() == typeid(TransactionInputCommitmentSpend)) {
      if (!ki.insert(boost::get<TransactionInputCommitmentSpend>(in).keyImage).second)
        return false;
    } else if (in.type() == typeid(TransactionInputCommitmentTransfer)) {
      if (!ki.insert(boost::get<TransactionInputCommitmentTransfer>(in).keyImage).second)
        return false;
    } else if (in.type() == typeid(TransactionInputSwapEscrow)) {
      if (!ki.insert(boost::get<TransactionInputSwapEscrow>(in).keyImage).second)
        return false;
    } else if (in.type() == typeid(TransactionInputSwapNoteRefund)) {
      if (!ki.insert(boost::get<TransactionInputSwapNoteRefund>(in).keyImage).second)
        return false;
    }
  }
  return true;
}

// TransactionInput helper functions

size_t getRequiredSignaturesCount(const TransactionInput& in) {
  if (in.type() == typeid(KeyInput)) {
    return boost::get<KeyInput>(in).outputIndexes.size();
  }
  if (in.type() == typeid(MultisignatureInput)) {
    return boost::get<MultisignatureInput>(in).signatureCount;
  }
  if (in.type() == typeid(TransactionInputCommitmentSpend)) {
    return boost::get<TransactionInputCommitmentSpend>(in).outputIndexes.size();
  }
  if (in.type() == typeid(TransactionInputCommitmentTransfer)) {
    return boost::get<TransactionInputCommitmentTransfer>(in).outputIndexes.size();
  }
  if (in.type() == typeid(TransactionInputSwapEscrow) || in.type() == typeid(TransactionInputSwapNoteRefund)) {
    return 1;
  }
  return 0;
}

uint64_t getTransactionInputAmount(const TransactionInput& in) {
  if (in.type() == typeid(KeyInput)) {
    return boost::get<KeyInput>(in).amount;
  }
  if (in.type() == typeid(MultisignatureInput)) {
    // TODO calculate interest
    return boost::get<MultisignatureInput>(in).amount;
  }
  if (in.type() == typeid(TransactionInputCommitmentSpend)) {
    return boost::get<TransactionInputCommitmentSpend>(in).amount;
  }
  if (in.type() == typeid(TransactionInputCommitmentTransfer)) {
    return boost::get<TransactionInputCommitmentTransfer>(in).amount;
  }
  if (in.type() == typeid(TransactionInputSwapEscrow)) {
    return boost::get<TransactionInputSwapEscrow>(in).amount;
  }
  if (in.type() == typeid(TransactionInputSwapNoteRefund)) {
    return boost::get<TransactionInputSwapNoteRefund>(in).amount;
  }
  return 0;
}

TransactionTypes::InputType getTransactionInputType(const TransactionInput& in) {
  if (in.type() == typeid(KeyInput)) {
    return TransactionTypes::InputType::Key;
  }
  if (in.type() == typeid(MultisignatureInput)) {
    return TransactionTypes::InputType::Multisignature;
  }
  if (in.type() == typeid(BaseInput)) {
    return TransactionTypes::InputType::Generating;
  }
  if (in.type() == typeid(TransactionInputCommitmentSpend)) {
    return TransactionTypes::InputType::CommitmentSpend;
  }
  if (in.type() == typeid(TransactionInputCommitmentTransfer)) {
    return TransactionTypes::InputType::CommitmentTransfer;
  }
  if (in.type() == typeid(TransactionInputSwapEscrow)) {
    return TransactionTypes::InputType::SwapEscrow;
  }
  if (in.type() == typeid(TransactionInputSwapNoteRefund)) {
    return TransactionTypes::InputType::SwapNoteRefund;
  }
  return TransactionTypes::InputType::Invalid;
}

const TransactionInput& getInputChecked(const CryptoNote::TransactionPrefix& transaction, size_t index) {
  if (transaction.inputs.size() <= index) {
    throw std::runtime_error("Transaction input index out of range");
  }
  return transaction.inputs[index];
}

const TransactionInput& getInputChecked(const CryptoNote::TransactionPrefix& transaction, size_t index, TransactionTypes::InputType type) {
  const auto& input = getInputChecked(transaction, index);
  if (getTransactionInputType(input) != type) {
    throw std::runtime_error("Unexpected transaction input type");
  }
  return input;
}

// TransactionOutput helper functions

TransactionTypes::OutputType getTransactionOutputType(const TransactionOutputTarget& out) {
  if (out.type() == typeid(KeyOutput)) {
    return TransactionTypes::OutputType::Key;
  }
  if (out.type() == typeid(MultisignatureOutput)) {
    return TransactionTypes::OutputType::Multisignature;
  }
  if (out.type() == typeid(TransactionOutputCommitment)) {
    return TransactionTypes::OutputType::Commitment;
  }
  if (out.type() == typeid(TransactionOutputOrder)) {
    return TransactionTypes::OutputType::Order;
  }
  if (out.type() == typeid(TransactionOutputSwapEscrow)) {
    return TransactionTypes::OutputType::SwapEscrow;
  }
  return TransactionTypes::OutputType::Invalid;
}

const TransactionOutput& getOutputChecked(const CryptoNote::TransactionPrefix& transaction, size_t index) {
  if (transaction.outputs.size() <= index) {
    throw std::runtime_error("Transaction output index out of range");
  }
  return transaction.outputs[index];
}

const TransactionOutput& getOutputChecked(const CryptoNote::TransactionPrefix& transaction, size_t index, TransactionTypes::OutputType type) {
  const auto& output = getOutputChecked(transaction, index);
  if (getTransactionOutputType(output.target) != type) {
    throw std::runtime_error("Unexpected transaction output target type");
  }
  return output;
}

bool isOutToKey(const Crypto::PublicKey& spendPublicKey, const Crypto::PublicKey& outKey, const Crypto::KeyDerivation& derivation, size_t keyIndex) {
  Crypto::PublicKey pk;
  derive_public_key(derivation, keyIndex, spendPublicKey, pk);
  return pk == outKey;
}

bool findOutputsToAccount(const CryptoNote::TransactionPrefix& transaction, const AccountPublicAddress& addr,
                          const SecretKey& viewSecretKey, std::vector<uint32_t>& out, uint64_t& amount) {
  AccountKeys keys;
  keys.address = addr;
  // only view secret key is used, spend key is not needed
  keys.viewSecretKey = viewSecretKey;

  Crypto::PublicKey txPubKey = getTransactionPublicKeyFromExtra(transaction.extra);

  amount = 0;
  size_t keyIndex = 0;
  uint32_t outputIndex = 0;

  Crypto::KeyDerivation derivation;
  generate_key_derivation(txPubKey, keys.viewSecretKey, derivation);

  for (const TransactionOutput& o : transaction.outputs) {
    assert(o.target.type() == typeid(KeyOutput) || o.target.type() == typeid(MultisignatureOutput) ||
           o.target.type() == typeid(TransactionOutputCommitment) ||
           o.target.type() == typeid(TransactionOutputSwapEscrow));
    if (o.target.type() == typeid(KeyOutput)) {
      if (is_out_to_acc(keys, boost::get<KeyOutput>(o.target), derivation, keyIndex)) {
        out.push_back(outputIndex);
        amount += o.amount;
      }
      ++keyIndex;
    } else if (o.target.type() == typeid(MultisignatureOutput)) {
      const auto& target = boost::get<MultisignatureOutput>(o.target);
      for (const auto& key : target.keys) {
        if (isOutToKey(keys.address.spendPublicKey, key, derivation, static_cast<size_t>(outputIndex))) {
          out.push_back(outputIndex);
        }
        ++keyIndex;
      }
    }
    ++outputIndex;
  }

  return true;
}

}
