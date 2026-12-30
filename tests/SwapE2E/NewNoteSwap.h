#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "ScriptedChain.h"
#include "SwapDaemon/SwapStateMachine.h"
#include "crypto/crypto.h"

namespace XfgSwap {

struct NewNoteSwap {
  std::string swapId;
  uint64_t xfgAmount = 0;
  uint32_t xfgRefundHeight = 0;
  uint64_t counterSeconds = 0;
  uint16_t buyerPeerPort = 0;
  uint16_t sellerPeerPort = 0;
};

// The two records of one swap: the buyer's, then the seller's.
inline std::array<SwapStateMachine, 2> newNoteSwapRecords(const NewNoteSwap& swap) {
  Crypto::PublicKey keys[2];
  Crypto::SecretKey secrets[2];
  for (int i = 0; i < 2; ++i) Crypto::generate_keys(keys[i], secrets[i]);
  std::array<SwapStateMachine, 2> records;
  for (int i = 0; i < 2; ++i) {
    SwapParams& params = records[i].params();
    params.swapId = swap.swapId;
    params.pair = SwapPair::ETH;
    params.role = i == 0 ? SwapRole::ALICE : SwapRole::BOB;
    params.xfgAmount = swap.xfgAmount;
    params.ctrAmount = kCounterAmount;
    params.lockType = SwapLockType::PTLC;
    params.escrowFormat = EscrowFormat::NOTE_SPLIT;
    params.ourSwapPubKey = keys[i];
    params.ourSwapSecKey = secrets[i];
    params.expectedPeerSwapPubKey = keys[1 - i];
    params.xfgTimeoutHeight = swap.xfgRefundHeight;
    params.ctrDeadline = kCounterHeight + swap.counterSeconds;
    params.peerEndpoint = "127.0.0.1:" + std::to_string(i == 0 ? swap.sellerPeerPort : swap.buyerPeerPort);
  }
  return records;
}

}  // namespace XfgSwap
