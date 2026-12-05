// Copyright (c) 2017-2026 Fuego Developers

// Bob checks the counterparty lock before he reveals anything. A field the chain did not report
// (zero timeout, empty recipient, empty hash, undecoded amount) must refuse the lock, and the
// lock must leave the claim runway the other chain clients already require.

#include "../Sia/SiaChainClient.h"
#include "../Solana/SolChainClient.h"
#include "../SwapTimelock.h"
#include "../Ton/TonChainClient.h"
#include "Common/StringTools.h"

#include <cstdio>
#include <cstring>
#include <string>

using namespace XfgSwap;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool condition, const std::string& label) {
  ++g_checks;
  if (!condition) { ++g_failures; std::printf("FAIL  %s\n", label.c_str()); }
}

namespace {

const uint64_t TIP = 1000000;
const std::string RECIPIENT = "11111111111111111111111111111112";

SwapParams negotiatedParams(SwapPair pair, uint64_t timeout) {
  SwapParams params{};
  params.pair = pair;
  params.ctrAmount = AtomicAmount(5000);
  params.ctrTimeoutBlock = timeout;
  params.ctrAddress = RECIPIENT;
  params.ctrLockTxId = "lock-ref";
  params.requiredConfirmations = 6;
  std::memset(&params.hashLock, 0x5A, sizeof(params.hashLock));
  return params;
}

uint64_t windowFor(SwapPair pair, uint32_t confirmations) {
  uint64_t window = 0;
  minimumCounterpartyWindowBlocks(pair, confirmations, window);
  return window;
}

std::string hashHex(const SwapParams& params) { return Common::podToHex(params.hashLock); }

}

static void solVerification() {
  const SwapPair pair = SwapPair::SOL;
  const uint64_t window = windowFor(pair, 6);
  const SwapParams params = negotiatedParams(pair, TIP + window);
  SolHtlcInfo honest;
  honest.amount = 5000;
  honest.hashLock = hashHex(params);
  honest.timeoutSlot = TIP + window;
  honest.recipient = RECIPIENT;
  const auto verdict = [&](const SolHtlcInfo& info, const SwapParams& p) {
    return SolChainClient::judgeHashLock(info, p, TIP).success;
  };
  check(verdict(honest, params), "SOL: an honest lock at exactly the runway is accepted");
  { SolHtlcInfo i = honest; i.timeoutSlot = 0; check(!verdict(i, params), "SOL: a zero timeout slot is refused"); }
  { SolHtlcInfo i = honest; i.recipient.clear(); check(!verdict(i, params), "SOL: an empty recipient is refused"); }
  { SolHtlcInfo i = honest; i.hashLock.clear(); check(!verdict(i, params), "SOL: an empty hashlock is refused"); }
  { SolHtlcInfo i = honest; i.recipient = "someone-else"; check(!verdict(i, params), "SOL: another recipient is refused"); }
  { SolHtlcInfo i = honest; i.amount = 4999; check(!verdict(i, params), "SOL: a short amount is refused"); }
  { SolHtlcInfo i = honest; i.claimed = true; check(!verdict(i, params), "SOL: a settled escrow is refused"); }
  { SwapParams p = params; p.ctrTimeoutBlock = 0; check(!verdict(honest, p), "SOL: no negotiated timeout is refused"); }
  { SwapParams p = params; p.ctrAddress.clear(); check(!verdict(honest, p), "SOL: no negotiated recipient is refused"); }
  { SolHtlcInfo i = honest; i.timeoutSlot = TIP + window - 1;
    SwapParams p = params; p.ctrTimeoutBlock = TIP + window - 1;
    check(!verdict(i, p), "SOL: one slot short of the runway is refused"); }
  { SolHtlcInfo i = honest; i.timeoutSlot = TIP + window + 1; check(!verdict(i, params), "SOL: a timeout that differs from the negotiated one is refused"); }
  { SwapParams p = params; p.requiredConfirmations = 600;
    check(!verdict(honest, p), "SOL: more required confirmations widen the runway and refuse the same lock"); }
}

static void tonVerification() {
  const SwapPair pair = SwapPair::TON;
  const uint64_t window = windowFor(pair, 6);
  const SwapParams params = negotiatedParams(pair, TIP + window);
  TonHtlcState honest;
  honest.amountNano = 5000;
  honest.hashLockHex = hashHex(params);
  honest.timeoutUnix = TIP + window;
  honest.recipient = RECIPIENT;
  const auto verdict = [&](const TonHtlcState& state, const SwapParams& p) {
    return TonChainClient::judgeLock(state, p, TIP).success;
  };
  check(verdict(honest, params), "TON: an honest lock at exactly the runway is accepted");
  { TonHtlcState s = honest; s.timeoutUnix = 0; check(!verdict(s, params), "TON: a zero timeout is refused"); }
  { TonHtlcState s = honest; s.recipient.clear(); check(!verdict(s, params), "TON: an empty recipient is refused"); }
  { TonHtlcState s = honest; s.hashLockHex.clear(); check(!verdict(s, params), "TON: an empty hashlock (balance-only state) is refused"); }
  { TonHtlcState s = honest; s.recipient = "other"; check(!verdict(s, params), "TON: another recipient is refused"); }
  { TonHtlcState s = honest; s.amountNano = 4999; check(!verdict(s, params), "TON: a short amount is refused"); }
  { TonHtlcState s = honest; s.refunded = true; check(!verdict(s, params), "TON: a settled contract is refused"); }
  { SwapParams p = params; std::memset(&p.hashLock, 0, sizeof(p.hashLock));
    check(!verdict(honest, p), "TON: no negotiated hashlock is refused"); }
  { SwapParams p = params; p.ctrTimeoutBlock = 0; check(!verdict(honest, p), "TON: no negotiated timeout is refused"); }
  { TonHtlcState s = honest; s.timeoutUnix = TIP + window - 1;
    SwapParams p = params; p.ctrTimeoutBlock = TIP + window - 1;
    check(!verdict(s, p), "TON: one block short of the runway is refused"); }
}

static void siaVerification() {
  const SwapPair pair = SwapPair::SIA;
  const uint64_t window = windowFor(pair, 6);
  const SwapParams params = negotiatedParams(pair, TIP + window);
  SiaTxInfo honest;
  honest.confirmed = true;
  honest.amountHastings = 5000;
  honest.recipient = RECIPIENT;
  honest.memo = "xfg-htlc:hashlock:" + hashHex(params) + ":timeout:" + std::to_string(TIP + window);
  const auto verdict = [&](const SiaTxInfo& info, const SwapParams& p) {
    return SiaChainClient::judgeLock(info, p, TIP).success;
  };
  check(verdict(honest, params), "SIA: an honest lock at exactly the runway is accepted");
  { SiaTxInfo i = honest; i.confirmed = false; check(!verdict(i, params), "SIA: an unconfirmed lock is refused"); }
  { SiaTxInfo i = honest; i.amountHastings = 0; check(!verdict(i, params), "SIA: an undecoded amount is refused"); }
  { SiaTxInfo i = honest; i.amountHastings = 4999; check(!verdict(i, params), "SIA: a short amount is refused"); }
  { SiaTxInfo i = honest; i.recipient.clear(); check(!verdict(i, params), "SIA: an undecoded recipient is refused"); }
  { SiaTxInfo i = honest; i.recipient = "other"; check(!verdict(i, params), "SIA: another recipient is refused"); }
  { SiaTxInfo i = honest; i.memo.clear(); check(!verdict(i, params), "SIA: an undecoded memo is refused"); }
  { SiaTxInfo i = honest; i.memo = "xfg-htlc:hashlock:" + std::string(64, 'a') + ":timeout:" + std::to_string(TIP + window);
    check(!verdict(i, params), "SIA: a memo with another hashlock is refused"); }
  { SwapParams p = params; p.ctrTimeoutBlock = 0; check(!verdict(honest, p), "SIA: no negotiated timeout is refused"); }
  { SiaTxInfo i = honest; i.memo = "xfg-htlc:hashlock:" + hashHex(params) + ":timeout:" + std::to_string(TIP + window - 1);
    SwapParams p = params; p.ctrTimeoutBlock = TIP + window - 1;
    check(!verdict(i, p), "SIA: one block short of the runway is refused"); }
}

int main() {
  solVerification();
  tonVerification();
  siaVerification();
  std::printf("test_lock_verifiers_fail_closed: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
