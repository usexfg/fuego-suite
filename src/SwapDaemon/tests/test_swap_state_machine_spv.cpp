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
#include "Common/JsonValue.h"
#include "SwapDaemon/SwapDatabase.h"
#include "SwapDaemon/SwapTypes.h"
#include "SwapDaemon/SwapTimelock.h"
#include "SwapDaemon/SwapStateMachine.h"
#include "SwapDaemon/SwapDaemon.h"
#include "SwapDaemon/RpcServer.h"
#include "SwapDaemon/IChainClient.h"
#include "SwapDaemon/AdaptorSwap.h"
#include "SwapDaemon/SwapPeerProtocol.h"
#include "Logging/ConsoleLogger.h"
#include <HTTP/httplib.h>
#include "CryptoNoteCore/CryptoNoteTools.h"
#include "CryptoNoteCore/CryptoNoteSerialization.h"
#include "Serialization/BinarySerializationTools.h"
#include "Common/StringTools.h"
#include <thread>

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
  static void reservePersistedFundingInputs(SwapDaemon& daemon) { daemon.reservePersistedFundingInputs(); }
  static size_t reservedFundingInputs(SwapDaemon& daemon) { return daemon.m_fundingInputs.reservedCount(); }
  static bool processSwap(SwapDaemon& daemon, SwapStateMachine& sm) { return daemon.processSwap(sm); }
  static bool holdRefundOnlySwap(SwapDaemon& daemon, SwapStateMachine& sm) { return daemon.holdRefundOnlySwap(sm); }
  static bool keepsOriginalClaimPath(const SwapParams& params) { return SwapDaemon::keepsOriginalClaimPath(params); }
  static PeerMessage keyExchangeFor(const SwapParams& params) { return SwapDaemon::keyExchangeFor(params); }
  static bool walletPayoutAddress(const SwapDaemon& daemon, PayoutAddress& address) { return daemon.walletPayoutAddress(address); }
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
      restored.params().amountProtocolVersion != AMOUNT_PROTOCOL_STEALTH_PAYOUT) {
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
        restored.params().amountProtocolVersion == AMOUNT_PROTOCOL_STEALTH_PAYOUT;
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
    message.keyExchange.amountProtocolVersion = downgrade ? AMOUNT_PROTOCOL_LEGACY_COOPERATIVE : AMOUNT_PROTOCOL_STEALTH_PAYOUT;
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
  params.pair = SwapPair::ETH;
  params.role = SwapRole::BOB;
  params.xfgAmount = 1000000000;
  params.ctrAmount = AtomicAmount("100000000000000000000");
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
  message.keyExchange.amountProtocolVersion = AMOUNT_PROTOCOL_STEALTH_PAYOUT;
  message.keyExchange.pair = params.pair;
  message.keyExchange.xfgAmount = params.xfgAmount;
  message.keyExchange.ctrAmount = params.ctrAmount;
  Crypto::SecretKey payoutSecret;
  Crypto::generate_keys(message.keyExchange.claimPayout.spendKey, payoutSecret);
  Crypto::generate_keys(message.keyExchange.claimPayout.viewKey, payoutSecret);
  Logging::ConsoleLogger logger(Logging::ERROR);
  bool accepted = signPeerMessage(message, expected, expectedSecret);
  {
    SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger);
    accepted = accepted && SwapDaemonTestAccess::handlePeerMessage(daemon, message);
  }
  SwapStateMachine restored;
  accepted = accepted && db.loadSwap(params.swapId, restored) &&
      restored.currentState() == SwapState::ADAPTOR_KEYS_EXCHANGED &&
      std::memcmp(&restored.params().peerSwapPubKey, &expected, sizeof(expected)) == 0 &&
      std::memcmp(&restored.params().claimPayout, &message.keyExchange.claimPayout, sizeof(PayoutAddress)) == 0;
  fs::remove_all(dir);
  if (!accepted) {
    std::cout << "FAIL: first signed KEY_EXCHANGE was rejected\n";
    return false;
  }
  std::cout << "PASS\n";
  return true;
}

static bool test_payout_address_is_the_daemon_wallet_address() {
  std::cout << "  test_payout_address_is_the_daemon_wallet_address... ";
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() /
      ("xfg-payout-wallet-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  Logging::ConsoleLogger logger(Logging::FATAL);
  ChainClientConfig config;
  Crypto::SecretKey viewSecret{}, spendSecret{};
  Crypto::PublicKey viewPublic{}, spendPublic{};
  Crypto::generate_keys(spendPublic, spendSecret);
  Crypto::generate_keys(viewPublic, viewSecret);
  config.xfgViewKeyHex = Common::podToHex(viewSecret);
  SwapDaemon daemon("127.0.0.1", 1, dir.string(), logger, config);
  PayoutAddress address;
  bool ok = !SwapDaemonTestAccess::walletPayoutAddress(daemon, address);
  daemon.setMakerKeys(spendSecret, spendPublic);
  ok = ok && SwapDaemonTestAccess::walletPayoutAddress(daemon, address) &&
       std::memcmp(&address.spendKey, &spendPublic, sizeof(spendPublic)) == 0 &&
       std::memcmp(&address.viewKey, &viewPublic, sizeof(viewPublic)) == 0;
  SwapParams buyer{};
  buyer.role = SwapRole::ALICE;
  buyer.claimPayout = address;
  SwapParams seller = buyer;
  seller.role = SwapRole::BOB;
  const PeerMessage buyersExchange = SwapDaemonTestAccess::keyExchangeFor(buyer);
  const PeerMessage sellersExchange = SwapDaemonTestAccess::keyExchangeFor(seller);
  const PayoutAddress none{};
  ok = ok && std::memcmp(&buyersExchange.keyExchange.claimPayout, &address, sizeof(address)) == 0 &&
       std::memcmp(&sellersExchange.keyExchange.claimPayout, &none, sizeof(none)) == 0;
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

static bool test_seller_refuses_a_key_exchange_without_a_usable_claim_payout() {
  std::cout << "  test_seller_refuses_a_key_exchange_without_a_usable_claim_payout... ";
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
      ("xfg-payout-kx-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(base);
  Logging::ConsoleLogger logger(Logging::FATAL);
  bool ok = true;
  Crypto::PublicKey valid{};
  Crypto::SecretKey ignored{};
  Crypto::generate_keys(valid, ignored);
  Crypto::PublicKey offCurve{};
  std::memset(&offCurve, 0xFF, sizeof(offCurve));
  struct Case { const char* name; PayoutAddress payout; };
  const Case cases[] = {
      {"zero", PayoutAddress{}},
      {"no-view", PayoutAddress{valid, Crypto::PublicKey{}}},
      {"no-spend", PayoutAddress{Crypto::PublicKey{}, valid}},
      {"off-curve", PayoutAddress{valid, offCurve}},
      {"valid", PayoutAddress{valid, valid}},
  };
  for (const Case& c : cases) {
    Crypto::PublicKey peerKey{};
    Crypto::SecretKey peerSecret{};
    Crypto::generate_keys(peerKey, peerSecret);
    SwapParams params{};
    params.swapId = std::string("payout-") + c.name;
    params.pair = SwapPair::ETH;
    params.role = SwapRole::BOB;
    params.xfgAmount = 1000000000;
    params.ctrAmount = AtomicAmount("100000000000000000000");
    Crypto::SecretKey ourSecret{};
    Crypto::generate_keys(params.ourSwapPubKey, ourSecret);
    SwapDatabase db((base / params.swapId).string());
    db.saveSwap(SwapStateMachine(params));
    PeerMessage message{};
    message.type = PeerMessageType::KEY_EXCHANGE;
    message.swapId = params.swapId;
    message.keyExchange.swapPubKey = peerKey;
    message.keyExchange.amountProtocolVersion = AMOUNT_PROTOCOL_STEALTH_PAYOUT;
    message.keyExchange.pair = params.pair;
    message.keyExchange.xfgAmount = params.xfgAmount;
    message.keyExchange.ctrAmount = params.ctrAmount;
    message.keyExchange.claimPayout = c.payout;
    signPeerMessage(message, peerKey, peerSecret);
    bool accepted = false;
    {
      SwapDaemon daemon("127.0.0.1", 1, (base / params.swapId).string(), logger);
      accepted = SwapDaemonTestAccess::handlePeerMessage(daemon, message);
    }
    SwapStateMachine after;
    const bool loaded = db.loadSwap(params.swapId, after);
    const bool shouldAccept = std::string(c.name) == "valid";
    const bool stateOk = loaded && (after.currentState() == (shouldAccept ? SwapState::ADAPTOR_KEYS_EXCHANGED : SwapState::INITIATED));
    if (accepted != shouldAccept || !stateOk) {
      std::cout << " [" << c.name << ": accepted=" << accepted << "]";
      ok = false;
    }
  }
  std::error_code ignoredEc;
  fs::remove_all(base, ignoredEc);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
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
SwapStateMachine restoredSwap(SwapDaemon& daemon, const SwapParams& params) {
  SwapStateMachine sm(params);
  sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
  daemon.database().saveSwap(sm);
  SwapStateMachine loaded;
  daemon.database().loadSwap(params.swapId, loaded);
  return loaded;
}

SwapParams retiredProtocolParams(const std::string& swapId, SwapRole role, uint8_t protocol) {
  SwapParams params{};
  params.swapId = swapId;
  params.pair = SwapPair::BTC;
  params.role = role;
  params.amountProtocolVersion = protocol;
  return params;
}
}

static bool test_retired_amount_protocol_swaps_restore_refund_only() {
  std::cout << "  test_retired_amount_protocol_swaps_restore_refund_only... ";
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
      ("xfg-refund-only-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(base);
  bool ok = true;
  auto expect = [&](bool condition, const std::string& label) {
    if (!condition) { std::cout << " [" << label << "]"; ok = false; }
  };
  Logging::ConsoleLogger logger(Logging::FATAL);
  SwapDaemon daemon("127.0.0.1", 1, base.string(), logger);
  daemon.database().setEncryptionKey("refund-only-test-key");
  const auto stateOf = [&](const std::string& id) {
    SwapStateMachine persisted;
    daemon.database().loadSwap(id, persisted);
    return persisted.currentState();
  };

  SwapStateMachine unfunded = restoredSwap(daemon, retiredProtocolParams("v3-unfunded", SwapRole::BOB, AMOUNT_PROTOCOL_WITHHELD_FEE));
  expect(unfunded.params().amountProtocolVersion == AMOUNT_PROTOCOL_WITHHELD_FEE, "a v3 record restores as v3");
  SwapStateMachine archivedCopy;
  expect(SwapDaemonTestAccess::processSwap(daemon, unfunded) && unfunded.currentState() == SwapState::FAILED &&
             !daemon.database().loadSwap("v3-unfunded", archivedCopy),
         "a v3 swap that locked nothing is failed and archived, not advanced");

  SwapParams funded = retiredProtocolParams("v3-funded", SwapRole::BOB, AMOUNT_PROTOCOL_WITHHELD_FEE);
  funded.escrowFundingTxHex = "00";
  SwapStateMachine fundedSm = restoredSwap(daemon, funded);
  expect(SwapDaemonTestAccess::processSwap(daemon, fundedSm) && stateOf("v3-funded") == SwapState::ADAPTOR_KEYS_EXCHANGED,
         "a funded v3 swap is held without advancing, so only the refund path remains");

  SwapParams aliceLocked = retiredProtocolParams("v3-alice-locked", SwapRole::ALICE, AMOUNT_PROTOCOL_WITHHELD_FEE);
  aliceLocked.ctrLockTxId = "lock";
  SwapStateMachine aliceSm = restoredSwap(daemon, aliceLocked);
  expect(SwapDaemonTestAccess::processSwap(daemon, aliceSm) && stateOf("v3-alice-locked") == SwapState::ADAPTOR_KEYS_EXCHANGED,
         "a v3 Alice lock with no recorded deadline is refused, not failed, because funds are locked");

  SwapParams v3Locked = retiredProtocolParams("v3-bob-notice", SwapRole::BOB, AMOUNT_PROTOCOL_WITHHELD_FEE);
  v3Locked.ctrLockTxId = "lock";
  expect(!SwapDaemonTestAccess::keepsOriginalClaimPath(v3Locked),
         "a v3 swap is never given back its claim path (its claim pays 2%, which consensus now refuses)");
  for (const SwapRole role : {SwapRole::ALICE, SwapRole::BOB}) {
    const std::string tag = role == SwapRole::ALICE ? "v4-alice-locked" : "v4-bob-locked";
    SwapParams v4Locked = retiredProtocolParams(tag, role, AMOUNT_PROTOCOL_PER_SIDE_FEE);
    v4Locked.ctrLockTxId = "lock";
    v4Locked.ctrTimeoutBlock = 0;
    SwapStateMachine v4Sm = restoredSwap(daemon, v4Locked);
    expect(!SwapDaemonTestAccess::holdRefundOnlySwap(daemon, v4Sm),
           tag + ": a v4 swap with the counterparty lock placed is not held refund-only");
  }
  SwapParams v4Funded = retiredProtocolParams("v4-bob-funded-no-lock", SwapRole::BOB, AMOUNT_PROTOCOL_PER_SIDE_FEE);
  v4Funded.escrowFundingTxHex = "00";
  SwapStateMachine v4FundedSm = restoredSwap(daemon, v4Funded);
  expect(SwapDaemonTestAccess::holdRefundOnlySwap(daemon, v4FundedSm),
         "a v4 swap whose counterparty has not locked stays refund-only");

  SwapStateMachine rawKeyPayout = restoredSwap(daemon, retiredProtocolParams("v4-unfunded", SwapRole::BOB, AMOUNT_PROTOCOL_PER_SIDE_FEE));
  SwapStateMachine archivedV4;
  expect(SwapDaemonTestAccess::processSwap(daemon, rawKeyPayout) && rawKeyPayout.currentState() == SwapState::FAILED &&
             !daemon.database().loadSwap("v4-unfunded", archivedV4),
         "a v4 swap, whose claim paid a raw key no wallet scans, is retired the same way");

  SwapStateMachine current = restoredSwap(daemon, retiredProtocolParams("v5-unfunded", SwapRole::BOB, AMOUNT_PROTOCOL_STEALTH_PAYOUT));
  SwapDaemonTestAccess::processSwap(daemon, current);
  expect(stateOf("v5-unfunded") == SwapState::ADAPTOR_KEYS_EXCHANGED, "the current protocol is not held");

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
  bool getCurrentHeight(uint64_t& height) override { height = CTR_TIP; return true; }

  static constexpr uint64_t CTR_TIP = 100;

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


namespace {
class EscrowFundingNode {
public:
  explicit EscrowFundingNode(const SwapParams& funded,
                             uint32_t confirmations = XFG_ESCROW_LOCK_CONFIRMATIONS) {
    CryptoNote::TransactionOutputSwapEscrow escrow;
    escrow.claimKey = funded.escrowPubKey;
    escrow.refundKey = funded.peerSwapPubKey;
    escrow.adaptorPoint = funded.adaptorPoint;
    escrow.refundTimeout = XFG_TIP + 100000;
    CryptoNote::Transaction tx;
    tx.version = 2;
    tx.unlockTime = 0;
    tx.outputs.push_back(CryptoNote::TransactionOutput{funded.xfgAmount, escrow});
    m_fundingTxHex = Common::toHex(CryptoNote::storeToBinary(tx));
    m_server.Post(FuegoRpcWire::DaemonHttp::kGetHeight, [](const httplib::Request&, httplib::Response& response) {
      response.set_content("{\"height\":" + std::to_string(XFG_TIP) + ",\"status\":\"OK\"}", "application/json");
    });
    m_server.Post(FuegoRpcWire::DaemonHttp::kJsonRpc, [hash = Common::podToHex(funded.escrowTxHash), confirmations](const httplib::Request&, httplib::Response& response) {
      const uint32_t blockHeight = XFG_TIP - confirmations;
      response.set_content("{\"jsonrpc\":\"2.0\",\"id\":0,\"result\":{\"txDetails\":{\"hash\":\"" + hash +
                           "\"},\"block\":{\"height\":" + std::to_string(blockHeight) +
                           ",\"hash\":\"" + std::string(64, 'b') + "\"}}}", "application/json");
    });
    m_server.Post(FuegoRpcWire::DaemonHttp::kGetTransactions, [this](const httplib::Request&, httplib::Response& response) {
      response.set_content("{\"txs_as_hex\":[\"" + m_fundingTxHex + "\"],\"status\":\"OK\"}", "application/json");
    });
    m_port = m_server.bind_to_any_port("127.0.0.1");
    m_thread = std::thread([this] { m_server.listen_after_bind(); });
    while (!m_server.is_running()) std::this_thread::yield();
  }
  ~EscrowFundingNode() {
    m_server.stop();
    if (m_thread.joinable()) m_thread.join();
  }
  int port() const { return m_port; }

  static constexpr uint32_t XFG_TIP = 1000;

private:
  httplib::Server m_server;
  std::thread m_thread;
  std::string m_fundingTxHex;
  int m_port = 0;
};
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
    alice.ctrTimeoutBlock = PointLockClient::CTR_TIP + 10;
    std::memset(&alice.escrowTxHash, 0x77, sizeof(alice.escrowTxHash));
    SwapStateMachine sm(alice);
    sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
    sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
    sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
    Logging::ConsoleLogger logger(Logging::FATAL);
    int lockCalls = 0;
    EscrowFundingNode node(alice);
    SwapDaemon daemon("127.0.0.1", node.port(), (base / alice.swapId).string(), logger);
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

static bool test_lock_gate_needs_escrow_depth() {
  std::cout << "  test_lock_gate_needs_escrow_depth... ";
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
      ("xfg-depth-gate-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(base);
  bool ok = true;
  for (const uint32_t depth : {XFG_ESCROW_LOCK_CONFIRMATIONS - 1, XFG_ESCROW_LOCK_CONFIRMATIONS}) {
    const bool deepEnough = depth >= XFG_ESCROW_LOCK_CONFIRMATIONS;
    AdaptorPair pair = adaptorPairFor(deepEnough ? "depth-ok" : "depth-short", SwapPair::ETH);
    SwapParams alice = pair.alice;
    alice.adaptorPoint = pair.bob.adaptorPoint;
    alice.secpPubHex = pair.bob.secpPubHex;
    alice.lockType = SwapLockType::PTLC;
    alice.crossCurveProofVerified = true;
    alice.ctrTimeoutBlock = PointLockClient::CTR_TIP + 10;
    std::memset(&alice.escrowTxHash, 0x77, sizeof(alice.escrowTxHash));
    SwapStateMachine sm(alice);
    sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
    sm.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
    sm.transition(SwapState::ADAPTOR_PRESIGS_READY);
    Logging::ConsoleLogger logger(Logging::FATAL);
    int lockCalls = 0;
    EscrowFundingNode node(alice, depth);
    SwapDaemon daemon("127.0.0.1", node.port(), (base / alice.swapId).string(), logger);
    SwapDaemonTestAccess::registerChain(daemon, SwapPair::ETH, std::make_unique<PointLockClient>(lockCalls));
    SwapDaemonTestAccess::handlePreSigsReady(daemon, sm);
    if ((lockCalls == 1) != deepEnough) {
      std::cout << (deepEnough ? " [a lock at the required depth was refused]"
                               : " [the counterparty coin was locked on a shallow escrow]");
      ok = false;
    }
  }
  std::error_code ignored;
  fs::remove_all(base, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

namespace {
class FundingRejectingNode {
public:
  FundingRejectingNode(bool inputSpentOnChain) {
    m_server.Post(FuegoRpcWire::DaemonHttp::kGetHeight, [](const httplib::Request&, httplib::Response& response) {
      response.set_content("{\"height\":1000,\"status\":\"OK\"}", "application/json");
    });
    m_server.Post(FuegoRpcWire::DaemonHttp::kSendRawTransaction, [](const httplib::Request&, httplib::Response& response) {
      response.set_content("{\"status\":\"Failed\"}", "application/json");
    });
    m_server.Post(FuegoRpcWire::DaemonHttp::kGetTransactions, [](const httplib::Request&, httplib::Response& response) {
      response.set_content("{\"missed_tx\":[\"x\"],\"txs_as_hex\":[],\"status\":\"OK\"}", "application/json");
    });
    m_server.Post(FuegoRpcWire::DaemonHttp::kIsKeyImageSpent, [inputSpentOnChain](const httplib::Request&, httplib::Response& response) {
      response.set_content(std::string("{\"spent\":") + (inputSpentOnChain ? "true" : "false") + ",\"status\":\"OK\"}", "application/json");
    });
    m_port = m_server.bind_to_any_port("127.0.0.1");
    m_thread = std::thread([this] { m_server.listen_after_bind(); });
    while (!m_server.is_running()) std::this_thread::yield();
  }
  ~FundingRejectingNode() {
    m_server.stop();
    if (m_thread.joinable()) m_thread.join();
  }
  int port() const { return m_port; }

private:
  httplib::Server m_server;
  std::thread m_thread;
  int m_port = 0;
};

std::string persistedFundingTxHex(uint8_t keyImageSeed) {
  CryptoNote::Transaction tx;
  tx.version = CryptoNote::TRANSACTION_VERSION_2;
  CryptoNote::KeyInput input;
  input.amount = 1000;
  std::memset(&input.keyImage, keyImageSeed, sizeof(input.keyImage));
  tx.inputs.push_back(input);
  return Common::toHex(CryptoNote::storeToBinary(tx));
}

SwapParams bobWithPersistedFundingTx(const std::string& swapId, uint8_t keyImageSeed) {
  SwapParams params{};
  params.swapId = swapId;
  params.pair = SwapPair::BTC;
  params.role = SwapRole::BOB;
  std::memset(&params.escrowTxHash, keyImageSeed, sizeof(params.escrowTxHash));
  params.escrowFundingTxHex = persistedFundingTxHex(keyImageSeed);
  return params;
}
}

static bool test_unconfirmed_funding_inputs_stay_reserved_across_restart() {
  std::cout << "  test_unconfirmed_funding_inputs_stay_reserved_across_restart... ";
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
      ("xfg-funding-restart-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(base);
  bool ok = true;
  auto expect = [&](bool condition, const std::string& label) {
    if (!condition) { std::cout << " [" << label << "]"; ok = false; }
  };
  Logging::ConsoleLogger logger(Logging::FATAL);
  {
    SwapDaemon first("127.0.0.1", 1, base.string(), logger);
    first.database().setEncryptionKey("funding-restart-key");
    SwapStateMachine pending(bobWithPersistedFundingTx("pending-funding", 0x51));
    pending.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
    first.database().saveSwap(pending);
    SwapStateMachine confirmed(bobWithPersistedFundingTx("confirmed-funding", 0x52));
    confirmed.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
    confirmed.transition(SwapState::ADAPTOR_ESCROW_FUNDED);
    first.database().saveSwap(confirmed);
  }
  SwapDaemon restarted("127.0.0.1", 1, base.string(), logger);
  restarted.database().setEncryptionKey("funding-restart-key");
  expect(SwapDaemonTestAccess::reservedFundingInputs(restarted) == 0, "a fresh daemon holds no reservation before load");
  SwapDaemonTestAccess::reservePersistedFundingInputs(restarted);
  expect(SwapDaemonTestAccess::reservedFundingInputs(restarted) == 1,
         "load reserves the key image of the unconfirmed funding tx and not of the confirmed one");
  std::error_code ignored;
  fs::remove_all(base, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

static bool test_dead_funding_tx_fails_the_swap_and_frees_its_inputs() {
  std::cout << "  test_dead_funding_tx_fails_the_swap_and_frees_its_inputs... ";
  namespace fs = std::filesystem;
  const fs::path base = fs::temp_directory_path() /
      ("xfg-funding-dead-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(base);
  bool ok = true;
  auto expect = [&](bool condition, const std::string& label) {
    if (!condition) { std::cout << " [" << label << "]"; ok = false; }
  };
  Logging::ConsoleLogger logger(Logging::FATAL);
  for (const bool inputSpentOnChain : {false, true}) {
    const std::string swapId = inputSpentOnChain ? "double-spent" : "merely-rejected";
    FundingRejectingNode node(inputSpentOnChain);
    SwapDaemon daemon("127.0.0.1", node.port(), (base / swapId).string(), logger);
    daemon.database().setEncryptionKey("funding-dead-key");
    SwapStateMachine sm(bobWithPersistedFundingTx(swapId, 0x61));
    sm.transition(SwapState::ADAPTOR_KEYS_EXCHANGED);
    daemon.database().saveSwap(sm);
    SwapDaemonTestAccess::reservePersistedFundingInputs(daemon);
    expect(SwapDaemonTestAccess::reservedFundingInputs(daemon) == 1, swapId + ": inputs reserved from the persisted tx");

    SwapDaemonTestAccess::processSwap(daemon, sm);
    SwapStateMachine archived;
    const bool stillActive = daemon.database().loadSwap(swapId, archived);
    if (inputSpentOnChain) {
      expect(sm.currentState() == SwapState::FAILED && !stillActive, "a proven double spend moves the swap to a terminal state");
      expect(sm.params().escrowFundingTxHex.empty(), "the persisted funding hex is cleared");
      Crypto::Hash zeroHash{};
      expect(std::memcmp(&sm.params().escrowTxHash, &zeroHash, sizeof(zeroHash)) == 0, "the persisted funding hash is cleared");
      expect(SwapDaemonTestAccess::reservedFundingInputs(daemon) == 0, "the reservations are released");
    } else {
      expect(sm.currentState() == SwapState::ADAPTOR_KEYS_EXCHANGED && stillActive &&
                 !sm.params().escrowFundingTxHex.empty(),
             "a rejection with no proof leaves the swap and its persisted tx alone");
      expect(SwapDaemonTestAccess::reservedFundingInputs(daemon) == 1, "an unproven rejection keeps the inputs reserved");
    }
  }
  std::error_code ignored;
  fs::remove_all(base, ignored);
  std::cout << (ok ? "PASS\n" : "FAIL\n");
  return ok;
}

static bool test_point_lock_notice_keeps_the_whole_state(const std::string& statePrefix, SwapPair counterChain) {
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
    if (!first || persisted.params().chainState != lockState) {
      std::cout << " [the point-lock state was not bound whole]";
      ok = false;
    }
    if (!repeated) {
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

int main() {
  std::cout << "=== SwapStateMachine SPV state tests ===\n\n";
  int pass = 0, total = 36;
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
  if (test_seller_refuses_a_key_exchange_without_a_usable_claim_payout()) ++pass;
  if (test_payout_address_is_the_daemon_wallet_address()) ++pass;
  if (test_unsent_claim_keeps_xfg_refund_open()) ++pass;
  if (test_retired_amount_protocol_swaps_restore_refund_only()) ++pass;
  if (test_peer_cannot_select_disabled_pure_ptlc()) ++pass;
  if (test_point_lock_requires_cross_curve_proof()) ++pass;
  if (test_point_lock_gate_needs_verified_proof()) ++pass;
  if (test_lock_gate_needs_escrow_depth()) ++pass;
  if (test_unconfirmed_funding_inputs_stay_reserved_across_restart()) ++pass;
  if (test_dead_funding_tx_fails_the_swap_and_frees_its_inputs()) ++pass;
  if (test_point_lock_notice_keeps_the_whole_state("tr1:", SwapPair::BTC)) ++pass;
  if (test_point_lock_notice_keeps_the_whole_state("bs1:", SwapPair::BCH)) ++pass;
  if (test_point_lock_notice_keeps_the_whole_state("ptlc:", SwapPair::SOL)) ++pass;
  if (test_stalled_point_claim_fee_raised(false)) ++pass;
  if (test_stalled_point_claim_fee_raised(true)) ++pass;
  if (test_ring_janus_filler_survives_restart()) ++pass;
  if (test_pre_fix_ring_rounds_are_discarded()) ++pass;
  if (test_ring_round1_carries_janus_filler()) ++pass;

  std::cout << "\n=== " << pass << "/" << total << " tests passed ===\n";
  return (pass == total) ? 0 : 1;
}
