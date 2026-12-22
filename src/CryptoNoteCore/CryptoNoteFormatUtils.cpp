// Copyright (c) 2017-2025 Los Guardianes del Fuego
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

#include <algorithm>
#include "CryptoNoteFormatUtils.h"

#include <cstdio>
#include <set>
#include <Logging/LoggerRef.h>
#include <Common/BinaryArray.hpp>
#include <Common/int-util.h>
#include <Common/Varint.h>
#include "Common/Base58.h"

#include "Serialization/BinaryOutputStreamSerializer.h"
#include "Serialization/BinaryInputStreamSerializer.h"
#include "CryptoNoteSerialization.h"
#include "Account.h"
#include "CryptoNoteBasicImpl.h"
#include "CryptoNoteSerialization.h"
#include "TransactionExtra.h"
#include "CryptoNoteTools.h"
#include "Currency.h"

#include "CryptoNoteConfig.h"
#include "OutputTargets.h"
#include "SubaddressTx.h"
#include "WalletOutputs.h"

using namespace Logging;
using namespace Crypto;
using namespace Common;

namespace CryptoNote {

bool parseAndValidateTransactionFromBinaryArray(const BinaryArray& tx_blob, Transaction& tx, Hash& tx_hash, Hash& tx_prefix_hash) {
  if (!fromBinaryArray(tx, tx_blob)) {
    return false;
  }

  //TODO: validate tx
  cn_fast_hash(tx_blob.data(), tx_blob.size(), tx_hash);
  getObjectHash(*static_cast<TransactionPrefix*>(&tx), tx_prefix_hash);
  return true;
}

bool generate_key_image_helper(const AccountKeys& ack, const PublicKey& tx_public_key, size_t real_output_index, KeyPair& in_ephemeral, KeyImage& ki) {
  KeyDerivation recv_derivation;
  bool r = generate_key_derivation(tx_public_key, ack.viewSecretKey, recv_derivation);

  assert(r && "key image helper: failed to generate_key_derivation");

  if (!r) {
    return false;
  }

  r = derive_public_key(recv_derivation, real_output_index, ack.address.spendPublicKey, in_ephemeral.publicKey);

  assert(r && "key image helper: failed to derive_public_key");

  if (!r) {
    return false;
  }

  derive_secret_key(recv_derivation, real_output_index, ack.spendSecretKey, in_ephemeral.secretKey);
  generate_key_image(in_ephemeral.publicKey, in_ephemeral.secretKey, ki);
  return true;
}

uint64_t power_integral(uint64_t a, uint64_t b) {
  if (b == 0)
    return 1;
  uint64_t total = a;
  for (uint64_t i = 1; i != b; i++)
    total *= a;
  return total;
}

bool constructTransaction(
  const AccountKeys& sender_account_keys,
  const std::vector<TransactionSourceEntry>& sources,
  const std::vector<TransactionDestinationEntry>& destinations,
  const std::vector<tx_message_entry>& messages,
  uint64_t ttl,
  std::vector<uint8_t> extra,
  Transaction& tx,
  uint64_t unlock_time,
  Logging::ILogger& log,
  Crypto::SecretKey& transactionSK,
  bool janusBaseRequired) {
  LoggerRef logger(log, "construct_tx");

  tx.inputs.clear();
  tx.outputs.clear();
  tx.signatures.clear();

  tx.version = TRANSACTION_VERSION_1;
  tx.unlockTime = unlock_time;

  tx.extra = extra;

  struct input_generation_context_data {
    KeyPair in_ephemeral;
  };

  std::vector<input_generation_context_data> in_contexts;
  uint64_t summary_inputs_money = 0;
  //fill inputs
  for (const TransactionSourceEntry& src_entr : sources) {
    if (src_entr.realOutput >= src_entr.outputs.size()) {
      logger(ERROR) << "real_output index (" << src_entr.realOutput << ")bigger than output_keys.size()=" << src_entr.outputs.size();
      return false;
    }
    summary_inputs_money += src_entr.amount;

    //KeyDerivation recv_derivation;
    in_contexts.push_back(input_generation_context_data());
    KeyPair& in_ephemeral = in_contexts.back().in_ephemeral;
    KeyImage img;
    const AccountKeys& inputKeys = src_entr.hasCustomKeys ? src_entr.customKeys : sender_account_keys;
    if (!generate_key_image_helper(inputKeys, src_entr.realTransactionPublicKey, src_entr.realOutputIndexInTransaction, in_ephemeral, img))
      return false;

    //check that derived key is equal with real output key
    if (!(in_ephemeral.publicKey == src_entr.outputs[src_entr.realOutput].second)) {
      logger(ERROR) << "derived public key mismatch with output public key! " << ENDL << "derived_key:"
        << Common::podToHex(in_ephemeral.publicKey) << ENDL << "real output_public_key:"
        << Common::podToHex(src_entr.outputs[src_entr.realOutput].second);
      return false;
    }


    //put key image into tx input
    KeyInput input_to_key;
    input_to_key.amount = src_entr.amount;
    input_to_key.keyImage = img;

    //fill outputs array and use relative offsets
    for (const TransactionSourceEntry::OutputEntry& out_entry : src_entr.outputs) {
      input_to_key.outputIndexes.push_back(out_entry.first);
    }

    input_to_key.outputIndexes = absolute_output_offsets_to_relative(input_to_key.outputIndexes);
    tx.inputs.push_back(input_to_key);
  }

  KeyPair txkey;
  if (!generateDeterministicTransactionKeys(getObjectHash(tx.inputs), sender_account_keys.viewSecretKey, txkey))
  {
    logger(ERROR) << "Couldn't generate deterministic transaction keys";
    return false;
  }

  addTransactionPublicKeyToExtra(tx.extra, txkey.publicKey);

  transactionSK = txkey.secretKey;

  // "Shuffle" outs
  std::vector<TransactionDestinationEntry> shuffled_dsts(destinations);
  shuffleThenSortByAmount(shuffled_dsts, [](const TransactionDestinationEntry& destination) { return destination.amount; });

  SubaddressOutputPlan subPlan;
  if (!planSubaddressOutputs(
        txkey.secretKey,
        txkey.publicKey,
        sender_account_keys.viewSecretKey,
        sender_account_keys.address.spendPublicKey,
        shuffled_dsts,
        subPlan)) {
    logger(ERROR, BRIGHT_RED) << "Failed to plan subaddress transaction keys";
    return false;
  }
  if (!applySubaddressTxExtra(tx.extra, subPlan)) {
    logger(ERROR, BRIGHT_RED) << "Failed to write subaddress extra";
    return false;
  }
  if (janusBaseRequired && !addJanusFillerWhenMissing(tx.extra, txkey.secretKey)) {
    logger(ERROR, BRIGHT_RED) << "Failed to write the janus base filler";
    return false;
  }

  uint64_t summary_outs_money = 0;
  //fill outputs
  size_t output_index = 0;
  for (const TransactionDestinationEntry& dst_entr : shuffled_dsts) {
    if (!(dst_entr.amount > 0)) {
      logger(ERROR, BRIGHT_RED) << "Destination with wrong amount: " << dst_entr.amount;
      return false;
    }
    PublicKey out_eph_public_key;
    bool r = dst_entr.hasFixedOutputKey;
    if (r) {
      out_eph_public_key = dst_entr.fixedOutputKey;
    } else {
      r = derivePlannedOutputKey(
          dst_entr,
          subPlan,
          output_index,
          out_eph_public_key);
    }
    if (!(r)) {
      logger(ERROR, BRIGHT_RED)
        << "at creation outs: failed to derive subaddress output key at index "
        << output_index;
      return false;
    }

    TransactionOutput out;
    out.amount = dst_entr.amount;
    KeyOutput tk;
    tk.key = out_eph_public_key;
    out.target = tk;
    tx.outputs.push_back(out);
    output_index++;
    summary_outs_money += dst_entr.amount;
  }

  //check money
  if (summary_outs_money > summary_inputs_money) {
    logger(ERROR) << "Transaction inputs money (" << summary_inputs_money << ") less than outputs money (" << summary_outs_money << ")";
    return false;
  }

  for (size_t i = 0; i < messages.size(); i++) {
    const tx_message_entry &msg = messages[i];
    tx_extra_message tag;
    if (!tag.encrypt(i, msg.message, msg.encrypt ? &msg.addr : NULL, txkey)) {
      return false;
    }

    if (!append_message_to_extra(tx.extra, tag)) {
      return false;
    }
  }

  if (ttl != 0) {
    appendTTLToExtra(tx.extra, ttl);
  }

  //generate ring signatures
  Hash tx_prefix_hash;
  getObjectHash(*static_cast<TransactionPrefix*>(&tx), tx_prefix_hash);

  size_t i = 0;
  for (const TransactionSourceEntry& src_entr : sources) {
    std::vector<const PublicKey*> keys_ptrs;
    for (const TransactionSourceEntry::OutputEntry& o : src_entr.outputs) {
      keys_ptrs.push_back(&o.second);
    }

    tx.signatures.push_back(std::vector<Signature>());
    std::vector<Signature>& sigs = tx.signatures.back();
    sigs.resize(src_entr.outputs.size());
    generate_ring_signature(tx_prefix_hash, boost::get<KeyInput>(tx.inputs[i]).keyImage, keys_ptrs,
      in_contexts[i].in_ephemeral.secretKey, src_entr.realOutput, sigs.data());
    i++;
  }

  return true;
}

bool generateDeterministicTransactionKeys(const Crypto::Hash &inputsHash, const Crypto::SecretKey &viewSecretKey, KeyPair &generatedKeys)
{
  BinaryArray ba;
  Common::append(ba, std::begin(viewSecretKey.data), std::end(viewSecretKey.data));
  Common::append(ba, std::begin(inputsHash.data), std::end(inputsHash.data));

  hash_to_scalar(ba.data(), ba.size(), generatedKeys.secretKey);
  return Crypto::secret_key_to_public_key(generatedKeys.secretKey, generatedKeys.publicKey);
}

bool generateDeterministicTransactionKeys(const Transaction &tx, const SecretKey &viewSecretKey, KeyPair &generatedKeys)
{
  Crypto::Hash inputsHash = getObjectHash(tx.inputs);
  return generateDeterministicTransactionKeys(inputsHash, viewSecretKey, generatedKeys);
}

bool get_inputs_money_amount(const Transaction& tx, uint64_t& money) {
  money = 0;

  for (const auto& in : tx.inputs) {
    uint64_t amount = 0;

    if (in.type() == typeid(KeyInput)) {
      amount = boost::get<KeyInput>(in).amount;
    } else if (in.type() == typeid(MultisignatureInput)) {
      amount = boost::get<MultisignatureInput>(in).amount;
    } else if (in.type() == typeid(TransactionInputCommitmentSpend)) {
      amount = boost::get<TransactionInputCommitmentSpend>(in).amount;
    } else if (in.type() == typeid(TransactionInputCommitmentTransfer)) {
      amount = boost::get<TransactionInputCommitmentTransfer>(in).amount;
    } else if (in.type() == typeid(TransactionInputSwapEscrow)) {
      amount = boost::get<TransactionInputSwapEscrow>(in).amount;
    } else if (in.type() == typeid(TransactionInputSwapNoteRefund)) {
      amount = boost::get<TransactionInputSwapNoteRefund>(in).amount;
    }

    if (amount > UINT64_MAX - money)
      return false;

    money += amount;
  }
  return true;
}

uint32_t get_block_height(const Block& b) {
  if (b.baseTransaction.inputs.size() != 1) {
    return 0;
  }
  const auto& in = b.baseTransaction.inputs[0];
  if (in.type() != typeid(BaseInput)) {
    return 0;
  }
  return boost::get<BaseInput>(in).blockIndex;
}

bool check_inputs_types_supported(const TransactionPrefix& tx) {
  for (const auto& in : tx.inputs) {
    const auto& inputType = in.type();
    if (inputType == typeid(MultisignatureInput) || inputType == typeid(TransactionInputCommitmentSpend)) {
      if (tx.version < TRANSACTION_VERSION_2) {
        return false;
      }
    } else if (inputType == typeid(TransactionInputCommitmentTransfer)) {
      if (tx.version < TRANSACTION_VERSION_2) {
        return false;
      }
    } else if (inputType == typeid(TransactionInputUnified)) {
      if (tx.version < TRANSACTION_VERSION_2) {
        return false;
      }
    } else if (inputType == typeid(TransactionInputSwapEscrow) || inputType == typeid(TransactionInputSwapNoteRefund)) {
      if (tx.version < TRANSACTION_VERSION_2) {
        return false;
      }
    } else if (inputType != typeid(KeyInput) && inputType != typeid(BaseInput)) {
      return false;
    }
  }

  return true;
}

bool check_outs_valid(const TransactionPrefix& tx, std::string* error, uint32_t depositMinTerm, uint32_t depositMaxTerm) {
  for (const TransactionOutput& out : tx.outputs) {
    if (out.target.type() == typeid(KeyOutput)) {
      if (out.amount == 0) {
        if (error) {
          *error = "Zero amount ouput";
        }
        return false;
      }

      if (!check_key(boost::get<KeyOutput>(out.target).key)) {
        if (error) {
          *error = "Output with invalid key";
        }
        return false;
      }
    } else if (out.target.type() == typeid(MultisignatureOutput)) {
      if (tx.version < TRANSACTION_VERSION_2) {
        *error = "Transaction contains multisignature output but its version is less than 2";
        return false;
      }

      const MultisignatureOutput& multisignatureOutput = ::boost::get<MultisignatureOutput>(out.target);
      if (multisignatureOutput.requiredSignatureCount > multisignatureOutput.keys.size()) {
        if (error) {
          *error = "Multisignature output with invalid required signature count";
        }
        return false;
      }
      for (const PublicKey& key : multisignatureOutput.keys) {
        if (!check_key(key)) {
          if (error) {
            *error = "Multisignature output with invalid public key";
          }
          return false;
        }
      }
    } else if (isTermKeyOutput(out.target)) {
      if (tx.version < TRANSACTION_VERSION_2) {
        if (error) {
          *error = "Transaction contains commitment output but its version is less than 2";
        }
        return false;
      }
      const TermKeyOutput commitment = *termKeyOutputOf(out.target);
      if (!Crypto::isKnownSignatureScheme(commitment.scheme)) {
        if (error) {
          *error = "Note output with unknown signature scheme";
        }
        return false;
      }
      if (!check_key(commitment.key)) {
        if (error) {
          *error = "Commitment output with invalid commit key";
        }
        return false;
      }
      if (out.amount == 0) {
        if (error) {
          *error = "Commitment output amount is zero";
        }
        return false;
      }
      if (commitment.term != parameters::HEAT_TERM &&
          commitment.term != parameters::DEPOSIT_TERM_LP &&
          commitment.term != parameters::DEPOSIT_TERM_POOL_XFG &&
          commitment.term != parameters::DEPOSIT_TERM_POOL_HEAT &&
          commitment.term != parameters::DEPOSIT_TERM_SWAP_RECEIVE_XFG &&
          (commitment.term < depositMinTerm || commitment.term > depositMaxTerm)) {
        if (error) {
          *error = "Commitment output has invalid term";
        }
        return false;
      }
    } else if (out.target.type() == typeid(TransactionOutputSwapEscrow)) {
      if (tx.version < TRANSACTION_VERSION_2) {
        *error = "Swap escrow output in a version-1 transaction";
        return false;
      }
      const TransactionOutputSwapEscrow& escrow = ::boost::get<TransactionOutputSwapEscrow>(out.target);
      if (!check_key(escrow.claimKey)) {
        if (error) *error = "Swap escrow output with invalid claim key";
        return false;
      }
      if (!check_key(escrow.refundKey)) {
        if (error) *error = "Swap escrow output with invalid refund key";
        return false;
      }
      if (!check_key(escrow.adaptorPoint)) {
        if (error) *error = "Swap escrow output with invalid adaptor point";
        return false;
      }
      if (std::memcmp(&escrow.claimKey, &escrow.refundKey, sizeof(Crypto::PublicKey)) == 0) {
        if (error) *error = "Swap escrow output: claim and refund keys must differ";
        return false;
      }
      if (escrow.refundTimeout == 0) {
        if (error) *error = "Swap escrow output with zero refund timeout";
        return false;
      }
      if (out.amount == 0) {
        if (error) *error = "Swap escrow output with zero amount";
        return false;
      }
    } else {
      if (error) {
        *error = "Output with invalid type";
      }
      return false;
    }
  }

  return true;
}

bool checkMultisignatureInputsDiff(const TransactionPrefix& tx) {
  std::set<std::pair<uint64_t, uint32_t>> inputsUsage;
  for (const auto& inv : tx.inputs) {
    if (inv.type() == typeid(MultisignatureInput)) {
      const MultisignatureInput& in = ::boost::get<MultisignatureInput>(inv);
      if (!inputsUsage.insert(std::make_pair(in.amount, in.outputIndex)).second) {
        return false;
      }
    }
  }
  return true;
}

bool checkSwapEscrowInputsDiff(const TransactionPrefix& tx) {
  std::set<std::string> inputsUsage;
  for (const auto& inv : tx.inputs) {
    if (inv.type() == typeid(TransactionInputSwapEscrow)) {
      const TransactionInputSwapEscrow& in = ::boost::get<TransactionInputSwapEscrow>(inv);
      std::string key = Common::podToHex(in.escrowTxId);
      key += ':';
      key += std::to_string(in.escrowOutputIndex);
      if (!inputsUsage.insert(key).second) {
        return false;
      }
    }
  }
  return true;
}

bool transactionSpendsSwapNoteRefund(const TransactionPrefix& tx) {
  return std::any_of(tx.inputs.begin(), tx.inputs.end(), [](const TransactionInput& input) {
    return input.type() == typeid(TransactionInputSwapNoteRefund);
  });
}

// H-1: a transaction must not spend the same key image twice. Key-image uniqueness
// was only ever checked against *chain* state, so an intra-transaction duplicate
// passed validation and then failed the connect-path rollback, which erased earlier
// inputs by type-blind boost::get and threw an uncaught boost::bad_get on the first
// non-KeyInput element -- a remote daemon crash. Sibling of
// checkMultisignatureInputsDiff / checkSwapEscrowInputsDiff, and deliberately
// spans every key-image-carrying input type rather than one of them.
bool checkKeyImagesUnique(const TransactionPrefix& tx) {
  std::set<std::string> seen;
  for (const auto& inv : tx.inputs) {
    const Crypto::KeyImage* keyImage = nullptr;
    if (const auto* in = ::boost::get<KeyInput>(&inv)) {
      keyImage = &in->keyImage;
    } else if (const auto* in = ::boost::get<TransactionInputCommitmentSpend>(&inv)) {
      keyImage = &in->keyImage;
    } else if (const auto* in = ::boost::get<TransactionInputCommitmentTransfer>(&inv)) {
      keyImage = &in->keyImage;
    } else if (const auto* in = ::boost::get<TransactionInputSwapEscrow>(&inv)) {
      keyImage = &in->keyImage;
    } else if (const auto* in = ::boost::get<TransactionInputSwapNoteRefund>(&inv)) {
      keyImage = &in->keyImage;
    } else if (const auto* in = ::boost::get<TransactionInputUnified>(&inv)) {
      keyImage = &in->keyImage;
    }
    if (keyImage && !seen.insert(Common::podToHex(*keyImage)).second) {
      return false;
    }
  }
  return true;
}

bool check_money_overflow(const TransactionPrefix &tx) {
  return check_inputs_overflow(tx) && check_outs_overflow(tx);
}

bool check_inputs_overflow(const TransactionPrefix &tx) {
  uint64_t money = 0;

  for (const auto &in : tx.inputs) {
    uint64_t amount = 0;

    if (in.type() == typeid(KeyInput)) {
      amount = boost::get<KeyInput>(in).amount;
    } else if (in.type() == typeid(MultisignatureInput)) {
      amount = boost::get<MultisignatureInput>(in).amount;
    } else if (in.type() == typeid(TransactionInputCommitmentSpend)) {
      amount = boost::get<TransactionInputCommitmentSpend>(in).amount;
    } else if (in.type() == typeid(TransactionInputCommitmentTransfer)) {
      amount = boost::get<TransactionInputCommitmentTransfer>(in).amount;
    } else if (in.type() == typeid(TransactionInputSwapEscrow)) {
      amount = boost::get<TransactionInputSwapEscrow>(in).amount;
    } else if (in.type() == typeid(TransactionInputSwapNoteRefund)) {
      amount = boost::get<TransactionInputSwapNoteRefund>(in).amount;
    }

    if (money > amount + money)
      return false;

    money += amount;
  }
  return true;
}

bool check_outs_overflow(const TransactionPrefix& tx) {
  uint64_t money = 0;
  for (const auto& o : tx.outputs) {
    if (money > o.amount + money)
      return false;
    money += o.amount;
  }
  return true;
}

uint64_t get_outs_money_amount(const Transaction& tx) {
  uint64_t outputs_amount = 0;
  for (const auto& o : tx.outputs) {
    outputs_amount += o.amount;
  }
  return outputs_amount;
}

std::string short_hash_str(const Hash& h) {
  std::string res = Common::podToHex(h);

  if (res.size() == 64) {
    auto erased_pos = res.erase(8, 48);
    res.insert(8, "....");
  }

  return res;
}

bool is_out_to_acc(const AccountKeys& acc, const KeyOutput& out_key, const KeyDerivation& derivation, size_t keyIndex) {
  PublicKey pk;
  derive_public_key(derivation, keyIndex, acc.address.spendPublicKey, pk);
  return pk == out_key.key;
}

bool is_out_to_acc(const AccountKeys& acc, const KeyOutput& out_key, const PublicKey& tx_pub_key, size_t keyIndex) {
  KeyDerivation derivation;
  generate_key_derivation(tx_pub_key, acc.viewSecretKey, derivation);
  return is_out_to_acc(acc, out_key, derivation, keyIndex);
}

bool lookup_acc_outs(const AccountKeys& acc, const Transaction& tx, std::vector<size_t>& outs, uint64_t& money_transfered) {
  PublicKey transactionPublicKey = getTransactionPublicKeyFromExtra(tx.extra);
  if (transactionPublicKey == NULL_PUBLIC_KEY)
    return false;
  return lookup_acc_outs(acc, tx, transactionPublicKey, outs, money_transfered);
}

bool lookup_acc_outs(const AccountKeys& acc, const Transaction& tx, const PublicKey& tx_pub_key, std::vector<size_t>& outs, uint64_t& money_transfered) {
  money_transfered = 0;
  size_t keyIndex = 0;
  size_t outputIndex = 0;

  KeyDerivation derivation;
  generate_key_derivation(tx_pub_key, acc.viewSecretKey, derivation);

  for (const TransactionOutput& o : tx.outputs) {
    assert(o.target.type() == typeid(KeyOutput) || o.target.type() == typeid(MultisignatureOutput));
    if (o.target.type() == typeid(KeyOutput)) {
      if (is_out_to_acc(acc, boost::get<KeyOutput>(o.target), derivation, keyIndex)) {
        outs.push_back(outputIndex);
        money_transfered += o.amount;
      }

      ++keyIndex;
    } else if (o.target.type() == typeid(MultisignatureOutput)) {
      keyIndex += boost::get<MultisignatureOutput>(o.target).keys.size();
    }

    ++outputIndex;
  }
  return true;
}

bool get_block_hashing_blob(const Block& b, BinaryArray& ba) {
  if (!toBinaryArray(static_cast<const BlockHeader&>(b), ba)) {
    return false;
  }

  Hash treeRootHash = get_tx_tree_hash(b);
  ba.insert(ba.end(), treeRootHash.data, treeRootHash.data + 32);
  auto transactionCount = asBinaryArray(Tools::get_varint_data(b.transactionHashes.size() + 1));
  ba.insert(ba.end(), transactionCount.begin(), transactionCount.end());
  if (b.majorVersion >= BLOCK_MAJOR_VERSION_11) {
    const Hash hearthHash = getHearthStateHash(b.hearthState);
    ba.insert(ba.end(), hearthHash.data, hearthHash.data + sizeof(hearthHash.data));
  }
  return true;
}

Hash getHearthStateHash(const HearthState& state) {
  static constexpr char domain[] = "FuegoHearthStateV1";
  BinaryArray data(domain, domain + sizeof(domain) - 1);
  HearthState copy = state;
  BinaryArray body;
  if (!toBinaryArray(copy, body)) return NULL_HASH;
  data.insert(data.end(), body.begin(), body.end());
  return getBinaryArrayHash(data);
}

bool get_parent_block_hashing_blob(const Block& b, BinaryArray& blob) {
  auto serializer = makeParentBlockSerializer(b, true, true);
  return toBinaryArray(serializer, blob);
}

bool get_block_hash(const Block& b, Hash& res) {
  BinaryArray ba;
  if (!get_block_hashing_blob(b, ba)) {
    return false;
  }

  if (BLOCK_MAJOR_VERSION_2 <= b.majorVersion) {
    BinaryArray parent_blob;
    auto serializer = makeParentBlockSerializer(b, true, false);
    if (!toBinaryArray(serializer, parent_blob))
      return false;

    ba.insert(ba.end(), parent_blob.begin(), parent_blob.end());
  }

  return getObjectHash(ba, res);
}

Hash get_block_hash(const Block& b) {
  Hash p = NULL_HASH;
  get_block_hash(b, p);
  return p;
}

bool get_aux_block_header_hash(const Block& b, Hash& res) {
  BinaryArray blob;
  if (!get_block_hashing_blob(b, blob)) {
    return false;
  }

  return getObjectHash(blob, res);
}

bool get_block_longhash(cn_context &context, const Block& b, Hash& res) {
  BinaryArray bd;
  if (b.majorVersion == BLOCK_MAJOR_VERSION_1) {
    if (!get_block_hashing_blob(b, bd)) {
      return false;
    }
  } else if (b.majorVersion >= BLOCK_MAJOR_VERSION_2) {
    if (!get_parent_block_hashing_blob(b, bd)) {
      return false;
    }
  } else {
    return false;
  }     // original CryptoNight (0) until v5, anti-ASIC CNv7 var(1), CNv8(2) from v6 thru CNupx/2
  const int cn_variant = b.majorVersion < 5 ? 0 : b.majorVersion >= BLOCK_MAJOR_VERSION_6 ? 2 : 1;
  const int light = (b.majorVersion >= BLOCK_MAJOR_VERSION_9) ? 1 : 0;
  cn_slow_hash(context, bd.data(), bd.size(), res, light, cn_variant);
  return true;
}

std::vector<uint32_t> relative_output_offsets_to_absolute(const std::vector<uint32_t>& off) {
  std::vector<uint32_t> res = off;
  for (size_t i = 1; i < res.size(); i++)
    res[i] += res[i - 1];
  return res;
}

std::vector<uint32_t> absolute_output_offsets_to_relative(const std::vector<uint32_t>& off) {
  std::vector<uint32_t> res = off;
  if (!off.size())
    return res;
  std::sort(res.begin(), res.end());//just to be sure, actually it is already should be sorted
  for (size_t i = res.size() - 1; i != 0; i--)
    res[i] -= res[i - 1];

  return res;
}

void get_tx_tree_hash(const std::vector<Hash>& tx_hashes, Hash& h) {
  tree_hash(tx_hashes.data(), tx_hashes.size(), h);
}

Hash get_tx_tree_hash(const std::vector<Hash>& tx_hashes) {
  Hash h = NULL_HASH;
  get_tx_tree_hash(tx_hashes, h);
  return h;
}

Hash get_tx_tree_hash(const Block& b) {
  std::vector<Hash> txs_ids;
  Hash h = NULL_HASH;
  getObjectHash(b.baseTransaction, h);
  txs_ids.push_back(h);
  for (auto& th : b.transactionHashes) {
    txs_ids.push_back(th);
  }
  return get_tx_tree_hash(txs_ids);
}

bool is_valid_decomposed_amount(uint64_t amount) {
  auto it = std::lower_bound(Currency::PRETTY_AMOUNTS.begin(), Currency::PRETTY_AMOUNTS.end(), amount);
  if (it == Currency::PRETTY_AMOUNTS.end() || amount != *it) {
	  return false;
  }
  return true;
}

}
