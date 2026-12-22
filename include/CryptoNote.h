// Copyright (c) 2017-2025 Fuego Developers
// Copyright (c) 2020-2025 Elderfire Privacy Group
// Copyright (c) 2011-2017 The Cryptonote developers
//
// This file is part of Fuego.
//
// Fuego is free software distributed in the hope that it
// will be useful- but WITHOUT ANY WARRANTY; without even the
// implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
// PURPOSE. You are encouraged to redistribute it and/or modify it
// under the terms of the GNU General Public License v3 or later
// versions as published by the Free Software Foundation.
// You should receive a copy of the GNU General Public License
// along with Fuego. If not, see <https://www.gnu.org/licenses/>

#pragma once

#include <vector>
#include <boost/variant.hpp>
#include "CryptoTypes.h"

namespace CryptoNote {

struct BaseInput {
  uint32_t blockIndex;
};

struct KeyInput {
  uint64_t amount;
  std::vector<uint32_t> outputIndexes;
  Crypto::KeyImage keyImage;
};

struct MultisignatureInput {
  uint64_t amount;
  uint8_t signatureCount;
  uint32_t outputIndex;
  uint32_t term;
};

struct KeyOutput {
  Crypto::PublicKey key;
};

struct MultisignatureOutput {
  std::vector<Crypto::PublicKey> keys;
  uint8_t requiredSignatureCount;
  uint32_t term;
};

// v10+ ring-signature deposit output.
// Replaces MultisignatureOutput for ALL deposit types: COLD, HEAT burns.
// HEAT burns use throwaway commitKey (secret discarded) and never withdraw but
// serve as excellent decoys, bulking up decoy pool for COLD withdrawal rings.
// Ring selection draws from the global CommitmentIndex by amount —
// all commitment outputs of matching amount are eligible decoys regardless of term.
//
// Amount privacy (v10):
//   amountCommitment — Pedersen C = amount*H + amountMask*G (hides amount)
//   amountProof      — 1-of-4 OR proof: amount ∈ {TIER_0, TIER_1, TIER_2, TIER_3}
//
// Term remains visible as required for node-enforced timelock
struct TransactionOutputCommitment {
  Crypto::PublicKey commitKey{};                // ring-sig spend key
  uint32_t term = 0;                            // lock term in blocks (visible — enforces timelock)
  Crypto::EllipticCurvePoint amountCommitment{}; // C = amount*H + amountMask*G
  Crypto::MembershipProof    amountProof{};     // proves amount ∈ {TIER_0..TIER_3}
};

// v11+ output of HEAT notes, CDs, LP shares and pool markers. No amount commitment and no
// proof: every serialized byte is a field the builder set. `scheme` names the signature
// scheme that authorizes a spend of `key`.
struct TransactionOutputNote {
  uint8_t scheme = Crypto::SIGNATURE_SCHEME_ED25519;
  Crypto::PublicKey key{};
  uint32_t term = 0;
};

// v10+ ring-signature withdrawal input.
// Replaces MultisignatureInput for COLD withdrawals.
// outputIndexes are GLOBAL commitment output indices (like KeyInput for key outputs).
struct TransactionInputCommitmentSpend {
  uint64_t amount;                      // must match referenced commitment output amount
  std::vector<uint32_t> outputIndexes;  // ring: global commitment output indices (relative offsets, decoded absolute on verify)
  Crypto::KeyImage keyImage;            // H_p(commitKey) * keyScalar — double-spend prevention via m_spent_keys
  uint64_t claimedInterest = 0;         // declared interest from fee pool (0 for pre-activation)
};

// v11+ commitment deposit transfer — transfers CD ownership without redeeming.
// Ring signature proves spend authority, key image prevents double-transfer.
// Does NOT require maturity — the CD stays locked with remaining term.
// Must produce exactly one TransactionOutputCommitment at the same amount.
struct TransactionInputCommitmentTransfer {
  uint64_t amount;                      // must match referenced CD amount
  std::vector<uint32_t> outputIndexes;  // ring: global commitment output indices (relative offsets)
  Crypto::KeyImage keyImage;            // H_p(commitKey) * keyScalar
  uint32_t newTerm;                     // new CD's term (spender-declared, >= 1)
};

// v13+ orderbook limit order output.
// Stores a locked order on the orderbook as a UTXO.
// spend_key/view_key: sender's keys for stealth remainder returns on partial fills.
struct TransactionOutputOrder {
  uint8_t side;              // 0 = BUY_XFG (pay HEAT, receive XFG), 1 = SELL_XFG (pay XFG, receive HEAT)
  uint64_t price;            // XFG/HEAT ratio × 10^8
  uint32_t expiration;       // block height after which unfilled remainder auto-returns
  Crypto::PublicKey spendKey;
  Crypto::PublicKey viewKey;
};

// v12+ (SILENTFIRE) unified output — replaces KeyOutput + TransactionOutputCommitment.
// ALL v12+ transaction outputs (transfers, deposits, burns) use this type.
// Amount hidden in Pedersen commitment; denomination proved by 1-of-N membership proof.
// term=0: regular transfer. term>0: locked deposit (blocks).
// TransactionOutput.amount is 0 on the wire for this type (amount is in commitment).
struct TransactionOutputUnified {
  Crypto::PublicKey key;                    // stealth address (regular) or commitKey (deposit)
  uint32_t term;                            // 0 = regular transfer, >0 = deposit lock (blocks)
  Crypto::EllipticCurvePoint commitment;    // C = amount*H + mask*G
  Crypto::MembershipProof proof;            // 1-of-N: amount is a valid denomination
};

// v12+ (SILENTFIRE) unified input — replaces KeyInput + TransactionInputCommitmentSpend.
// ALL v12+ inputs (transfers, deposit withdrawals) use this type.
// Amount hidden; MLSAG proves spend authority + commitment balance.
// MLSAG response scalars stored in tx.signatures[input_idx]:
//   signatures[input_idx][j] = {s[j][0], s[j][1]} for ring member j
//   (each 64-byte Signature packs both layer responses for one ring member)
struct TransactionInputUnified {
  std::vector<uint32_t> outputIndexes;              // global ring (relative offsets)
  Crypto::KeyImage keyImage;                         // double-spend prevention
  Crypto::EllipticCurvePoint pseudoCommitment;       // C_pseudo for MLSAG balance
  Crypto::EllipticCurveScalar sigC0;                 // MLSAG initial challenge scalar
};

// v11+ (HEATWAVE) atomic-swap escrow output.
//
// Fixes the legacy cooperative-only escrow (C2: no unilateral refund).
// Spending is split into two time-gated paths:
//   claim  — valid only BEFORE refundTimeout: signature under claimKey
//            (the MuSig2 aggregate of both swap parties; the completed
//            adaptor aggregate verifies as a plain Schnorr sig).
//   refund — valid only AT/AFTER refundTimeout: signature under refundKey
//            (the maker's key alone; no peer cooperation required).
// Both paths spend the same output; the chain marks the output used on
// either spend, so claim-then-refund and refund-then-claim double spends
// are impossible regardless of key-image differences.
struct TransactionOutputSwapEscrow {
  Crypto::PublicKey claimKey;      // MuSig2 aggregate pubkey (joint key)
  Crypto::PublicKey refundKey;     // maker's refund pubkey
  Crypto::PublicKey adaptorPoint;  // T = t*G — the claim challenge commits R_agg + T
  uint32_t refundTimeout;          // absolute block height; refund valid after
};

// v11+ (HEATWAVE) atomic-swap escrow spend input.
// References the funding transaction and output index directly (no decoy
// ring — the escrow key is a one-time joint key, so mixing adds nothing).
struct TransactionInputSwapEscrow {
  uint64_t amount;             // must equal the referenced output amount
  Crypto::Hash escrowTxId;     // funding transaction hash
  uint16_t escrowOutputIndex;  // output index within the funding transaction
  uint8_t mode;                // 0 = claim, 1 = refund
  Crypto::KeyImage keyImage;   // deterministic per (escrowTxId, index, mode):
                               // pool-level double-spend marker
};

struct SwapNoteKeyImageProof {
  Crypto::EllipticCurveScalar challenge;
  Crypto::EllipticCurveScalar response;
};

// v11+ unilateral refund of one escrow note. The note is a plain KeyOutput whose key
// is J + tau*G, J = partyAKey + partyBKey, tau committing to (refundKey, refundHeight,
// binding, noteIndex, amount). Once refundHeight is reached the refund key alone signs;
// keyImage = partyAKeyImage + partyBKeyImage is the note's ordinary key image, shared
// with every ring spend of the same note.
struct TransactionInputSwapNoteRefund {
  uint64_t amount;
  Crypto::Hash fundingTxId;
  uint32_t outputIndex;
  Crypto::PublicKey partyAKey;
  Crypto::PublicKey partyBKey;
  uint8_t refundScheme = Crypto::SIGNATURE_SCHEME_ED25519;
  Crypto::PublicKey refundKey;
  uint32_t refundHeight;
  uint32_t noteIndex;
  Crypto::Hash binding;
  Crypto::KeyImage keyImage;
  Crypto::KeyImage partyAKeyImage;
  Crypto::KeyImage partyBKeyImage;
  SwapNoteKeyImageProof partyAProof;
  SwapNoteKeyImageProof partyBProof;
};

typedef boost::variant<BaseInput, KeyInput, MultisignatureInput, TransactionInputCommitmentSpend, TransactionInputCommitmentTransfer, TransactionInputUnified, TransactionInputSwapEscrow, TransactionInputSwapNoteRefund> TransactionInput;

typedef boost::variant<KeyOutput, MultisignatureOutput, TransactionOutputCommitment, TransactionOutputUnified, TransactionOutputOrder, TransactionOutputSwapEscrow, TransactionOutputNote> TransactionOutputTarget;

struct TransactionOutput {
  uint64_t amount;
  TransactionOutputTarget target;
};

using TransactionInputs = std::vector<TransactionInput>;

struct TransactionPrefix {
  uint8_t version;
  uint64_t unlockTime;
  TransactionInputs inputs;
  std::vector<TransactionOutput> outputs;
  std::vector<uint8_t> extra;
};

struct Transaction : public TransactionPrefix {
  std::vector<std::vector<Crypto::Signature>> signatures;
};

struct ParentBlock {
  uint8_t majorVersion;
  uint8_t minorVersion;
  Crypto::Hash previousBlockHash;
  uint16_t transactionCount;
  std::vector<Crypto::Hash> baseTransactionBranch;
  Transaction baseTransaction;
  std::vector<Crypto::Hash> blockchainBranch;
};

struct BlockHeader {
  uint8_t majorVersion;
  uint8_t minorVersion;
  uint32_t nonce;
  uint64_t timestamp;
  Crypto::Hash previousBlockHash;
};

// Hearth state as the parent block left it. From v11 its hash is part of the
// block hashing blob, so proof of work commits to it and anyone holding the
// block can check these values without replaying the chain. Prices are HEAT
// atomics per XFG atomic × COIN.
struct HearthState {
  uint64_t mintPrice = 0;        // the oracle price this block's mints and fee conversions use
  uint64_t reserveXfg = 0;
  uint64_t reserveHeat = 0;
  uint64_t clearingPrice = 0;    // last call-auction clearing price
  uint64_t hearthstoneCents = 0; // HEAT reference (FCI, re-based each quarter)
  uint64_t fciIndexCents = 0;
  bool operator==(const HearthState& o) const {
    return mintPrice == o.mintPrice && reserveXfg == o.reserveXfg && reserveHeat == o.reserveHeat &&
           clearingPrice == o.clearingPrice && hearthstoneCents == o.hearthstoneCents &&
           fciIndexCents == o.fciIndexCents;
  }
  bool operator!=(const HearthState& o) const { return !(*this == o); }
};

struct Block : public BlockHeader {
  ParentBlock parentBlock;
  Transaction baseTransaction;
  std::vector<Crypto::Hash> transactionHashes;
  // v13+ orderbook state (serialized only when majorVersion >= 13)
  uint64_t orderbookClearingPrice;
  uint32_t orderbookNumMatches;
  uint32_t orderbookDepthBidXfg;
  uint32_t orderbookDepthAskXfg;
  uint64_t hearthPoolRatio;
  HearthState hearthState;  // v11+
};

struct AccountPublicAddress {
  Crypto::PublicKey spendPublicKey;
  Crypto::PublicKey viewPublicKey;
};

struct AccountKeys {
  AccountPublicAddress address;
  Crypto::SecretKey spendSecretKey;
  Crypto::SecretKey viewSecretKey;
};

struct KeyPair {
  Crypto::PublicKey publicKey;
  Crypto::SecretKey secretKey;
};

using BinaryArray = std::vector<uint8_t>;

}
