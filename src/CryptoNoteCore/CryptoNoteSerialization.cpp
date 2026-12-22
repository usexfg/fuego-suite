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

#include "CryptoNoteSerialization.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>

#include <boost/variant/static_visitor.hpp>
#include <boost/variant/apply_visitor.hpp>

#include "Serialization/ISerializer.h"
#include "Serialization/SerializationOverloads.h"
#include "Serialization/BinaryInputStreamSerializer.h"
#include "Serialization/BinaryOutputStreamSerializer.h"

#include "Common/StringOutputStream.h"
#include "crypto/crypto.h"

#include "Account.h"
#include "CryptoNoteConfig.h"
#include "CryptoNoteFormatUtils.h"
#include "CryptoNoteTools.h"
#include "OutputTargets.h"
#include "TransactionExtra.h"

using namespace Common;

namespace {

using namespace CryptoNote;
using namespace Common;

size_t getSignaturesCount(const TransactionInput& input) {
  struct txin_signature_size_visitor : public boost::static_visitor < size_t > {
    size_t operator()(const BaseInput& txin) const { return 0; }
    size_t operator()(const KeyInput& txin) const { return txin.outputIndexes.size(); }
    size_t operator()(const MultisignatureInput& txin) const { return txin.signatureCount; }
    size_t operator()(const TransactionInputCommitmentSpend& txin) const { return txin.outputIndexes.size(); }
    size_t operator()(const TransactionInputCommitmentTransfer& txin) const { return txin.outputIndexes.size(); }
    size_t operator()(const TransactionInputUnified& txin) const { return txin.outputIndexes.size(); }
    size_t operator()(const TransactionInputSwapEscrow& txin) const { return 1; }
    size_t operator()(const TransactionInputSwapNoteRefund& txin) const { return 1; }
  };

  return boost::apply_visitor(txin_signature_size_visitor(), input);
}

struct BinaryVariantTagGetter: boost::static_visitor<uint8_t> {
  uint8_t operator()(const CryptoNote::BaseInput) { return  0xff; }
  uint8_t operator()(const CryptoNote::KeyInput) { return  0x2; }
  uint8_t operator()(const CryptoNote::MultisignatureInput) { return  0x3; }
  uint8_t operator()(const CryptoNote::TransactionInputCommitmentSpend) { return  0x4; }
  uint8_t operator()(const CryptoNote::TransactionInputCommitmentTransfer) { return  0x8; }
  uint8_t operator()(const CryptoNote::TransactionInputUnified) { return  0x5; }
  uint8_t operator()(const CryptoNote::TransactionInputSwapEscrow) { return  0x6; }
  uint8_t operator()(const CryptoNote::TransactionInputSwapNoteRefund) { return  0x9; }
  uint8_t operator()(const CryptoNote::KeyOutput) { return  0x2; }
  uint8_t operator()(const CryptoNote::MultisignatureOutput) { return  0x3; }
  uint8_t operator()(const CryptoNote::TransactionOutputCommitment) { return  0x4; }
  uint8_t operator()(const CryptoNote::TransactionOutputUnified) { return  0x5; }
  uint8_t operator()(const CryptoNote::TransactionOutputOrder) { return  0x6; }
  uint8_t operator()(const CryptoNote::TransactionOutputSwapEscrow) { return  0x7; }
  uint8_t operator()(const CryptoNote::TransactionOutputNote) { return  0x8; }
  uint8_t operator()(const CryptoNote::Transaction) { return  0xcc; }
  uint8_t operator()(const CryptoNote::Block) { return  0xbb; }
};

struct VariantSerializer : boost::static_visitor<> {
  VariantSerializer(CryptoNote::ISerializer& serializer, const std::string& name) : s(serializer), name(name) {}

  template <typename T>
  void operator() (T& param) { s(param, name); }

  CryptoNote::ISerializer& s;
  std::string name;
};

void getVariantValue(CryptoNote::ISerializer& serializer, uint8_t tag, CryptoNote::TransactionInput& in) {
  switch(tag) {
  case 0xff: {
    CryptoNote::BaseInput v;
    serializer(v, "value");
    in = v;
    break;
  }
  case 0x2: {
    CryptoNote::KeyInput v;
    serializer(v, "value");
    in = v;
    break;
  }
  case 0x3: {
    CryptoNote::MultisignatureInput v;
    serializer(v, "value");
    in = v;
    break;
  }
  case 0x4: {
    CryptoNote::TransactionInputCommitmentSpend v;
    serializer(v, "value");
    in = v;
    break;
  }
  case 0x5: {
    CryptoNote::TransactionInputUnified v;
    serializer(v, "value");
    in = v;
    break;
  }
  case 0x8: {
    CryptoNote::TransactionInputCommitmentTransfer v;
    serializer(v, "value");
    in = v;
    break;
  }
  case 0x6: {
    CryptoNote::TransactionInputSwapEscrow v;
    serializer(v, "value");
    in = v;
    break;
  }
  case 0x9: {
    CryptoNote::TransactionInputSwapNoteRefund v;
    serializer(v, "value");
    in = v;
    break;
  }
  default:
    throw std::runtime_error("Unknown variant tag");
  }
}

void getVariantValue(CryptoNote::ISerializer& serializer, uint8_t tag, CryptoNote::TransactionOutputTarget& out) {
  switch(tag) {
  case 0x2: {
    CryptoNote::KeyOutput v;
    serializer(v, "data");
    out = v;
    break;
  }
  case 0x3: {
    CryptoNote::MultisignatureOutput v;
    serializer(v, "data");
    out = v;
    break;
  }
  case 0x4: {
    CryptoNote::TransactionOutputCommitment v;
    serializer(v, "data");
    out = v;
    break;
  }
  case 0x5: {
    CryptoNote::TransactionOutputUnified v;
    serializer(v, "data");
    out = v;
    break;
  }
  case 0x6: {
    CryptoNote::TransactionOutputOrder v;
    serializer(v, "data");
    out = v;
    break;
  }
  case 0x7: {
    CryptoNote::TransactionOutputSwapEscrow v;
    serializer(v, "data");
    out = v;
    break;
  }
  case 0x8: {
    CryptoNote::TransactionOutputNote v;
    serializer(v, "data");
    out = v;
    break;
  }
  default:
    throw std::runtime_error("Unknown variant tag");
  }
}

template <typename T>
bool serializePod(T& v, Common::StringView name, CryptoNote::ISerializer& serializer) {
  return serializer.binary(&v, sizeof(v), name);
}

bool serializeVarintVector(std::vector<uint32_t>& vector, CryptoNote::ISerializer& serializer, Common::StringView name) {
  size_t size = vector.size();

  if (!serializer.beginArray(size, name)) {
    vector.clear();
    return false;
  }

  serializeArrayItems(vector, size, serializer);

  serializer.endArray();
  return true;
}

}

namespace Crypto {

bool serialize(PublicKey& pubKey, Common::StringView name, CryptoNote::ISerializer& serializer) {
  return serializePod(pubKey, name, serializer);
}

bool serialize(SecretKey& secKey, Common::StringView name, CryptoNote::ISerializer& serializer) {
  return serializePod(secKey, name, serializer);
}

bool serialize(Hash& h, Common::StringView name, CryptoNote::ISerializer& serializer) {
  return serializePod(h, name, serializer);
}

bool serialize(KeyImage& keyImage, Common::StringView name, CryptoNote::ISerializer& serializer) {
  return serializePod(keyImage, name, serializer);
}

bool serialize(chacha8_iv &chacha8, Common::StringView name, CryptoNote::ISerializer &serializer)
{
  return serializePod(chacha8, name, serializer);
}

bool serialize(Signature& sig, Common::StringView name, CryptoNote::ISerializer& serializer) {
  return serializePod(sig, name, serializer);
}

bool serialize(EllipticCurveScalar& ecScalar, Common::StringView name, CryptoNote::ISerializer& serializer) {
  return serializePod(ecScalar, name, serializer);
}

bool serialize(EllipticCurvePoint& ecPoint, Common::StringView name, CryptoNote::ISerializer& serializer) {
  return serializePod(ecPoint, name, serializer);
}

bool serialize(MembershipProof& proof, Common::StringView name, CryptoNote::ISerializer& serializer) {
  return serializePod(proof, name, serializer);
}

}

namespace CryptoNote {

void serialize(TransactionPrefix& txP, ISerializer& serializer) {
  serializer(txP.version, "version");

  if (TRANSACTION_VERSION_2 < txP.version) {
    throw std::runtime_error("Wrong transaction version");
  }

  serializer(txP.unlockTime, "unlock_time");
  serializer(txP.inputs, "vin");
  serializer(txP.outputs, "vout");
  serializeAsBinary(txP.extra, "extra", serializer);
}

void serialize(Transaction& tx, ISerializer& serializer) {
  serialize(static_cast<TransactionPrefix&>(tx), serializer);

  size_t sigSize = tx.inputs.size();
  //TODO: make arrays without sizes
//  serializer.beginArray(sigSize, "signatures");

  if (serializer.type() == ISerializer::INPUT) {
    tx.signatures.resize(sigSize);
  }

  bool signaturesNotExpected = tx.signatures.empty();
  if (!signaturesNotExpected && tx.inputs.size() != tx.signatures.size()) {
    throw std::runtime_error("Serialization error: unexpected signatures size");
  }

  for (size_t i = 0; i < tx.inputs.size(); ++i) {
    size_t signatureSize = getSignaturesCount(tx.inputs[i]);
    if (signaturesNotExpected) {
      if (signatureSize == 0) {
        continue;
      } else {
        throw std::runtime_error("Serialization error: signatures are not expected");
      }
    }

    if (serializer.type() == ISerializer::OUTPUT) {
      if (signatureSize != tx.signatures[i].size()) {
        throw std::runtime_error("Serialization error: unexpected signatures size");
      }

      for (Crypto::Signature& sig : tx.signatures[i]) {
        serializePod(sig, "", serializer);
      }

    } else {
      std::vector<Crypto::Signature> signatures;
      signatures.reserve(std::min(signatureSize, preallocatedElements<Crypto::Signature>()));
      for (size_t signatureIndex = 0; signatureIndex < signatureSize; ++signatureIndex) {
        Common::growCapacityTowards(signatures, signatureSize, preallocatedElements<Crypto::Signature>());
        signatures.emplace_back();
        serializePod(signatures.back(), "", serializer);
      }

      tx.signatures[i] = std::move(signatures);
    }
  }
//  serializer.endArray();
}

void serialize(TransactionInput& in, ISerializer& serializer) {
  if (serializer.type() == ISerializer::OUTPUT) {
    BinaryVariantTagGetter tagGetter;
    uint8_t tag = boost::apply_visitor(tagGetter, in);
    serializer.binary(&tag, sizeof(tag), "type");

    VariantSerializer visitor(serializer, "value");
    boost::apply_visitor(visitor, in);
  } else {
    uint8_t tag;
    serializer.binary(&tag, sizeof(tag), "type");

    getVariantValue(serializer, tag, in);
  }
}

void serialize(BaseInput& gen, ISerializer& serializer) {
  serializer(gen.blockIndex, "height");
}

void serialize(KeyInput& key, ISerializer& serializer) {
  serializer(key.amount, "amount");
  serializeVarintVector(key.outputIndexes, serializer, "key_offsets");
  serializer(key.keyImage, "k_image");
}

void serialize(MultisignatureInput& multisignature, ISerializer& serializer) {
  serializer(multisignature.amount, "amount");
  serializer(multisignature.signatureCount, "signatures");
  serializer(multisignature.outputIndex, "outputIndex");
  serializer(multisignature.term, "term");
}


void serialize(TransactionInputs & inputs, ISerializer & serializer) {
  serializer(inputs, "vin");
}


void serialize(TransactionOutput& output, ISerializer& serializer) {
  serializer(output.amount, "amount");
  serializer(output.target, "target");
}

void serialize(TransactionOutputTarget& output, ISerializer& serializer) {
  if (serializer.type() == ISerializer::OUTPUT) {
    BinaryVariantTagGetter tagGetter;
    uint8_t tag = boost::apply_visitor(tagGetter, output);
    serializer.binary(&tag, sizeof(tag), "type");

    VariantSerializer visitor(serializer, "data");
    boost::apply_visitor(visitor, output);
  } else {
    uint8_t tag;
    serializer.binary(&tag, sizeof(tag), "type");

    getVariantValue(serializer, tag, output);
  }
}

void serialize(KeyOutput& key, ISerializer& serializer) {
  serializer(key.key, "key");
}

void serialize(MultisignatureOutput& multisignature, ISerializer& serializer) {
  serializer(multisignature.keys, "keys");
  serializer(multisignature.requiredSignatureCount, "required_signatures");
  serializer(multisignature.term, "term");
}

void serialize(TransactionInputCommitmentSpend& in, ISerializer& serializer) {
  serializer(in.amount, "amount");
  serializeVarintVector(in.outputIndexes, serializer, "key_offsets");
  serializer(in.keyImage, "k_image");
  serializer(in.claimedInterest, "claimed_interest");
}

void serialize(TransactionInputCommitmentTransfer& in, ISerializer& serializer) {
  serializer(in.amount, "amount");
  serializeVarintVector(in.outputIndexes, serializer, "key_offsets");
  serializer(in.keyImage, "k_image");
  serializer(in.newTerm, "new_term");
}

void serialize(TransactionOutputCommitment& out, ISerializer& serializer) {
  serializer(out.commitKey, "key");
  serializer(out.term, "term");
  serializePod(out.amountCommitment, "amount_commitment", serializer);
  serializePod(out.amountProof,      "amount_proof",      serializer);
}

void serialize(TransactionOutputNote& out, ISerializer& serializer) {
  serializer.binary(&out.scheme, sizeof(out.scheme), "scheme");
  if (serializer.type() == ISerializer::INPUT && !Crypto::isKnownSignatureScheme(out.scheme)) {
    throw std::runtime_error("Unknown output scheme");
  }
  serializer(out.key, "key");
  serializer(out.term, "term");
}

void serialize(TransactionOutputUnified& out, ISerializer& serializer) {
  serializer(out.key, "key");
  serializer(out.term, "term");
  serializePod(out.commitment, "commitment", serializer);
  serializePod(out.proof,      "proof",      serializer);
}

void serialize(TransactionOutputOrder& out, ISerializer& serializer) {
  serializer(out.side, "side");
  serializer(out.price, "price");
  serializer(out.expiration, "expiration");
  serializer(out.spendKey, "spend_key");
  serializer(out.viewKey, "view_key");
}

void serialize(TransactionInputUnified& in, ISerializer& serializer) {
  serializeVarintVector(in.outputIndexes, serializer, "key_offsets");
  serializer(in.keyImage, "k_image");
  serializePod(in.pseudoCommitment, "pseudo_commitment", serializer);
  serializer(in.sigC0, "sig_c0");
}

void serialize(TransactionInputSwapEscrow& in, ISerializer& serializer) {
  serializer(in.amount, "amount");
  serializer(in.escrowTxId, "escrow_tx_id");
  serializer(in.escrowOutputIndex, "escrow_output_index");
  serializer(in.mode, "mode");
  serializer(in.keyImage, "k_image");
}

void serialize(SwapNoteKeyImageProof& proof, ISerializer& serializer) {
  serializer(proof.challenge, "challenge");
  serializer(proof.response, "response");
}

void serialize(TransactionInputSwapNoteRefund& in, ISerializer& serializer) {
  serializer(in.amount, "amount");
  serializer(in.fundingTxId, "funding_tx_id");
  serializer(in.outputIndex, "output_index");
  serializer(in.partyAKey, "party_a_key");
  serializer(in.partyBKey, "party_b_key");
  serializer.binary(&in.refundScheme, sizeof(in.refundScheme), "refund_scheme");
  if (serializer.type() == ISerializer::INPUT && !Crypto::isKnownSignatureScheme(in.refundScheme)) {
    throw std::runtime_error("Unknown refund scheme");
  }
  serializer(in.refundKey, "refund_key");
  serializer(in.refundHeight, "refund_height");
  serializer(in.noteIndex, "note_index");
  serializer(in.binding, "binding");
  serializer(in.keyImage, "k_image");
  serializer(in.partyAKeyImage, "party_a_k_image");
  serializer(in.partyBKeyImage, "party_b_k_image");
  serializer(in.partyAProof, "party_a_proof");
  serializer(in.partyBProof, "party_b_proof");
}

void serialize(TransactionOutputSwapEscrow& out, ISerializer& serializer) {
  serializer(out.claimKey, "claim_key");
  serializer(out.refundKey, "refund_key");
  serializer(out.adaptorPoint, "adaptor_point");
  serializer(out.refundTimeout, "refund_timeout");
}

void serialize(ParentBlockSerializer& pbs, ISerializer& serializer) {
  serializer(pbs.m_parentBlock.majorVersion, "majorVersion");

  serializer(pbs.m_parentBlock.minorVersion, "minorVersion");
  serializer(pbs.m_timestamp, "timestamp");
  serializer(pbs.m_parentBlock.previousBlockHash, "prevId");
  serializer.binary(&pbs.m_nonce, sizeof(pbs.m_nonce), "nonce");

  if (pbs.m_hashingSerialization) {
    Crypto::Hash minerTxHash;
    if (!getObjectHash(pbs.m_parentBlock.baseTransaction, minerTxHash)) {
      throw std::runtime_error("Get transaction hash error");
    }

    Crypto::Hash merkleRoot;
    Crypto::tree_hash_from_branch(pbs.m_parentBlock.baseTransactionBranch.data(), pbs.m_parentBlock.baseTransactionBranch.size(), minerTxHash, 0, merkleRoot);

    serializer(merkleRoot, "merkleRoot");
  }

  uint64_t txNum = static_cast<uint64_t>(pbs.m_parentBlock.transactionCount);
  serializer(txNum, "numberOfTransactions");
  pbs.m_parentBlock.transactionCount = static_cast<uint16_t>(txNum);
  if (pbs.m_parentBlock.transactionCount < 1) {
    throw std::runtime_error("Wrong transactions number");
  }

  if (pbs.m_headerOnly) {
    return;
  }

  size_t branchSize = Crypto::tree_depth(pbs.m_parentBlock.transactionCount);
  if (serializer.type() == ISerializer::OUTPUT) {
    if (pbs.m_parentBlock.baseTransactionBranch.size() != branchSize) {
      throw std::runtime_error("Wrong miner transaction branch size");
    }
  } else {
    pbs.m_parentBlock.baseTransactionBranch.resize(branchSize);
  }

//  serializer(m_parentBlock.baseTransactionBranch, "baseTransactionBranch");
  //TODO: Make arrays with computable size! This code won't work with json serialization!
  for (Crypto::Hash& hash: pbs.m_parentBlock.baseTransactionBranch) {
    serializer(hash, "");
  }

  serializer(pbs.m_parentBlock.baseTransaction, "minerTx");

  TransactionExtraMergeMiningTag mmTag;
  if (!getMergeMiningTagFromExtra(pbs.m_parentBlock.baseTransaction.extra, mmTag)) {
    throw std::runtime_error("Can't get extra merge mining tag");
  }

  if (mmTag.depth > 8 * sizeof(Crypto::Hash)) {
    throw std::runtime_error("Wrong merge mining tag depth");
  }

  if (serializer.type() == ISerializer::OUTPUT) {
    if (mmTag.depth != pbs.m_parentBlock.blockchainBranch.size()) {
      throw std::runtime_error("Blockchain branch size must be equal to merge mining tag depth");
    }
  } else {
    pbs.m_parentBlock.blockchainBranch.resize(mmTag.depth);
  }

//  serializer(m_parentBlock.blockchainBranch, "blockchainBranch");
  //TODO: Make arrays with computable size! This code won't work with json serialization!
  for (Crypto::Hash& hash: pbs.m_parentBlock.blockchainBranch) {
    serializer(hash, "");
  }
}

void serializeBlockHeader(BlockHeader& header, ISerializer& serializer) {
  serializer(header.majorVersion, "major_version");
  if (header.majorVersion > BLOCK_MAJOR_VERSION_13) {  // max: v11 hearth orderbook, v13 DIGM
    throw std::runtime_error("Wrong major version");
  }

  serializer(header.minorVersion, "minor_version");
  if (header.majorVersion == BLOCK_MAJOR_VERSION_1) {
    serializer(header.timestamp, "timestamp");
    serializer(header.previousBlockHash, "prev_id");
    serializer.binary(&header.nonce, sizeof(header.nonce), "nonce");
  } else if (header.majorVersion >= BLOCK_MAJOR_VERSION_2) {
    serializer(header.previousBlockHash, "prev_id");
  } else {
    throw std::runtime_error("Wrong major version");
  }
}

void serialize(BlockHeader& header, ISerializer& serializer) {
  serializeBlockHeader(header, serializer);
}

void serialize(Block& block, ISerializer& serializer) {
  serializeBlockHeader(block, serializer);

  if (block.majorVersion >= BLOCK_MAJOR_VERSION_2) {
    auto parentBlockSerializer = makeParentBlockSerializer(block, false, false);
    serializer(parentBlockSerializer, "parent_block");
  }

  serializer(block.baseTransaction, "miner_tx");
  serializer(block.transactionHashes, "tx_hashes");

  if (block.majorVersion >= BLOCK_MAJOR_VERSION_11) {
    serializer(block.orderbookClearingPrice, "orderbook_clearing_price");
    serializer(block.orderbookNumMatches, "orderbook_num_matches");
    serializer(block.orderbookDepthBidXfg, "orderbook_depth_bid");
    serializer(block.orderbookDepthAskXfg, "orderbook_depth_ask");
    serializer(block.hearthPoolRatio, "hearth_pool_ratio");
    serializer(block.hearthState, "hearth_state");
  }
}

void serialize(HearthState& state, ISerializer& serializer) {
  serializer(state.mintPrice, "mint_price");
  serializer(state.reserveXfg, "reserve_xfg");
  serializer(state.reserveHeat, "reserve_heat");
  serializer(state.clearingPrice, "clearing_price");
  serializer(state.hearthstoneCents, "hearthstone_cents");
  serializer(state.fciIndexCents, "fci_index_cents");
}

void serialize(AccountPublicAddress& address, ISerializer& serializer) {
  serializer(address.spendPublicKey, "m_spend_public_key");
  serializer(address.viewPublicKey, "m_view_public_key");
}

void serialize(AccountKeys& keys, ISerializer& s) {
  s(keys.address, "m_account_address");
  s(keys.spendSecretKey, "m_spend_secret_key");
  s(keys.viewSecretKey, "m_view_secret_key");
}

void doSerialize(TransactionExtraMergeMiningTag& tag, ISerializer& serializer) {
  uint64_t depth = static_cast<uint64_t>(tag.depth);
  serializer(depth, "depth");
  tag.depth = static_cast<size_t>(depth);
  serializer(tag.merkleRoot, "merkle_root");
}

void serialize(TransactionExtraMergeMiningTag& tag, ISerializer& serializer) {
  if (serializer.type() == ISerializer::OUTPUT) {
    std::string field;
    StringOutputStream os(field);
    BinaryOutputStreamSerializer output(os);
    doSerialize(tag, output);
    serializer(field, "");
  } else {
    std::string field;
    serializer(field, "");
    MemoryInputStream stream(field.data(), field.size());
    BinaryInputStreamSerializer input(stream);
    doSerialize(tag, input);
  }
}

void serialize(KeyPair& keyPair, ISerializer& serializer) {
  serializer(keyPair.secretKey, "secret_key");
  serializer(keyPair.publicKey, "public_key");
}


} //namespace CryptoNote
