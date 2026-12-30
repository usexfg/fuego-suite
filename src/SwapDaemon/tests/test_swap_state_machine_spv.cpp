// Copyright (c) 2017-2026 Fuego Developers
//
// Tests for ADAPTOR_WAITING_SPV / ADAPTOR_SECRET_CONFIRMED_SPV state transitions.

#include <iostream>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include "SwapDaemon/SwapLock.h"
#include "Common/JsonValue.h"
#include "SwapDaemon/SwapDatabase.h"
#include "SwapDaemon/SwapTypes.h"
#include "SwapDaemon/SwapStateMachine.h"
#include "SwapDaemon/SwapDaemon.h"
#include "SwapDaemon/RpcServer.h"
#include "SwapDaemon/IChainClient.h"
#include "SwapDaemon/AdaptorSwap.h"
#include "SwapDaemon/SwapPeerProtocol.h"
#include "Logging/ConsoleLogger.h"
#include <HTTP/httplib.h>

using namespace XfgSwap;

namespace XfgSwap {
struct SwapDaemonTestAccess {
  static bool handlePeerMessage(SwapDaemon& daemon, const PeerMessage& message) {
    return daemon.handlePeerMessage(message);
  }
  static bool preparePeerIdentity(SwapParams& params) {
    return SwapDaemon::preparePeerIdentity(params);
  }
  static void registerChain(SwapDaemon& daemon, SwapPair pair, std::unique_ptr<IChainClient> client) {
    daemon.m_chainRegistry.registerChain(pair, std::move(client));
  }
  static bool handleCtrLocked(SwapDaemon& daemon, SwapStateMachine& sm) { return daemon.handleCtrLocked(sm); }
  static bool handleWaitingSpv(SwapDaemon& daemon, SwapStateMachine& sm) { return daemon.handleWaitingSpv(sm); }
  static bool handlePreSigsReady(SwapDaemon& daemon, SwapStateMachine& sm) { return daemon.handlePreSigsReady(sm); }
  static void resendRevertedClaim(SwapDaemon& daemon, SwapStateMachine& sm, IChainClient* client) {
    daemon.resendRevertedClaim(sm, client);
  }
  static void ageNotice(SwapDaemon& daemon, const std::string& key) {
    daemon.m_said.at(key).second -= std::chrono::hours(2);
  }
  static void ageUnsavedClaim(SwapDaemon& daemon, const std::string& swapId) {
    daemon.m_unsavedClaimSentAt.at(swapId) -= std::chrono::seconds(181);
  }
  static void applyUnsavedClaim(SwapDaemon& daemon, SwapStateMachine& sm) { daemon.applyUnsavedClaim(sm); }
  static void withdrawClaimThatNeverLeft(SwapDaemon& daemon, SwapStateMachine& sm) {
    daemon.withdrawClaimThatNeverLeft(sm);
  }
  static bool allowUnsavedClaim(SwapDaemon& daemon, SwapStateMachine& sm) { return daemon.allowUnsavedClaim(sm); }
  static void keepClaimAlive(SwapDaemon& daemon, SwapStateMachine& sm, IChainClient* client) {
    daemon.keepClaimAlive(sm, client);
  }
  static void replaceStalledClaim(SwapDaemon& daemon, SwapStateMachine& sm, IChainClient* client) {
    daemon.replaceStalledClaim(sm, client);
  }
  static void recoverSwaps(SwapDaemon& daemon, uint32_t height) { daemon.recoverSwaps(height); }
  static void shortGuardPatience(SwapDaemon& daemon) {
    daemon.m_saleMutex.setPatience(std::chrono::milliseconds(200));
    daemon.m_swapMutex.setPatience(std::chrono::milliseconds(200));
  }
  static void processNoteSwap(SwapDaemon& daemon, SwapStateMachine& sm, uint32_t height) {
    daemon.processNoteSwap(sm, height);
  }
};
struct RpcServerTestAccess {
  static std::string dispatch(RpcServer& server, const std::string& request) {
    return server.dispatch(request);
  }

  static bool authorize(const RpcServer& server, const httplib::Request& request) {
    return server.authorize(request);
  }
};
}

static bool test_spv_waiting_to_confirmed() {
  std::cout << "  test_spv_waiting_to_confirmed... ";

  SwapParams params;
  params.swapId = "test01";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.requiredConfirmations = 6;

  SwapStateMachine sm(params);
  // Fast-forward to ADAPTOR_SECRET_REVEALED (14)
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
  sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
  sm.transition(SwapState::ADAPTOR_SECRET_REVEALED);

  // Transition to ADAPTOR_WAITING_SPV
  if (!sm.transition(SwapState::ADAPTOR_WAITING_SPV)) {
    std::cout << "FAIL: cannot transition to ADAPTOR_WAITING_SPV\n";
    return false;
  }
  if (sm.currentState() != SwapState::ADAPTOR_WAITING_SPV) {
    std::cout << "FAIL: state is not ADAPTOR_WAITING_SPV\n";
    return false;
  }

  // Transition to ADAPTOR_SECRET_CONFIRMED_SPV (simulating SPV confirmed)
  if (!sm.transition(SwapState::ADAPTOR_SECRET_CONFIRMED_SPV)) {
    std::cout << "FAIL: cannot transition to ADAPTOR_SECRET_CONFIRMED_SPV\n";
    return false;
  }
  if (sm.currentState() != SwapState::ADAPTOR_SECRET_CONFIRMED_SPV) {
    std::cout << "FAIL: state is not ADAPTOR_SECRET_CONFIRMED_SPV\n";
    return false;
  }

  // Transition to ADAPTOR_XFG_SPENT (terminal)
  if (!sm.transition(SwapState::ADAPTOR_XFG_SPENT)) {
    std::cout << "FAIL: cannot transition to ADAPTOR_XFG_SPENT\n";
    return false;
  }
  if (!sm.isTerminal()) {
    std::cout << "FAIL: ADAPTOR_XFG_SPENT should be terminal\n";
    return false;
  }

  std::cout << "PASS\n";
  return true;
}

static bool test_spv_waiting_stays_on_retry() {
  std::cout << "  test_spv_waiting_stays_on_retry... ";

  SwapParams params;
  params.swapId = "test02";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.requiredConfirmations = 6;

  SwapStateMachine sm(params);
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
  sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
  sm.transition(SwapState::ADAPTOR_SECRET_REVEALED);
  sm.transition(SwapState::ADAPTOR_WAITING_SPV);

  // Cannot transition back to ADAPTOR_WAITING_SPV (same state)
  if (sm.transition(SwapState::ADAPTOR_WAITING_SPV)) {
    std::cout << "FAIL: should not be able to transition to same state\n";
    return false;
  }

  // State should remain ADAPTOR_WAITING_SPV
  if (sm.currentState() != SwapState::ADAPTOR_WAITING_SPV) {
    std::cout << "FAIL: state changed unexpectedly\n";
    return false;
  }

  std::cout << "PASS\n";
  return true;
}

static bool test_spv_waiting_to_refunded() {
  std::cout << "  test_spv_waiting_to_refunded... ";

  SwapParams params;
  params.swapId = "test03";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.xfgTimeoutHeight = 100;
  params.requiredConfirmations = 6;

  SwapStateMachine sm(params);
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
  sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
  sm.transition(SwapState::ADAPTOR_SECRET_REVEALED);
  sm.transition(SwapState::ADAPTOR_WAITING_SPV);

  // Timeout: transition to ADAPTOR_REFUNDED with sufficient height
  if (!sm.transition(SwapState::ADAPTOR_REFUNDED, 200)) {
    std::cout << "FAIL: cannot transition to ADAPTOR_REFUNDED\n";
    return false;
  }
  if (sm.currentState() != SwapState::ADAPTOR_REFUNDED) {
    std::cout << "FAIL: state is not ADAPTOR_REFUNDED\n";
    return false;
  }

  std::cout << "PASS\n";
  return true;
}

static bool test_spv_waiting_to_failed() {
  std::cout << "  test_spv_waiting_to_failed... ";

  SwapParams params;
  params.swapId = "test04";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.requiredConfirmations = 6;

  SwapStateMachine sm(params);
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
  sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
  sm.transition(SwapState::ADAPTOR_SECRET_REVEALED);
  sm.transition(SwapState::ADAPTOR_WAITING_SPV);

  if (!sm.transition(SwapState::FAILED)) {
    std::cout << "FAIL: cannot transition to FAILED\n";
    return false;
  }
  if (sm.currentState() != SwapState::FAILED) {
    std::cout << "FAIL: state is not FAILED\n";
    return false;
  }

  std::cout << "PASS\n";
  return true;
}

static bool test_secret_revealed_can_skip_spv() {
  std::cout << "  test_secret_revealed_can_skip_spv... ";

  SwapParams params;
  params.swapId = "test05";
  params.pair = SwapPair::SOL;  // SPV not available for SOL
  params.role = SwapRole::BOB;
  params.requiredConfirmations = 6;

  SwapStateMachine sm(params);
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
  sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
  sm.transition(SwapState::ADAPTOR_SECRET_REVEALED);

  // Can go directly to ADAPTOR_XFG_SPENT (skip SPV)
  if (!sm.transition(SwapState::ADAPTOR_XFG_SPENT)) {
    std::cout << "FAIL: cannot skip SPV and go to ADAPTOR_XFG_SPENT\n";
    return false;
  }
  if (sm.currentState() != SwapState::ADAPTOR_XFG_SPENT) {
    std::cout << "FAIL: state is not ADAPTOR_XFG_SPENT\n";
    return false;
  }

  std::cout << "PASS\n";
  return true;
}

static bool test_confirmed_spv_to_xfg_spent() {
  std::cout << "  test_confirmed_spv_to_xfg_spent... ";

  SwapParams params;
  params.swapId = "test06";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.requiredConfirmations = 6;

  SwapStateMachine sm(params);
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
  sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
  sm.transition(SwapState::ADAPTOR_SECRET_REVEALED);
  sm.transition(SwapState::ADAPTOR_WAITING_SPV);
  sm.transition(SwapState::ADAPTOR_SECRET_CONFIRMED_SPV);

  if (!sm.transition(SwapState::ADAPTOR_XFG_SPENT)) {
    std::cout << "FAIL: cannot transition to ADAPTOR_XFG_SPENT\n";
    return false;
  }
  if (sm.currentState() != SwapState::ADAPTOR_XFG_SPENT) {
    std::cout << "FAIL: state is not ADAPTOR_XFG_SPENT\n";
    return false;
  }

  std::cout << "PASS\n";
  return true;
}

static bool test_confirmed_spv_to_refunded() {
  std::cout << "  test_confirmed_spv_to_refunded... ";

  SwapParams params;
  params.swapId = "test07";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.xfgTimeoutHeight = 100;
  params.requiredConfirmations = 6;

  SwapStateMachine sm(params);
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
  sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
  sm.transition(SwapState::ADAPTOR_SECRET_REVEALED);
  sm.transition(SwapState::ADAPTOR_WAITING_SPV);
  sm.transition(SwapState::ADAPTOR_SECRET_CONFIRMED_SPV);

  if (!sm.transition(SwapState::ADAPTOR_REFUNDED, 200)) {
    std::cout << "FAIL: cannot transition to ADAPTOR_REFUNDED\n";
    return false;
  }
  if (sm.currentState() != SwapState::ADAPTOR_REFUNDED) {
    std::cout << "FAIL: state is not ADAPTOR_REFUNDED\n";
    return false;
  }

  std::cout << "PASS\n";
  return true;
}

static bool test_invalid_transitions() {
  std::cout << "  test_invalid_transitions... ";

  SwapParams params;
  params.swapId = "test08";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.requiredConfirmations = 6;

  // Cannot go to ADAPTOR_WAITING_SPV from ADAPTOR_ESCROW_FUNDED
  {
    SwapStateMachine sm(params);
    sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
    sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
    if (sm.transition(SwapState::ADAPTOR_WAITING_SPV)) {
      std::cout << "FAIL: ADAPTOR_ESCROW_FUNDED -> ADAPTOR_WAITING_SPV should be invalid\n";
      return false;
    }
  }

  // Cannot go to ADAPTOR_SECRET_CONFIRMED_SPV from ADAPTOR_SECRET_REVEALED
  {
    SwapStateMachine sm(params);
    sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
    sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
    sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
    sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
    sm.transition(SwapState::ADAPTOR_SECRET_REVEALED);
    if (sm.transition(SwapState::ADAPTOR_SECRET_CONFIRMED_SPV)) {
      std::cout << "FAIL: ADAPTOR_SECRET_REVEALED -> ADAPTOR_SECRET_CONFIRMED_SPV should be invalid\n";
      return false;
    }
  }

  std::cout << "PASS\n";
  return true;
}

static bool test_state_string_mapping() {
  std::cout << "  test_state_string_mapping... ";

  if (std::strcmp(swapStateToString(SwapState::ADAPTOR_WAITING_SPV), "ADAPTOR_WAITING_SPV") != 0) {
    std::cout << "FAIL: ADAPTOR_WAITING_SPV string mismatch\n";
    return false;
  }
  if (std::strcmp(swapStateToString(SwapState::ADAPTOR_SECRET_CONFIRMED_SPV), "ADAPTOR_SECRET_CONFIRMED_SPV") != 0) {
    std::cout << "FAIL: ADAPTOR_SECRET_CONFIRMED_SPV string mismatch\n";
    return false;
  }

  std::cout << "PASS\n";
  return true;
}

static bool test_serialization_roundtrip() {
  std::cout << "  test_serialization_roundtrip... ";
  // Fail-closed serialize: live secrets require an encryption key.

  SwapParams params{};
  params.swapId = "test_serial";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.ctrAmount = AtomicAmount(100) * 1000000000000000000ULL;
  params.requiredConfirmations = 6;
  params.useSpvVerification = true;
  params.ctrClaimAttempted = true;
  params.ctrClaimTxId = "claim-tx";
  params.ctrRefundAttempted = true;
  params.ctrRefundSubmitted = true;
  params.ctrRefundOnChain = true;
  params.ctrRefundAttemptedAt = 123456;
  params.ctrRefundTxId = "refund-tx";
  params.escrowRefundBroadcast = true;
  params.escrowClaimTxHex = "signed-claim";
  params.escrowClaimTxId = "claim-id";
  // Value-init zeros secret pods so needEnc is false without a key; still set
  // a key so tests match production (enc key always present when persisting).
  SwapStateMachine sm(params);
  sm.setEncryptionKey("test-spv-serial-enc-key");
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
  sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
  sm.transition(SwapState::ADAPTOR_SECRET_REVEALED);
  sm.transition(SwapState::ADAPTOR_WAITING_SPV);

  std::string serialized = sm.serialize();
  if (serialized.empty()) {
    std::cout << "FAIL: serialization returned empty string\n";
    return false;
  }

  SwapStateMachine restored = SwapStateMachine::deserialize(serialized);
  if (restored.params().ctrAmount != params.ctrAmount ||
      restored.params().amountProtocolVersion != 2) {
    std::cout << "FAIL: full-width amount/version lost in serialization\n";
    return false;
  }
  if (restored.currentState() != SwapState::ADAPTOR_WAITING_SPV) {
    std::cout << "FAIL: deserialized state is " << swapStateToString(restored.currentState())
              << ", expected ADAPTOR_WAITING_SPV\n";
    return false;
  }
  if (!restored.params().useSpvVerification ||
      !restored.params().ctrClaimAttempted ||
      restored.params().ctrClaimTxId != "claim-tx" ||
      !restored.params().ctrRefundAttempted ||
      !restored.params().ctrRefundSubmitted ||
      !restored.params().ctrRefundOnChain ||
      restored.params().ctrRefundAttemptedAt != 123456 ||
      restored.params().ctrRefundTxId != "refund-tx" ||
      !restored.params().escrowRefundBroadcast ||
      restored.params().escrowClaimTxHex != "signed-claim" ||
      restored.params().escrowClaimTxId != "claim-id") {
    std::cout << "FAIL: refund and claim leg status lost on deserialize\n";
    return false;
  }

  // Also test ADAPTOR_SECRET_CONFIRMED_SPV roundtrip
  sm.transition(SwapState::ADAPTOR_SECRET_CONFIRMED_SPV);
  serialized = sm.serialize();
  restored = SwapStateMachine::deserialize(serialized);
  if (restored.currentState() != SwapState::ADAPTOR_SECRET_CONFIRMED_SPV) {
    std::cout << "FAIL: deserialized state is " << swapStateToString(restored.currentState())
              << ", expected ADAPTOR_SECRET_CONFIRMED_SPV\n";
    return false;
  }

  std::cout << "PASS\n";
  return true;
}

static bool test_legacy_claim_records_fail_closed() {
  std::cout << "  test_legacy_claim_records_fail_closed... ";
  SwapParams params{};
  params.swapId = "legacy-claim";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  SwapStateMachine sm(params);
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
  sm.transition(SwapState::ADAPTOR_CTR_LOCKED);

  for (SwapState state : {SwapState::ADAPTOR_CTR_LOCKED,
                          SwapState::ADAPTOR_WAITING_SPV,
                          SwapState::ADAPTOR_SECRET_CONFIRMED_SPV}) {
    if (state != sm.currentState()) sm.transition(state);
    Common::JsonValue root = Common::JsonValue::fromString(sm.serialize());
    root.erase("ctrClaimAttempted");
    root.erase("useSpvVerification");
    const SwapStateMachine restored = SwapStateMachine::deserialize(root.toString());
    if (!restored.params().ctrClaimAttempted ||
        (state != SwapState::ADAPTOR_CTR_LOCKED &&
         !restored.params().useSpvVerification)) {
      std::cout << "FAIL: legacy record could authorize XFG refund\n";
      return false;
    }
  }
  std::cout << "PASS\n";
  return true;
}

static bool test_terminal_archive_masks_stale_active_record() {
  std::cout << "  test_terminal_archive_masks_stale_active_record... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-swap-archive-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  SwapDatabase db(dir.string());
  SwapParams params{};
  params.swapId = "archive-test";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.xfgTimeoutHeight = 10;
  SwapStateMachine sm(params);
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
  sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
  const bool activeSaved = db.saveSwap(sm);
  const std::string staleJson = sm.serialize();
  const bool terminalSaved = sm.transition(SwapState::ADAPTOR_REFUNDED, 11) &&
      db.saveSwap(sm);
  const fs::path active = dir / "swaps" / "archive-test.json";
  const fs::path archive = dir / "archive" / "archive-test.json";
  SwapStateMachine loaded;
  bool ok = activeSaved && terminalSaved && fs::exists(archive) &&
      !fs::exists(active) && !db.loadSwap(params.swapId, loaded);
  // Simulate a crash that left the old active file beside a committed archive.
  { std::ofstream out(active); out << staleJson; }
  SwapStateMachine stale = SwapStateMachine::deserialize(staleJson);
  ok = ok && !db.loadSwap(params.swapId, loaded) && db.listSwaps().empty() &&
      !db.saveSwap(stale);
  db.migrateTerminalSwaps();
  ok = ok && !fs::exists(active);
  fs::remove_all(dir);
  if (!ok) { std::cout << "FAIL\n"; return false; }
  std::cout << "PASS\n";
  return true;
}

static bool test_uint256_amount_survives_database_restart() {
  std::cout << "  test_uint256_amount_survives_database_restart... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-swap-uint256-restart-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  SwapParams params{};
  params.swapId = "uint256-restart";
  params.pair = SwapPair::ETH;
  params.role = SwapRole::BOB;
  params.ctrAmount = AtomicAmount("100000000000000000000");
  bool ok = false;
  {
    SwapDatabase db(dir.string());
    SwapStateMachine sm(params);
    ok = db.saveSwap(sm);
  }
  {
    SwapDatabase restarted(dir.string());
    SwapStateMachine restored;
    ok = ok && restarted.loadSwap(params.swapId, restored) &&
        restored.params().ctrAmount == params.ctrAmount &&
        restored.params().amountProtocolVersion == 2;
  }
  fs::remove_all(dir);
  if (!ok) { std::cout << "FAIL\n"; return false; }
  std::cout << "PASS\n";
  return true;
}

static bool test_swap_id_stays_inside_database() {
  std::cout << "  test_swap_id_stays_inside_database... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-swap-id-boundary-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  SwapDatabase db(dir.string());
  SwapParams params{};
  params.swapId = "../outside";
  params.pair = SwapPair::ETH;
  params.role = SwapRole::BOB;
  params.xfgAmount = 10000000;
  params.ctrAmount = 1;
  SwapStateMachine loaded;
  const bool ok = !db.saveSwap(SwapStateMachine(params)) &&
      !db.loadSwap(params.swapId, loaded) && !db.deleteSwap(params.swapId) &&
      !fs::exists(dir / "outside.json") &&
      isValidSwapId("safe-ID_1") && !isValidSwapId("../outside") &&
      !isValidSwapId("with.dot");
  fs::remove_all(dir);
  if (!ok) { std::cout << "FAIL\n"; return false; }
  std::cout << "PASS\n";
  return true;
}

static bool test_rpc_status_record_excludes_persistence_secrets() {
  std::cout << "  test_rpc_status_record_excludes_persistence_secrets... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-swap-public-status-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  Logging::ConsoleLogger logger(Logging::ERROR);
  SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger, "testnet", "testnet");
  daemon.database().setEncryptionKey("status-test-key");

  SwapParams params{};
  params.swapId = "public-status-1";
  params.pair = SwapPair::ETH;
  params.role = SwapRole::BOB;
  params.xfgAmount = 10000000;
  params.ctrAmount = AtomicAmount("1000000000000000000");
  Crypto::generate_keys(params.ourSwapPubKey, params.ourSwapSecKey);
  const bool saved = daemon.database().saveSwap(SwapStateMachine(params));

  bool rejectedEmptyToken = false;
  try {
    RpcServer unauthenticatedServer(daemon, logger, {});
  } catch (const std::invalid_argument&) {
    rejectedEmptyToken = true;
  }

  const std::string controlToken(64, 'a');
  RpcServer server(daemon, logger, controlToken);
  httplib::Request noToken;
  httplib::Request wrongToken;
  wrongToken.headers.emplace("X-Swap-Token", std::string(64, 'b'));
  httplib::Request headerToken;
  headerToken.headers.emplace("X-Swap-Token", controlToken);
  httplib::Request bearerToken;
  bearerToken.headers.emplace("Authorization", "Bearer " + controlToken);
  const bool authorizationOk =
      !RpcServerTestAccess::authorize(server, noToken) &&
      !RpcServerTestAccess::authorize(server, wrongToken) &&
      RpcServerTestAccess::authorize(server, headerToken) &&
      RpcServerTestAccess::authorize(server, bearerToken);
  bool ok = saved && rejectedEmptyToken && authorizationOk;
  try {
    const std::string listResponse = RpcServerTestAccess::dispatch(
        server, R"({"jsonrpc":"2.0","id":41,"method":"list_swaps","params":{}})");
    const Common::JsonValue root = Common::JsonValue::fromString(listResponse);
    const Common::JsonValue& record = root("result")("swaps")[0];
    const bool publicRecordOk = root("id").getInteger() == 41 &&
        record("xfgAmountAtomic").getString() == "10000000" &&
        record("ctrAmount").getString() == "1000000000000000000" &&
        record.contains("ourSwapPubKey") &&
        !record.contains("ourSwapSecKeyEnc") &&
        !record.contains("adaptorSecretEnc") &&
        !record.contains("musig2OurSecNonceEnc");
    if (!publicRecordOk) std::cout << " [list=" << listResponse << "]";
    ok = ok && publicRecordOk;

    const std::string errorResponse = RpcServerTestAccess::dispatch(
        server, R"({"jsonrpc":"2.0","id":77,"method":"bad\"method","params":{}})");
    const Common::JsonValue errorRoot = Common::JsonValue::fromString(errorResponse);
    const std::string errorMessage = errorRoot("error")("message").getString();
    const bool escapedErrorOk = errorRoot("id").getInteger() == 77 &&
        errorMessage == "Method not found: bad\\\"method";
    if (!escapedErrorOk) {
      std::cout << " [error=" << errorResponse << ", parsed-message="
                << errorMessage << ", size=" << errorMessage.size() << "]";
    }
    ok = ok && escapedErrorOk;
  } catch (const std::exception& error) {
    std::cout << " [exception=" << error.what() << "]";
    ok = false;
  }
  fs::remove_all(dir);
  if (!ok) { std::cout << "FAIL\n"; return false; }
  std::cout << "PASS\n";
  return true;
}

static bool test_amount_protocol_rejects_downgrade_mismatch_and_replay() {
  std::cout << "  test_amount_protocol_rejects_downgrade_mismatch_and_replay... ";
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
      ("xfg-swap-amount-gate-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(base);
  Logging::ConsoleLogger logger(Logging::ERROR);
  const AtomicAmount ctrAmount = AtomicAmount("100000000000000000000");

  auto rejectedWithoutAdvance = [&](const std::string& id, bool replay,
                                    bool downgrade, bool mismatch) {
    const fs::path dir = base / id;
    SwapParams params{};
    params.swapId = id;
    params.pair = SwapPair::ETH;
    params.role = SwapRole::BOB;
    params.xfgAmount = 1000000000;
    params.ctrAmount = ctrAmount;
    if (replay) params.peerSwapPubKey.data[0] = 1;
    {
      SwapDatabase db(dir.string());
      if (!db.saveSwap(SwapStateMachine(params))) {
        std::cout << " [" << id << ":seed-failed]";
        return false;
      }
    }
    PeerMessage message{};
    message.type = PeerMessageType::KEY_EXCHANGE;
    message.swapId = id;
    message.keyExchange.amountProtocolVersion = downgrade ? 1 : 2;
    message.keyExchange.pair = SwapPair::ETH;
    message.keyExchange.xfgAmount = params.xfgAmount;
    message.keyExchange.ctrAmount = ctrAmount + (mismatch ? 1 : 0);
    {
      SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
      if (SwapDaemonTestAccess::handlePeerMessage(daemon, message)) {
        std::cout << " [" << id << ":unexpected-accept]";
        return false;
      }
    }
    SwapDatabase db(dir.string());
    SwapStateMachine restored;
    const bool remainsInitiated = db.loadSwap(id, restored) &&
        restored.currentState() == SwapState::INITIATED &&
        (replay || restored.params().peerSwapPubKey.data[0] == 0);
    if (!remainsInitiated) std::cout << " [" << id << ":not-initiated-or-load-failed]";
    return remainsInitiated;
  };

  const bool downgradeOk = rejectedWithoutAdvance("downgrade", false, true, false);
  const bool mismatchOk = rejectedWithoutAdvance("mismatch", false, false, true);
  const bool replayOk = rejectedWithoutAdvance("replay", true, false, false);
  const bool ok = downgradeOk && mismatchOk && replayOk;
  if (!ok) {
    std::cout << " (downgrade=" << downgradeOk << ", mismatch=" << mismatchOk
              << ", replay=" << replayOk << ")";
  }
  fs::remove_all(base);
  if (!ok) { std::cout << "FAIL\n"; return false; }
  std::cout << "PASS\n";
  return true;
}

static bool test_non_evm_overflow_rejected_before_record_creation() {
  std::cout << "  test_non_evm_overflow_rejected_before_record_creation... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-swap-non-evm-range-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  Logging::ConsoleLogger logger(Logging::ERROR);
  SwapParams params{};
  params.swapId = "non-evm-overflow";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.xfgAmount = 1000000000;
  params.ctrAmount = AtomicAmount(UINT64_MAX) + 1;
  bool rejected = false;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    rejected = !daemon.initiate(params);
  }
  SwapDatabase db(dir.string());
  const bool noRecord = db.listSwaps().empty();
  fs::remove_all(dir);
  if (!(rejected && noRecord)) { std::cout << "FAIL\n"; return false; }
  std::cout << "PASS\n";
  return true;
}

static bool test_expected_peer_key_is_not_a_completed_exchange() {
  std::cout << "  test_expected_peer_key_is_not_a_completed_exchange... ";
  SwapParams params{};
  Crypto::PublicKey expected{}, other{};
  Crypto::SecretKey expectedSecret{}, otherSecret{};
  const Crypto::PublicKey zero{};
  Crypto::generate_keys(expected, expectedSecret);
  Crypto::generate_keys(other, otherSecret);
  params.peerSwapPubKey = expected;
  if (!SwapDaemonTestAccess::preparePeerIdentity(params) ||
      std::memcmp(&params.expectedPeerSwapPubKey, &expected, sizeof(expected)) != 0 ||
      std::memcmp(&params.peerSwapPubKey, &zero, sizeof(expected)) != 0) {
    std::cout << "FAIL: expected key was marked exchanged\n";
    return false;
  }
  params.peerSwapPubKey = other;
  if (SwapDaemonTestAccess::preparePeerIdentity(params) ||
      std::memcmp(&params.expectedPeerSwapPubKey, &expected, sizeof(expected)) != 0) {
    std::cout << "FAIL: conflicting peer key was accepted\n";
    return false;
  }
  params.peerSwapPubKey = zero;
  params.swapId = "peer-first-kx";
  params.pair = SwapPair::BTC;
  params.role = SwapRole::BOB;
  params.xfgAmount = 1000000000;
  params.ctrAmount = 100000;
  Crypto::SecretKey ourSecret{};
  Crypto::generate_keys(params.ourSwapPubKey, ourSecret);

  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-swap-first-kx-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  SwapDatabase db(dir.string());
  if (!db.saveSwap(SwapStateMachine(params))) {
    std::cout << "FAIL: could not seed pending swap\n";
    fs::remove_all(dir);
    return false;
  }
  PeerMessage message{};
  message.type = PeerMessageType::KEY_EXCHANGE;
  message.swapId = params.swapId;
  message.keyExchange.swapPubKey = expected;
  message.keyExchange.amountProtocolVersion = 2;
  message.keyExchange.pair = params.pair;
  message.keyExchange.xfgAmount = params.xfgAmount;
  message.keyExchange.ctrAmount = params.ctrAmount;
  Logging::ConsoleLogger logger(Logging::ERROR);
  bool accepted = signPeerMessage(message, expected, expectedSecret);
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    accepted = accepted && SwapDaemonTestAccess::handlePeerMessage(daemon, message);
  }
  SwapStateMachine restored;
  accepted = accepted && db.loadSwap(params.swapId, restored) &&
      restored.currentState() == SwapState::ADAPTOR_KEYS_EXCHANGED &&
      std::memcmp(&restored.params().peerSwapPubKey, &expected, sizeof(expected)) == 0;
  // The same message for a swap on a pair closed to new ones is not taken.
  params.swapId = "peer-first-kx-closed";
  params.pair = SwapPair::ETH;
  message.swapId = params.swapId;
  message.keyExchange.pair = params.pair;
  bool refused = db.saveSwap(SwapStateMachine(params)) && signPeerMessage(message, expected, expectedSecret);
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    refused = refused && !SwapDaemonTestAccess::handlePeerMessage(daemon, message);
  }
  fs::remove_all(dir);
  if (!refused) {
    std::cout << "FAIL: a closed pair took a key exchange\n";
    return false;
  }
  if (!accepted) {
    std::cout << "FAIL: first signed KEY_EXCHANGE was rejected\n";
    return false;
  }
  std::cout << "PASS\n";
  return true;
}

namespace {
struct ScriptedClaim {
  ChainClientResult claimResult = ChainClientResult::notSent("BTC: lock is not buried in a quorum-verified block");
  std::string deadlineError;
  int claimCalls = 0;
};

class ScriptedClaimClient : public IChainClient {
public:
  explicit ScriptedClaimClient(std::shared_ptr<ScriptedClaim> script) : m_script(std::move(script)) {}
  std::string chainName() const override { return "BTC"; }
  ChainClientResult lock(const SwapParams&) override { return ChainClientResult::fail("not scripted"); }
  ChainClientResult verifyLock(const SwapParams&) override { return ChainClientResult::fail("not scripted"); }
  ChainClientResult claim(const SwapParams&) override {
    ++m_script->claimCalls;
    return m_script->claimResult;
  }
  ChainClientResult refund(const SwapParams&) override { return ChainClientResult::fail("not scripted"); }
  ChainClientResult verifyReserveProof(const std::string&, uint64_t, const std::string&) override {
    return ChainClientResult::fail("not scripted");
  }
  std::string claimDeadlineError(const SwapParams&) override { return m_script->deadlineError; }

private:
  std::shared_ptr<ScriptedClaim> m_script;
};

SwapStateMachine bobAwaitingClaim(const std::string& swapId, bool spv) {
  SwapParams params{};
  params.swapId = swapId;
  params.pair = SwapPair::BTC;
  params.role = SwapRole::BOB;
  params.useSpvVerification = spv;
  params.requiredConfirmations = 6;
  std::memset(&params.adaptorSecret, 0x11, sizeof(params.adaptorSecret));
  SwapStateMachine sm(params);
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
  sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
  sm.transition(SwapState::ADAPTOR_CTR_LOCKED);
  if (spv) sm.transition(SwapState::ADAPTOR_WAITING_SPV);
  return sm;
}

bool claimIntentAfterOneTick(const std::filesystem::path& dir, const std::string& swapId, bool spv,
                             const std::shared_ptr<ScriptedClaim>& script, bool& claimAttempted) {
  Logging::ConsoleLogger logger(Logging::FATAL);
  SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
  SwapDaemonTestAccess::registerChain(daemon, SwapPair::BTC, std::make_unique<ScriptedClaimClient>(script));
  daemon.database().setEncryptionKey("unsent-claim-test-key");
  if (!daemon.database().saveSwap(bobAwaitingClaim(swapId, spv))) return false;
  SwapStateMachine loaded;
  if (!daemon.database().loadSwap(swapId, loaded)) return false;
  if (spv) SwapDaemonTestAccess::handleWaitingSpv(daemon, loaded);
  else SwapDaemonTestAccess::handleCtrLocked(daemon, loaded);
  SwapStateMachine persisted;
  if (!daemon.database().loadSwap(swapId, persisted)) return false;
  claimAttempted = persisted.params().ctrClaimAttempted;
  return true;
}
} // namespace

static bool test_unsent_claim_keeps_xfg_refund_open() {
  std::cout << "  test_unsent_claim_keeps_xfg_refund_open... ";
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
      ("xfg-unsent-claim-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(base);
  bool ok = true;
  auto expect = [&](bool condition, const std::string& label) {
    if (!condition) { std::cout << " [" << label << "]"; ok = false; }
  };
  for (const bool spv : {false, true}) {
    const std::string mode = spv ? "spv" : "full";
    bool attempted = true;

    auto unsent = std::make_shared<ScriptedClaim>();
    expect(claimIntentAfterOneTick(base / (mode + "-unsent"), "unsent", spv, unsent, attempted) &&
               unsent->claimCalls == 1 && !attempted,
           mode + ": a claim refused before sending withdraws the claim intent");

    auto ambiguous = std::make_shared<ScriptedClaim>();
    ambiguous->claimResult = ChainClientResult::fail("BTC: no server accepted the transaction");
    expect(claimIntentAfterOneTick(base / (mode + "-ambiguous"), "ambiguous", spv, ambiguous, attempted) &&
               ambiguous->claimCalls == 1 && attempted,
           mode + ": a claim that may have reached the network keeps the XFG refund held");

    auto late = std::make_shared<ScriptedClaim>();
    late->deadlineError = "BTC: lock timeout 120 is within the 18-block claim runway of tip 110";
    expect(claimIntentAfterOneTick(base / (mode + "-late"), "late", spv, late, attempted) &&
               late->claimCalls == 0 && !attempted,
           mode + ": a claim inside the runway is never attempted");
  }
  std::error_code ignored;
  fs::remove_all(base, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

namespace {
struct AdaptorPair {
  SwapParams alice{};
  SwapParams bob{};
};

AdaptorPair adaptorPairFor(const std::string& swapId, SwapPair swapPair) {
  AdaptorPair pair;
  pair.alice.role = SwapRole::ALICE;
  pair.bob.role = SwapRole::BOB;
  adaptor_generate_keys(pair.alice);
  adaptor_generate_keys(pair.bob);
  pair.alice.peerSwapPubKey = pair.bob.ourSwapPubKey;
  pair.bob.peerSwapPubKey = pair.alice.ourSwapPubKey;
  for (SwapParams* side : {&pair.alice, &pair.bob}) {
    side->swapId = swapId;
    side->pair = swapPair;
    side->xfgAmount = 1000000000;
    side->ctrAmount = AtomicAmount("100000");
    adaptor_key_aggregate(*side);
  }
  adaptor_generate_adaptor(pair.bob, pair.bob.escrowPubKey);
  return pair;
}

AdaptorPair btcAdaptorPair(const std::string& swapId) { return adaptorPairFor(swapId, SwapPair::BTC); }

PeerMessage signedAdaptorExchange(const AdaptorPair& pair, SwapLockType lockType) {
  PeerMessage message{};
  message.type = PeerMessageType::ADAPTOR_EXCHANGE;
  message.swapId = pair.bob.swapId;
  message.adaptorExchange.adaptorPoint = pair.bob.adaptorPoint;
  message.adaptorExchange.adaptorDleqQ = pair.bob.adaptorDleqQ;
  message.adaptorExchange.dleqProof = pair.bob.adaptorDleqProof;
  message.adaptorExchange.htlcHashLock = pair.bob.hashLock;
  message.adaptorExchange.lockType = lockType;
  message.adaptorExchange.ptlcPoint = pair.bob.adaptorPoint;
  message.adaptorExchange.secpPubHex = pair.bob.secpPubHex;
  signPeerMessage(message, pair.bob.ourSwapPubKey, pair.bob.ourSwapSecKey);
  return message;
}

bool aliceAcceptsAdaptorExchange(const std::filesystem::path& dir, SwapLockType lockType, SwapLockType& stored) {
  const AdaptorPair pair = btcAdaptorPair("ptlc-gate");
  Logging::ConsoleLogger logger(Logging::FATAL);
  SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
  daemon.database().setEncryptionKey("ptlc-gate-test-key");
  if (!daemon.database().saveSwap(SwapStateMachine(pair.alice))) return false;
  const bool accepted = SwapDaemonTestAccess::handlePeerMessage(daemon, signedAdaptorExchange(pair, lockType));
  SwapStateMachine persisted;
  daemon.database().loadSwap("ptlc-gate", persisted);
  stored = persisted.params().lockType;
  return accepted;
}
} // namespace

static bool test_peer_cannot_select_disabled_pure_ptlc() {
  std::cout << "  test_peer_cannot_select_disabled_pure_ptlc... ";
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
      ("xfg-ptlc-gate-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(base);
  bool ok = true;
  SwapLockType stored = SwapLockType::HTLC;
  if (!aliceAcceptsAdaptorExchange(base / "bridge", SwapLockType::PTLC_HTLC_BRIDGE, stored) ||
      stored != SwapLockType::PTLC_HTLC_BRIDGE) {
    std::cout << " [a valid bridge bundle was refused]";
    ok = false;
  }
  if (aliceAcceptsAdaptorExchange(base / "pure", SwapLockType::PTLC, stored) || stored == SwapLockType::PTLC) {
    std::cout << " [a peer selected pure PTLC for BTC while it is disabled]";
    ok = false;
  }
  std::error_code ignored;
  fs::remove_all(base, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

namespace {
class PointLockClient : public IChainClient {
public:
  explicit PointLockClient(int& lockCalls) : m_lockCalls(lockCalls) {}
  std::string chainName() const override { return "ETH"; }
  bool supportsPurePtlc() const override { return true; }
  ChainClientResult lock(const SwapParams&) override {
    ++m_lockCalls;
    return ChainClientResult::fail("not scripted");
  }
  ChainClientResult verifyLock(const SwapParams&) override { return ChainClientResult::fail("not scripted"); }
  ChainClientResult claim(const SwapParams&) override { return ChainClientResult::fail("not scripted"); }
  ChainClientResult refund(const SwapParams&) override { return ChainClientResult::fail("not scripted"); }
  ChainClientResult verifyReserveProof(const std::string&, uint64_t, const std::string&) override {
    return ChainClientResult::fail("not scripted");
  }

private:
  int& m_lockCalls;
};

struct PointLockOutcome {
  bool accepted = false;
  bool proofVerified = false;
  bool hashLockBound = true;
  SwapLockType storedLockType = SwapLockType::HTLC;
};

PointLockOutcome deliverToPointLockAlice(const std::filesystem::path& dir, const AdaptorPair& pair,
                                         const PeerMessage& message) {
  Logging::ConsoleLogger logger(Logging::FATAL);
  int lockCalls = 0;
  SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
  SwapDaemonTestAccess::registerChain(daemon, SwapPair::ETH, std::make_unique<PointLockClient>(lockCalls));
  daemon.database().setEncryptionKey("point-lock-test-key");
  PointLockOutcome outcome;
  if (!daemon.database().saveSwap(SwapStateMachine(pair.alice))) return outcome;
  outcome.accepted = SwapDaemonTestAccess::handlePeerMessage(daemon, message);
  SwapStateMachine persisted;
  daemon.database().loadSwap(pair.alice.swapId, persisted);
  outcome.proofVerified = persisted.params().crossCurveProofVerified;
  outcome.storedLockType = persisted.params().lockType;
  static const Crypto::Hash ZERO_HASH{};
  outcome.hashLockBound = std::memcmp(&persisted.params().hashLock, &ZERO_HASH, sizeof(ZERO_HASH)) != 0;
  return outcome;
}

PeerMessage provenExchange(const AdaptorPair& pair, SwapLockType lockType, const AdaptorPair* proofSource = nullptr) {
  PeerMessage message = signedAdaptorExchange(pair, lockType);
  adaptor_prove_cross_curve((proofSource ? *proofSource : pair).bob, message.adaptorExchange.crossCurveProof);
  signPeerMessage(message, pair.bob.ourSwapPubKey, pair.bob.ourSwapSecKey);
  return message;
}
} // namespace

static bool test_point_lock_requires_cross_curve_proof() {
  std::cout << "  test_point_lock_requires_cross_curve_proof... ";
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
      ("xfg-point-lock-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(base);
  bool ok = true;
  auto expect = [&](bool condition, const std::string& label) {
    if (!condition) { std::cout << " [" << label << "]"; ok = false; }
  };
  const AdaptorPair pair = adaptorPairFor("point-lock", SwapPair::ETH);
  const AdaptorPair otherSecret = adaptorPairFor("point-lock", SwapPair::ETH);

  const PointLockOutcome valid = deliverToPointLockAlice(base / "valid", pair, provenExchange(pair, SwapLockType::PTLC));
  expect(valid.accepted && valid.proofVerified && valid.storedLockType == SwapLockType::PTLC,
         "a proven point-lock exchange is accepted and recorded as verified");
  expect(!valid.hashLockBound, "a point lock binds no hash lock that could veto the true t");

  const PointLockOutcome downgrade =
      deliverToPointLockAlice(base / "downgrade", pair, provenExchange(pair, SwapLockType::PTLC_HTLC_BRIDGE));
  expect(!downgrade.accepted && !downgrade.proofVerified,
         "a hash lock is refused for a pair this node locks by point");

  const PointLockOutcome unproven =
      deliverToPointLockAlice(base / "unproven", pair, signedAdaptorExchange(pair, SwapLockType::PTLC));
  expect(!unproven.accepted && !unproven.proofVerified, "a point lock without the cross-curve proof is refused");

  const PointLockOutcome forged =
      deliverToPointLockAlice(base / "forged", pair, provenExchange(pair, SwapLockType::PTLC, &otherSecret));
  expect(!forged.accepted && !forged.proofVerified, "a proof made for another secret is refused");

  PeerMessage tampered = provenExchange(pair, SwapLockType::PTLC);
  tampered.adaptorExchange.crossCurveProof[100] ^= 1;
  const PointLockOutcome altered = deliverToPointLockAlice(base / "altered", pair, tampered);
  expect(!altered.accepted, "a proof changed after signing is refused");

  PeerMessage roundTrip;
  const PeerMessage original = provenExchange(pair, SwapLockType::PTLC);
  expect(deserializePeerMessage(serializePeerMessage(original), roundTrip) &&
             roundTrip.adaptorExchange.crossCurveProof == original.adaptorExchange.crossCurveProof,
         "the proof survives the wire encoding");

  std::error_code ignored;
  fs::remove_all(base, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

static bool test_point_lock_gate_needs_verified_proof() {
  std::cout << "  test_point_lock_gate_needs_verified_proof... ";
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
      ("xfg-point-gate-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(base);
  bool ok = true;
  for (const bool verified : {false, true}) {
    AdaptorPair pair = adaptorPairFor(verified ? "gate-verified" : "gate-unverified", SwapPair::ETH);
    SwapParams alice = pair.alice;
    alice.adaptorPoint = pair.bob.adaptorPoint;
    alice.secpPubHex = pair.bob.secpPubHex;
    alice.lockType = SwapLockType::PTLC;
    alice.crossCurveProofVerified = verified;
    SwapStateMachine sm(alice);
    sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
    sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
    sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
    Logging::ConsoleLogger logger(Logging::FATAL);
    int lockCalls = 0;
    SwapDaemon daemon("127.0.0.1", 1, (base / alice.swapId).string(), logger);
    // A lock goes out only for a record that can be saved first.
    daemon.database().setEncryptionKey("point-gate-test-key");
    SwapDaemonTestAccess::registerChain(daemon, SwapPair::ETH, std::make_unique<PointLockClient>(lockCalls));
    SwapDaemonTestAccess::handlePreSigsReady(daemon, sm);
    if ((lockCalls == 1) != verified) {
      std::cout << (verified ? " [a verified point lock was not funded]" : " [an unverified point lock was funded]");
      ok = false;
    }
  }
  std::error_code ignored;
  fs::remove_all(base, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

static bool test_point_lock_notice_keeps_the_whole_state(const std::string& statePrefix, SwapPair counterChain,
                                                         bool earlierBuild = false) {
  std::cout << "  test_point_lock_notice_keeps_the_whole_state (" << statePrefix << ")... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-point-notice-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  AdaptorPair pair = adaptorPairFor("point-notice", counterChain);
  pair.bob.peerSwapPubKey = pair.alice.ourSwapPubKey;
  pair.bob.lockType = SwapLockType::PTLC;
  const std::string lockState = statePrefix + std::string(64, 'a') + ":" + std::string(64, 'b') + ":850123:" +
                                "02" + std::string(64, 'c') + ":" + std::string(64, 'd') + ":2000";
  PeerMessage notice{};
  notice.type = PeerMessageType::CTR_LOCKED;
  notice.swapId = pair.bob.swapId;
  notice.ctrLocked.lockRef = std::string(64, 'e');
  notice.ctrLocked.lockOutputIndex = 1;
  notice.ctrLocked.lockState = lockState;
  signPeerMessage(notice, pair.alice.ourSwapPubKey, pair.alice.ourSwapSecKey);

  Logging::ConsoleLogger logger(Logging::FATAL);
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    daemon.database().setEncryptionKey("point-notice-test-key");
    SwapStateMachine sm(pair.bob);
    sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
    sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
    sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
    daemon.database().saveSwap(sm);
    const bool first = SwapDaemonTestAccess::handlePeerMessage(daemon, notice);
    const bool repeated = SwapDaemonTestAccess::handlePeerMessage(daemon, notice);
    SwapStateMachine persisted;
    daemon.database().loadSwap(pair.bob.swapId, persisted);
    if (earlierBuild && (first || !persisted.params().chainState.empty())) {
      std::cout << " [a new description of an earlier build was taken]";
      ok = false;
    }
    if (!earlierBuild && (!first || persisted.params().chainState != lockState)) {
      std::cout << " [the point-lock state was not bound whole]";
      ok = false;
    }
    if (!earlierBuild && !repeated) {
      std::cout << " [a repeated identical notice was taken for a conflicting one]";
      ok = false;
    }
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

namespace {
class StalledClaimClient : public IChainClient {
public:
  uint64_t tip = 1000;
  int replacements = 0;
  bool paysByChild = false;
  std::string chainName() const override { return "BTC"; }
  ChainClientResult lock(const SwapParams&) override { return ChainClientResult::fail("not scripted"); }
  ChainClientResult verifyLock(const SwapParams&) override { return ChainClientResult::fail("not scripted"); }
  ChainClientResult claim(const SwapParams&) override { return ChainClientResult::fail("not scripted"); }
  ChainClientResult refund(const SwapParams&) override { return ChainClientResult::fail("not scripted"); }
  ChainClientResult verifyReserveProof(const std::string&, uint64_t, const std::string&) override {
    return ChainClientResult::fail("not scripted");
  }
  bool getCurrentHeight(uint64_t& height) override {
    height = tip;
    return true;
  }
  ChainClientResult getTransactionDetails(const std::string& txId, ChainClientResult& result) override {
    result = ChainClientResult::ok(txId);
    return result;
  }
  ChainClientResult bumpClaim(const SwapParams& params) override {
    ++replacements;
    if (!paysByChild) return ChainClientResult::ok(std::string(63, 'f') + std::to_string(replacements));
    ChainClientResult raised = ChainClientResult::ok(params.ctrClaimTxId);
    raised.feeChildTxId = std::string(63, 'c') + std::to_string(replacements);
    return raised;
  }
};
} // namespace

namespace {
class VanishedEvmClaimClient : public StalledClaimClient {
public:
  uint64_t chainTime = 0;
  std::string claimedSecret;
  std::string chainName() const override { return "ETH"; }
  bool getRefundClockNow(uint64_t& now) override {
    now = chainTime;
    return true;
  }
  std::string tryExtractClaimedSecret(const SwapParams&) override { return claimedSecret; }
};
} // namespace

// The tip never moves here: an EVM claim is sent again by the clock.
static bool test_evm_claim_sent_again_until_the_deadline() {
  std::cout << "  test_evm_claim_sent_again_until_the_deadline... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-evm-claim-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  SwapStateMachine sm = bobAwaitingClaim("evm-claim", false);
  sm.params().pair = SwapPair::ETH;
  sm.params().lockType = SwapLockType::PTLC;
  sm.params().ctrClaimAttempted = true;
  sm.params().ctrClaimTxId = std::string(64, 'a');
  const uint64_t start = static_cast<uint64_t>(std::time(nullptr));
  sm.params().ctrDeadline = start + 36000;
  Logging::ConsoleLogger logger(Logging::FATAL);
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    auto owned = std::make_unique<VanishedEvmClaimClient>();
    VanishedEvmClaimClient* client = owned.get();
    client->chainTime = start;
    SwapDaemonTestAccess::registerChain(daemon, SwapPair::ETH, std::move(owned));
    daemon.database().setEncryptionKey("evm-claim-test-key");
    daemon.database().saveSwap(sm);
    auto tick = [&](uint64_t secondsAgo) {
      SwapStateMachine loaded;
      daemon.database().loadSwap("evm-claim", loaded);
      if (secondsAgo) {
        loaded.params().ctrClaimSentAt -= secondsAgo;
        daemon.database().saveSwap(loaded);
        daemon.database().loadSwap("evm-claim", loaded);
      }
      SwapDaemonTestAccess::handleCtrLocked(daemon, loaded);
      return client->replacements;
    };
    const auto expect = [&ok](bool held, const char* what) {
      if (!held) std::cout << " [" << what << "]";
      ok = ok && held;
    };
    expect(tick(0) == 0 && tick(0) == 0, "sent again at once");
    expect(tick(181) == 1, "not sent again after three minutes without a new block");
    expect(tick(0) == 1, "sent again twice within the interval");
    expect(tick(181) == 2, "not sent again a second time");
    client->claimedSecret = std::string(64, '1');
    expect(tick(181) == 2, "a mined claim was sent again");
    client->claimedSecret.clear();
    expect(tick(181) == 3, "a claim a reorganisation removed was not sent again");
    client->chainTime = start + 36000;
    expect(tick(181) == 3, "sent past the lock's deadline");
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

static bool test_stalled_point_claim_fee_raised(bool paysByChild) {
  std::cout << (paysByChild ? "  test_stalled_point_claim_is_paid_for_by_a_child... "
                             : "  test_stalled_point_claim_is_replaced... ");
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-stalled-claim-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  SwapStateMachine sm = bobAwaitingClaim("stalled-claim", false);
  sm.params().lockType = SwapLockType::PTLC;
  sm.params().ctrClaimAttempted = true;
  sm.params().ctrClaimTxId = std::string(64, 'a');
  Logging::ConsoleLogger logger(Logging::FATAL);
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    auto owned = std::make_unique<StalledClaimClient>();
    StalledClaimClient* client = owned.get();
    client->paysByChild = paysByChild;
    SwapDaemonTestAccess::registerChain(daemon, SwapPair::BTC, std::move(owned));
    daemon.database().setEncryptionKey("stalled-claim-test-key");
    daemon.database().saveSwap(sm);
    auto tick = [&]() {
      SwapStateMachine loaded;
      daemon.database().loadSwap("stalled-claim", loaded);
      SwapDaemonTestAccess::handleCtrLocked(daemon, loaded);
      SwapStateMachine persisted;
      daemon.database().loadSwap("stalled-claim", persisted);
      return persisted.params();
    };
    const SwapParams first = tick();
    client->tip += 2;
    const SwapParams early = tick();
    client->tip += 1;
    const SwapParams replaced = tick();
    if (first.ctrClaimSubmittedHeight != 1000 || client->replacements != 1) {
      std::cout << " [the claim was not replaced exactly once after three blocks pending]";
      ok = false;
    }
    if (early.ctrClaimTxId != std::string(64, 'a')) {
      std::cout << " [the claim was replaced before three blocks passed]";
      ok = false;
    }
    if ((replaced.ctrClaimTxId == std::string(64, 'a')) != paysByChild || replaced.ctrClaimSubmittedHeight != 1003) {
      std::cout << (paysByChild ? " [a fee child changed the tracked claim or did not restart the wait]"
                                : " [the replacement was not recorded]");
      ok = false;
    }
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

static SwapStateMachine cooperativeRoundsInProgress(bool broadcast) {
  SwapParams params{};
  params.swapId = "coop-rounds";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::ALICE;
  params.ringGlobalIndices = {10, 20, 30};
  params.ringPubKeys.resize(3);
  params.ringRealIndex = 1;
  params.ringDescriptorValid = true;
  params.ringJanusFiller = true;
  params.ringOurRound1Sent = true;
  params.ringPeerRound1Received = true;
  params.ringTxBroadcast = broadcast;
  return SwapStateMachine(params);
}

static bool test_ring_janus_filler_survives_restart() {
  std::cout << "  test_ring_janus_filler_survives_restart... ";
  const SwapStateMachine restored = SwapStateMachine::deserialize(cooperativeRoundsInProgress(false).serialize());
  const SwapParams& p = restored.params();
  if (!p.ringJanusFiller || !p.ringDescriptorValid || !p.ringOurRound1Sent || p.ringGlobalIndices.size() != 3) {
    std::cout << "FAIL: agreed ring or 0x09 decision lost on reload\n";
    return false;
  }
  std::cout << "PASS\n";
  return true;
}

static bool test_pre_fix_ring_rounds_are_discarded() {
  std::cout << "  test_pre_fix_ring_rounds_are_discarded... ";
  Common::JsonValue unsent = Common::JsonValue::fromString(cooperativeRoundsInProgress(false).serialize());
  unsent.erase("ringJanusFiller");
  const SwapParams reset = SwapStateMachine::deserialize(unsent.toString()).params();
  if (reset.ringOurRound1Sent || reset.ringPeerRound1Received || reset.ringDescriptorValid ||
      reset.ringOurRound1MaterialValid || !reset.ringGlobalIndices.empty()) {
    std::cout << "FAIL: rounds from the broken protocol survived\n";
    return false;
  }
  Common::JsonValue sent = Common::JsonValue::fromString(cooperativeRoundsInProgress(true).serialize());
  sent.erase("ringJanusFiller");
  if (!SwapStateMachine::deserialize(sent.toString()).params().ringDescriptorValid) {
    std::cout << "FAIL: a broadcast spend lost its ring\n";
    return false;
  }
  std::cout << "PASS\n";
  return true;
}

static bool test_ring_round1_carries_janus_filler() {
  std::cout << "  test_ring_round1_carries_janus_filler... ";
  PeerMessage withFiller;
  withFiller.type = PeerMessageType::RING_ROUND1;
  withFiller.swapId = "coop-rounds";
  withFiller.ringRound1.ringGlobalIndices = {10, 20, 30};
  withFiller.ringRound1.ringPubKeys.resize(3);
  withFiller.ringRound1.janusFiller = true;
  PeerMessage withoutFiller = withFiller;
  withoutFiller.ringRound1.janusFiller = false;

  PeerMessage decoded;
  const bool roundTrip = deserializePeerMessage(serializePeerMessage(withFiller), decoded) &&
                         decoded.ringRound1.janusFiller;
  const Crypto::Hash signedWith = peerMessageDigest(withFiller);
  const Crypto::Hash signedWithout = peerMessageDigest(withoutFiller);
  const bool signedOver = std::memcmp(&signedWith, &signedWithout, sizeof(signedWith)) != 0;

  Common::JsonValue legacy = Common::JsonValue::fromString(serializePeerMessage(withFiller));
  legacy("payload").erase("janusFiller");
  PeerMessage refused;
  const bool legacyRefused = !deserializePeerMessage(legacy.toString(), refused);
  if (!roundTrip || !signedOver || !legacyRefused) {
    std::cout << "FAIL: round trip " << roundTrip << ", signed " << signedOver
              << ", flagless message refused " << legacyRefused << "\n";
    return false;
  }
  std::cout << "PASS\n";
  return true;
}

namespace {
class LostClaimClient : public StalledClaimClient {
public:
  std::vector<bool> claimsPublic;
  std::string deadlineError;
  std::string claimDeadlineError(const SwapParams& params) override {
    return params.claimSecretIsPublic ? deadlineError : "inside the claim runway";
  }
  ChainClientResult claim(const SwapParams& params) override {
    claimsPublic.push_back(params.claimSecretIsPublic);
    return ChainClientResult::ok(std::string(64, 'f'));
  }
};
} // namespace

// The daemon here has no XFG node: neither its height nor its chain may hold
// back a claim whose t may already be public.
static bool test_a_claim_of_unknown_outcome_is_sent_again_as_public() {
  std::cout << "  test_a_claim_of_unknown_outcome_is_sent_again_as_public... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-lost-claim-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  SwapStateMachine sm = bobAwaitingClaim("lost-claim", false);
  sm.params().pair = SwapPair::ETH;
  sm.params().escrowFormat = EscrowFormat::NOTE_SPLIT;
  sm.params().ctrClaimAttempted = true;
  sm.params().ctrClaimSlot = "nonce-and-fee";
  Logging::ConsoleLogger logger(Logging::FATAL);
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    auto owned = std::make_unique<LostClaimClient>();
    LostClaimClient* client = owned.get();
    SwapDaemonTestAccess::registerChain(daemon, SwapPair::ETH, std::move(owned));
    daemon.database().setEncryptionKey("lost-claim-test-key");
    daemon.database().saveSwap(sm);
    SwapStateMachine loaded;
    daemon.database().loadSwap("lost-claim", loaded);
    SwapDaemonTestAccess::handleCtrLocked(daemon, loaded);
    ok = client->claimsPublic == std::vector<bool>{true};
    daemon.database().loadSwap("lost-claim", loaded);
    ok = ok && loaded.params().ctrClaimTxId == std::string(64, 'f');
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

namespace {
class CapturingLogger : public Logging::ILogger {
public:
  std::string text;
  void operator()(const std::string&, Logging::Level, boost::posix_time::ptime, const std::string& body) override {
    text += body;
  }
};

size_t occurrences(const std::string& text, const std::string& piece) {
  size_t count = 0;
  for (size_t at = text.find(piece); at != std::string::npos; at = text.find(piece, at + 1)) ++count;
  return count;
}
} // namespace

static bool test_a_record_of_an_older_version_is_named_and_listed() {
  std::cout << "  test_a_record_of_an_older_version_is_named_and_listed... ";
  namespace fs = std::filesystem;
  bool ok = true;
  const auto expect = [&ok](bool held, const char* what) {
    if (!held) std::cout << " [" << what << "]";
    ok = ok && held;
  };
  const std::string swapId = "old-record";
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-old-record-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  CapturingLogger logger;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    daemon.database().setEncryptionKey("old-record-test-key");
    daemon.database().saveSwap(bobAwaitingClaim(swapId, false));
    fs::path file;
    for (const auto& entry : fs::recursive_directory_iterator(dir))
      if (entry.path().filename() == swapId + ".json") file = entry.path();
    std::ifstream stored(file);
    std::string old((std::istreambuf_iterator<char>(stored)), std::istreambuf_iterator<char>());
    const auto rename = [&old](const std::string& from, const std::string& to) {
      const size_t at = old.find('"' + from + '"');
      if (at != std::string::npos) old.replace(at, from.size() + 2, '"' + to + '"');
    };
    rename("ctrDeadline", "ctrTimeoutBlock");
    // A field this version reads is missing too: the older version must still be named.
    rename("ctrLockTxId", "ctrLockOld");
    std::ofstream(file, std::ios::trunc) << old;
    std::string refusal;
    try {
      SwapStateMachine::deserialize(old);
    } catch (const RetiredEscrowRecord& error) {
      refusal = error.what();
    } catch (const std::exception&) {
    }
    expect(refusal.find(swapId) != std::string::npos && refusal.find("older version") != std::string::npos &&
               refusal.find("version that started it") != std::string::npos,
           "no plain refusal");
    daemon.checkTimeouts();
    daemon.checkTimeouts();
  }
  expect(occurrences(logger.text, "older version") == 1, "not listed once by two checks in a row");
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

// An unrecorded lock is said on every check, with what to run and by when.
static bool test_an_unrecorded_lock_is_said_with_the_command() {
  std::cout << "  test_an_unrecorded_lock_is_said_with_the_command... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-unrecorded-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  SwapStateMachine sm = bobAwaitingClaim("unrecorded", false);
  sm.params().role = SwapRole::ALICE;
  sm.params().escrowFormat = EscrowFormat::NOTE_SPLIT;
  sm.params().noteEscrow.ctrLockIntended = true;
  sm.params().xfgTimeoutHeight = 4321;
  CapturingLogger logger;
  bool once = false;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    daemon.database().setEncryptionKey("unrecorded-test-key");
    SwapDaemonTestAccess::registerChain(daemon, SwapPair::BTC, std::make_unique<StalledClaimClient>());
    Crypto::PublicKey maker;
    Crypto::SecretKey secret;
    Crypto::generate_keys(maker, secret);
    daemon.setMakerKeys(secret, maker);
    SwapDaemonTestAccess::processNoteSwap(daemon, sm, 100);
    SwapDaemonTestAccess::processNoteSwap(daemon, sm, 101);
    once = occurrences(logger.text, "record-lock unrecorded ") == 1;
    sm.params().xfgTimeoutHeight = 4400;
    SwapDaemonTestAccess::processNoteSwap(daemon, sm, 102);
    SwapDaemonTestAccess::ageNotice(daemon, "lock unrecorded");
    SwapDaemonTestAccess::processNoteSwap(daemon, sm, 103);
    SwapDaemonTestAccess::processNoteSwap(daemon, sm, 104);
  }
  const bool ok = once && occurrences(logger.text, "record-lock unrecorded <txid of your wallet") == 3 &&
                  logger.text.find("XFG height 4321") != std::string::npos;
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

// While another process holds a guard, a command changes nothing and says so.
static bool test_a_command_gives_up_on_a_held_guard() {
  std::cout << "  test_a_command_gives_up_on_a_held_guard... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-guard-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  SwapStateMachine sm = bobAwaitingClaim("guarded", false);
  Logging::ConsoleLogger logger(Logging::FATAL);
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    daemon.database().setEncryptionKey("guard-test-key");
    ok = daemon.database().saveSwap(sm);
    const uint64_t version = sm.recordVersion();
    SwapDaemonTestAccess::shortGuardPatience(daemon);
    const auto givesUp = [](const std::function<void()>& command) {
      try {
        command();
      } catch (const SwapLockError&) {
        return true;
      }
      return false;
    };
    {
      FileLock running((dir / "swap.guard").string());
      running.lock(std::chrono::seconds(1));
      ok = ok && givesUp([&] { daemon.refund("guarded"); }) && givesUp([&] { daemon.processSwap("guarded"); }) &&
           givesUp([&] { daemon.checkTimeouts(); }) && givesUp([&] { daemon.recordLock("guarded", "x"); }) &&
           givesUp([&] { daemon.clearPaymentIntent("guarded"); });
      daemon.listSwaps();
      daemon.showSwap("guarded");
    }
    {
      FileLock running((dir / "sale.guard").string());
      running.lock(std::chrono::seconds(1));
      ok = ok && givesUp([&] { daemon.accept("guarded"); });
    }
    SwapStateMachine after;
    ok = ok && daemon.database().loadSwap("guarded", after) && after.recordVersion() == version;
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

// A record that another writer has closed since it was read sends nothing.
static bool test_nothing_is_sent_for_a_record_closed_meanwhile() {
  std::cout << "  test_nothing_is_sent_for_a_record_closed_meanwhile... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-closed-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  Logging::ConsoleLogger logger(Logging::FATAL);
  auto script = std::make_shared<ScriptedClaim>();
  script->claimResult = ChainClientResult::notSent("not now");
  ScriptedClaimClient client(script);
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    daemon.database().setEncryptionKey("closed-record-test-key");
    SwapStateMachine sm = bobAwaitingClaim("closed", false);
    ok = daemon.database().saveSwap(sm);
    SwapDaemonTestAccess::resendRevertedClaim(daemon, sm, &client);
    ok = ok && script->claimCalls == 1;
    ok = ok && daemon.database().updateSwap("closed", [](SwapStateMachine& latest) {
      return latest.transition(SwapState::FAILED);
    });
    SwapDaemonTestAccess::resendRevertedClaim(daemon, sm, &client);
    ok = ok && script->claimCalls == 1;
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

namespace {
// Sends only when the claim's slot is kept, as the EVM client does.
class SlotClaimClient : public StalledClaimClient {
public:
  int sends = 0;
  ChainClientResult claim(const SwapParams& params) override {
    if (!params.saveClaimSlot("nonce-and-fee")) return ChainClientResult::notSent("slot not saved");
    ++sends;
    return ChainClientResult::ok(std::string(64, 'a'));
  }
};
} // namespace

// Once t is public a full disk or a held database must not let the lock expire.
static bool test_a_public_claim_goes_out_when_the_record_cannot_be_saved() {
  std::cout << "  test_a_public_claim_goes_out_when_the_record_cannot_be_saved... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-unsaved-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  CapturingLogger logger;
  SlotClaimClient client;
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    daemon.database().setEncryptionKey("unsaved-claim-test-key");
    SwapStateMachine sm = bobAwaitingClaim("unsaved", false);
    sm.params().lockType = SwapLockType::PTLC;
    ok = daemon.database().saveSwap(sm);
    daemon.database().setLockPatience(std::chrono::milliseconds(20));
    FileLock holder((dir / "db.lock").string());
    holder.lock(std::chrono::milliseconds(20));

    SwapDaemonTestAccess::resendRevertedClaim(daemon, sm, &client);
    SwapDaemonTestAccess::resendRevertedClaim(daemon, sm, &client);
    ok = ok && client.sends == 1;
    SwapDaemonTestAccess::ageUnsavedClaim(daemon, "unsaved");
    sm.params().ctrClaimTxId = std::string(64, 'a');
    sm.params().ctrClaimSubmittedHeight = 990;
    SwapDaemonTestAccess::replaceStalledClaim(daemon, sm, &client);
    ok = ok && client.replacements == 1;
    ok = ok && occurrences(logger.text, "unsaved: the record cannot be saved") == 1 &&
         occurrences(logger.text, "since t is already public") == 2;
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

// An EVM claim leaves only after its slot is saved: without one it never left.
static bool test_a_claim_without_a_slot_was_never_sent() {
  std::cout << "  test_a_claim_without_a_slot_was_never_sent... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-unsent-slot-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  SwapStateMachine sm = bobAwaitingClaim("no-slot", false);
  sm.params().pair = SwapPair::ETH;
  sm.params().escrowFormat = EscrowFormat::NOTE_SPLIT;
  sm.params().ctrClaimAttempted = true;
  Logging::ConsoleLogger logger(Logging::FATAL);
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    auto owned = std::make_unique<LostClaimClient>();
    LostClaimClient* client = owned.get();
    SwapDaemonTestAccess::registerChain(daemon, SwapPair::ETH, std::move(owned));
    daemon.database().setEncryptionKey("unsent-slot-test-key");
    daemon.database().saveSwap(sm);
    daemon.processSwap("no-slot");
    SwapStateMachine loaded;
    ok = daemon.database().loadSwap("no-slot", loaded) && !loaded.params().ctrClaimAttempted &&
         client->claimsPublic.empty();

    // A record from before slots were stored keeps its hold, also once rewritten.
    std::string old = sm.serialize();
    const size_t at = old.find("\"ctrClaimSlot\"");
    const size_t unknown = old.find("\"ctrClaimSlotUnknown\"");
    ok = ok && at != std::string::npos && unknown != std::string::npos;
    if (ok) {
      old.replace(unknown, 21, "\"was_ClaimSlotUnknown\"");
      old.replace(at, 14, "\"was_ClaimSlot\"");
      // Under another id, as a record not yet saved by this database.
      old.replace(old.find("\"recordVersion\""), 15, "\"was_recordVers\"");
      old.replace(old.find("\"no-slot\""), 9, "\"old-rec\"");
      SwapStateMachine before = SwapStateMachine::deserialize(SwapStateMachine::deserialize(old).serialize());
      ok = daemon.database().saveSwap(before);
      daemon.processSwap("old-rec");
      ok = ok && daemon.database().loadSwap("old-rec", loaded) && loaded.params().ctrClaimAttempted;
    }
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

// From the first claim on, an empty slot proves again that nothing was sent.
static bool test_a_first_claim_drops_the_unknown_slot_mark() {
  std::cout << "  test_a_first_claim_drops_the_unknown_slot_mark... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-slot-mark-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  Logging::ConsoleLogger logger(Logging::FATAL);
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    daemon.database().setEncryptionKey("slot-mark-test-key");
    auto script = std::make_shared<ScriptedClaim>();
    SwapDaemonTestAccess::registerChain(daemon, SwapPair::BTC, std::make_unique<ScriptedClaimClient>(script));
    for (const bool spv : {false, true}) {
      const std::string id = spv ? "mark-spv" : "mark";
      SwapStateMachine sm = bobAwaitingClaim(id, spv);
      sm.params().ctrClaimSlotUnknown = true;
      ok = ok && daemon.database().saveSwap(sm);
      if (spv)
        SwapDaemonTestAccess::handleWaitingSpv(daemon, sm);
      else
        SwapDaemonTestAccess::handleCtrLocked(daemon, sm);
      SwapStateMachine stored;
      ok = ok && daemon.database().loadSwap(id, stored) && !stored.params().ctrClaimSlotUnknown;
    }
    ok = ok && script->claimCalls == 2;
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

static bool test_a_held_guard_does_not_end_the_service_at_start() {
  std::cout << "  test_a_held_guard_does_not_end_the_service_at_start... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-busy-start-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  CapturingLogger logger;
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    daemon.database().setEncryptionKey("busy-start-test-key");
    SwapParams params{};
    params.swapId = "expired-offer";
    params.pair = SwapPair::BTC;
    params.role = SwapRole::BOB;
    params.xfgTimeoutHeight = 10;
    SwapStateMachine sm(params);
    ok = sm.transition(SwapState::AFK_OFFER_LOCKED) && daemon.database().saveSwap(sm);
    SwapDaemonTestAccess::shortGuardPatience(daemon);
    FileLock holder((dir / "swap.guard").string());
    holder.lock(std::chrono::milliseconds(20));
    try {
      SwapDaemonTestAccess::recoverSwaps(daemon, 200);
    } catch (const SwapLockError&) {
      ok = false;
    }
    ok = ok && logger.text.find("still holds") != std::string::npos;
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

namespace {
// One claim waits in the mempool; only the claim that is there can be raised.
class MempoolClaimClient : public StalledClaimClient {
public:
  std::string waiting = std::string(64, 'a');
  bool deep = false;
  ChainClientResult bumpClaim(const SwapParams& params) override {
    if (params.ctrClaimTxId != waiting) return ChainClientResult::notSent("our claim is not known to the node");
    waiting = std::string(63, 'b') + std::to_string(++replacements);
    return ChainClientResult::ok(waiting);
  }
  ChainClientResult getTransactionDetails(const std::string& txId, ChainClientResult& result) override {
    result = ChainClientResult::ok(txId);
    result.confirmed = deep && txId == waiting;
    result.confirmations = result.confirmed ? 6 : 0;
    return result;
  }
};

// The EVM client as far as the nonce goes: a saved slot is replaced, none takes the next.
class NonceClaimClient : public StalledClaimClient {
public:
  int nextNonce = 7;
  std::vector<std::string> sent;
  ChainClientResult bumpClaim(const SwapParams& params) override {
    const std::string slot = params.ctrClaimSlot.empty() ? "nonce " + std::to_string(nextNonce++) : params.ctrClaimSlot;
    if (!params.saveClaimSlot(slot)) return ChainClientResult::notSent("slot not saved");
    sent.push_back(slot);
    ChainClientResult result = ChainClientResult::ok(std::string(63, 'e') + std::to_string(sent.size()));
    result.chainState = slot;
    return result;
  }
};

SwapStateMachine storedClaim(SwapDaemon& daemon, const std::string& swapId) {
  SwapStateMachine sm;
  daemon.database().loadSwap(swapId, sm);
  return sm;
}
} // namespace

// A claim sent while the record could not be written is not forgotten.
static bool test_an_unsaved_claim_is_kept_until_it_is_saved() {
  std::cout << "  test_an_unsaved_claim_is_kept_until_it_is_saved... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-kept-claim-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  CapturingLogger logger;
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    daemon.database().setEncryptionKey("kept-claim-test-key");
    MempoolClaimClient node;
    SwapStateMachine sm = bobAwaitingClaim("kept", false);
    sm.params().lockType = SwapLockType::PTLC;
    sm.params().ctrClaimAttempted = true;
    sm.params().ctrClaimTxId = node.waiting;
    sm.params().ctrClaimSubmittedHeight = 990;
    ok = daemon.database().saveSwap(sm);

    // A directory where the temporary file goes: every write fails.
    const fs::path blocked = dir / "swaps" / "kept.json.tmp";
    fs::create_directory(blocked);
    sm = storedClaim(daemon, "kept");
    SwapDaemonTestAccess::replaceStalledClaim(daemon, sm, &node);
    const std::string first = node.waiting;
    ok = ok && node.replacements == 1 && occurrences(logger.text, first + " cannot be saved") == 1;

    sm = storedClaim(daemon, "kept");
    SwapDaemonTestAccess::applyUnsavedClaim(daemon, sm);
    ok = ok && sm.params().ctrClaimTxId == first;
    node.tip += 3;
    SwapDaemonTestAccess::ageUnsavedClaim(daemon, "kept");
    SwapDaemonTestAccess::replaceStalledClaim(daemon, sm, &node);
    ok = ok && node.replacements == 2;

    fs::remove(blocked);
    daemon.processSwap("kept");
    sm = storedClaim(daemon, "kept");
    ok = ok && sm.params().ctrClaimTxId == node.waiting && sm.params().ctrClaimSubmittedHeight == node.tip;
    node.tip += 3;
    SwapDaemonTestAccess::replaceStalledClaim(daemon, sm, &node);
    ok = ok && node.replacements == 3;
    node.deep = true;
    auto owned = std::make_unique<MempoolClaimClient>(node);
    SwapDaemonTestAccess::registerChain(daemon, SwapPair::BTC, std::move(owned));
    sm = storedClaim(daemon, "kept");
    SwapDaemonTestAccess::handleCtrLocked(daemon, sm);
    ok = ok && storedClaim(daemon, "kept").currentState() == SwapState::ADAPTOR_SECRET_REVEALED;

    // A claim the record names instead wins over the one in memory.
    SwapStateMachine other = bobAwaitingClaim("other", false);
    other.params().lockType = SwapLockType::PTLC;
    other.params().ctrClaimTxId = node.waiting;
    other.params().ctrClaimSubmittedHeight = 1;
    ok = ok && daemon.database().saveSwap(other);
    fs::create_directory(dir / "swaps" / "other.json.tmp");
    other = storedClaim(daemon, "other");
    SwapDaemonTestAccess::replaceStalledClaim(daemon, other, &node);
    fs::remove(dir / "swaps" / "other.json.tmp");
    const std::string newer(64, '9');
    ok = ok && daemon.database().updateSwap("other", [&](SwapStateMachine& latest) {
      latest.params().ctrClaimTxId = newer;
      return true;
    });
    // Nothing is sent on a record that was read and has moved on.
    SwapDaemonTestAccess::ageUnsavedClaim(daemon, "other");
    ok = ok && !SwapDaemonTestAccess::allowUnsavedClaim(daemon, other);
    other = storedClaim(daemon, "other");
    SwapDaemonTestAccess::applyUnsavedClaim(daemon, other);
    ok = ok && storedClaim(daemon, "other").params().ctrClaimTxId == newer &&
         occurrences(logger.text, "is dropped") == 1;

    NonceClaimClient evm;
    SwapStateMachine eth = bobAwaitingClaim("nonce", false);
    eth.params().pair = SwapPair::ETH;
    eth.params().lockType = SwapLockType::PTLC;
    eth.params().ctrClaimAttempted = true;
    eth.params().ctrClaimTxId = std::string(64, 'd');
    eth.params().ctrDeadline = 4000000000u;
    ok = ok && daemon.database().saveSwap(eth);
    fs::create_directory(dir / "swaps" / "nonce.json.tmp");
    eth = storedClaim(daemon, "nonce");
    SwapDaemonTestAccess::keepClaimAlive(daemon, eth, &evm);
    fs::remove(dir / "swaps" / "nonce.json.tmp");
    eth = storedClaim(daemon, "nonce");
    SwapDaemonTestAccess::applyUnsavedClaim(daemon, eth);
    ok = ok && daemon.database().updateSwap("nonce", [](SwapStateMachine& latest) {
      latest.params().ctrClaimSentAt = 1;
      return true;
    });
    eth = storedClaim(daemon, "nonce");
    SwapDaemonTestAccess::keepClaimAlive(daemon, eth, &evm);
    ok = ok && evm.sent == std::vector<std::string>{"nonce 7", "nonce 7"};
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

namespace {
// The EVM client when the slot of a claim cannot be written: it sends nothing.
class RefusedSlotClient : public LostClaimClient {
public:
  int refusals = 0;
  std::filesystem::path blocked;
  bool freeAgainAtOnce = false;
  std::string claimDeadlineError(const SwapParams&) override { return ""; }
  ChainClientResult claim(const SwapParams& params) override {
    std::filesystem::create_directory(blocked);
    const bool saved = params.saveClaimSlot("nonce 7");
    if (freeAgainAtOnce) std::filesystem::remove(blocked);
    if (saved) return LostClaimClient::claim(params);
    ++refusals;
    ChainClientResult result = ChainClientResult::notSent("slot not saved");
    result.chainState = "nonce 7";
    return result;
  }
};
} // namespace

// t is still secret then: the next claim is a first claim, with its runway.
static bool test_a_claim_whose_slot_could_not_be_saved_was_never_sent() {
  std::cout << "  test_a_claim_whose_slot_could_not_be_saved_was_never_sent... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-refused-slot-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  Logging::ConsoleLogger logger(Logging::FATAL);
  bool ok = true;
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    daemon.database().setEncryptionKey("refused-slot-test-key");
    auto owned = std::make_unique<RefusedSlotClient>();
    RefusedSlotClient* client = owned.get();
    SwapDaemonTestAccess::registerChain(daemon, SwapPair::ETH, std::move(owned));
    for (const bool freeAgainAtOnce : {false, true}) {
      const std::string id = freeAgainAtOnce ? "refused-once" : "refused";
      SwapStateMachine sm = bobAwaitingClaim(id, true);
      sm.params().pair = SwapPair::ETH;
      ok = ok && daemon.database().saveSwap(sm);
      client->blocked = dir / "swaps" / (id + ".json.tmp");
      client->freeAgainAtOnce = freeAgainAtOnce;
      SwapDaemonTestAccess::handleWaitingSpv(daemon, sm);
      fs::remove(client->blocked);

      SwapStateMachine next = storedClaim(daemon, id);
      ok = ok && next.params().ctrClaimSlot.empty() && next.params().ctrClaimAttempted != freeAgainAtOnce;
      // The claim itself needs a node to check a note split against.
      next.params().escrowFormat = EscrowFormat::NOTE_SPLIT;
      SwapDaemonTestAccess::applyUnsavedClaim(daemon, next);
      SwapDaemonTestAccess::withdrawClaimThatNeverLeft(daemon, next);
      ok = ok && next.params().ctrClaimSlot.empty() && !next.params().ctrClaimAttempted;
    }
    ok = ok && client->claimsPublic.empty() && client->refusals == 2;
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

int main() {
  std::cout << "=== SwapStateMachine SPV state tests ===\n\n";
  int pass = 0, total = 44;
  if (test_spv_waiting_to_confirmed())    ++pass;
  if (test_spv_waiting_stays_on_retry())  ++pass;
  if (test_spv_waiting_to_refunded())     ++pass;
  if (test_spv_waiting_to_failed())       ++pass;
  if (test_secret_revealed_can_skip_spv()) ++pass;
  if (test_confirmed_spv_to_xfg_spent())  ++pass;
  if (test_confirmed_spv_to_refunded())   ++pass;
  if (test_invalid_transitions())         ++pass;
  if (test_state_string_mapping())        ++pass;
  if (test_serialization_roundtrip())     ++pass;
  if (test_legacy_claim_records_fail_closed()) ++pass;
  if (test_terminal_archive_masks_stale_active_record()) ++pass;
  if (test_uint256_amount_survives_database_restart()) ++pass;
  if (test_swap_id_stays_inside_database()) ++pass;
  if (test_rpc_status_record_excludes_persistence_secrets()) ++pass;
  if (test_amount_protocol_rejects_downgrade_mismatch_and_replay()) ++pass;
  if (test_non_evm_overflow_rejected_before_record_creation()) ++pass;
  if (test_expected_peer_key_is_not_a_completed_exchange()) ++pass;
  if (test_unsent_claim_keeps_xfg_refund_open()) ++pass;
  if (test_peer_cannot_select_disabled_pure_ptlc()) ++pass;
  if (test_point_lock_requires_cross_curve_proof()) ++pass;
  if (test_point_lock_gate_needs_verified_proof()) ++pass;
  if (test_point_lock_notice_keeps_the_whole_state("tr2:", SwapPair::BTC)) ++pass;
  if (test_point_lock_notice_keeps_the_whole_state("bs2:", SwapPair::BCH)) ++pass;
  if (test_point_lock_notice_keeps_the_whole_state("tr1:", SwapPair::BTC, true)) ++pass;
  if (test_point_lock_notice_keeps_the_whole_state("bs1:", SwapPair::BCH, true)) ++pass;
  if (test_point_lock_notice_keeps_the_whole_state("ptlc:", SwapPair::SOL)) ++pass;
  if (test_stalled_point_claim_fee_raised(false)) ++pass;
  if (test_stalled_point_claim_fee_raised(true)) ++pass;
  if (test_evm_claim_sent_again_until_the_deadline()) ++pass;
  if (test_ring_janus_filler_survives_restart()) ++pass;
  if (test_pre_fix_ring_rounds_are_discarded()) ++pass;
  if (test_ring_round1_carries_janus_filler()) ++pass;
  if (test_a_record_of_an_older_version_is_named_and_listed()) ++pass;
  if (test_a_claim_of_unknown_outcome_is_sent_again_as_public()) ++pass;
  if (test_an_unrecorded_lock_is_said_with_the_command()) ++pass;
  if (test_a_command_gives_up_on_a_held_guard()) ++pass;
  if (test_nothing_is_sent_for_a_record_closed_meanwhile()) ++pass;
  if (test_a_claim_without_a_slot_was_never_sent()) ++pass;
  if (test_a_first_claim_drops_the_unknown_slot_mark()) ++pass;
  if (test_an_unsaved_claim_is_kept_until_it_is_saved()) ++pass;
  if (test_a_claim_whose_slot_could_not_be_saved_was_never_sent()) ++pass;
  if (test_a_held_guard_does_not_end_the_service_at_start()) ++pass;
  if (test_a_public_claim_goes_out_when_the_record_cannot_be_saved()) ++pass;

  std::cout << "\n=== " << pass << "/" << total << " tests passed ===\n";
  return (pass == total) ? 0 : 1;
}
