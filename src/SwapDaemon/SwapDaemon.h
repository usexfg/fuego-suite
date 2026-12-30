// Copyright (c) 2017-2026 Fuego Developers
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

#pragma once

#include "CryptoNoteCore/SwapFunding.h"
#include <optional>
#include "OfferManager.h"
#include "StatusServer.h"
#include "SwapTypes.h"
#include "SwapStateMachine.h"
#include "Spv/SpvHeaderStore.h"
#include "SwapDatabase.h"
#include "SwapTxBuilder.h"
#include "SwapPeerProtocol.h"
#include "SwapP2P.h"
#include "FuegoRpcClient.h"
#include "PriceOracle.h"
#include "PriceWorker.h"
#include "DefiLlamaFeed.h"
#include "CoinGeckoFeed.h"
#include "PythFeed.h"
#include "../Logging/ILogger.h"
#include "../Logging/LoggerRef.h"
#include "CryptoNoteCore/Currency.h"
#include "ChainRegistry.h"

namespace CryptoNote {
  class SwapOfferRelay;
}

#include "NoteSwapSession.h"
#include "SwapFee.h"

#include <set>
#include <string>
#include <memory>
#include <optional>
#include <thread>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <map>
#include <vector>
#include <ctime>
#include <chrono>

namespace XfgSwap {

// Generic EVM adapter configuration. Chain identity, decimals, transaction
// envelope, and protocol status come from SwapPairCatalog; operators provide
// only deployment-specific runtime values here.
struct EvmChainConfig {
  SwapPair pair = SwapPair::ETH;
  uint64_t chainId = 0;
  std::string rpcUrl;
  std::string privateKeyHex;
  std::string address;
  std::string ptlcRegistry;
};

// Configuration for counterparty chain RPC endpoints.
// Pass to SwapDaemon constructor to wire per-chain clients.
// Leave host empty ("") for any chain that is not in use.
struct ChainClientConfig {
  // Consensus network for every endpoint and deployment in this file. Older
  // mainnet-only configs omit this field and therefore retain the historical
  // mainnet default; testnet/dev profiles must state "testnet" explicitly.
  std::string network = "mainnet";

  // Every EVM pair is configured here, keyed by catalog key under the
  // `evm_chains` JSON object. The flat per-chain EVM fields are retired: the
  // loader rejects them with a pointer to the matching evm_chains key.
  std::vector<EvmChainConfig> evmChains;

  // Pyth on-chain price contract used as the corroborating price source.
  // All three or none; there is no default endpoint or contract.
  std::string pythRpcUrl;
  std::string pythContract;
  uint64_t    pythChainId = 0;

  // BCH
  std::string bchHost;
  uint16_t    bchPort     = 8332;
  std::string bchRpcUser;
  std::string bchRpcPass;
  std::string bchWif;          // WIF-encoded private key for HTLC signing
  std::string bchNetwork;       // main | test | signet | regtest (full-node mode)

  // BCH SPV mode — when bchMode == "spv", use ElectrumSpvClient instead of RPC
  std::string bchMode;                         // "rpc" (default) or "spv"
  std::vector<std::string> bchSpvServers;      // "host:port" strings
  size_t    bchSpvMinServers  = 1;             // min servers for cross-check
  uint64_t  bchSpvCheckpointHeight = 0;        // checkpoint anchor height
  std::string bchSpvCheckpointHash;            // checkpoint hash (display hex)

  // SOL
  std::string solHost;
  uint16_t    solPort     = 8899;
  std::string solProgramId;  // xfg_htlc program ID (base58)

  // XMR
  std::string xmrDaemonHost;
  uint16_t    xmrDaemonPort = 18081;
  std::string xmrWalletHost;
  uint16_t    xmrWalletPort = 18082;

  // XMR spend/view keys (64 hex chars each)
  std::string xmrSpendKeyHex;
  std::string xmrViewKeyHex;

  // Solana keypair JSON file path (as produced by `solana-keygen new`)
  std::string solKeypairPath;
  std::string solKeypairBase58;

  // DCR (Decred — hybrid PoW/PoS UTXO)
  std::string dcrHost;
  uint16_t    dcrPort     = 9108;
  std::string dcrRpcUser;
  std::string dcrRpcPass;
  std::string dcrWif;

  // DCR SPV mode — when dcrMode == "spv", use NeutrinoSpvClient instead of RPC
  std::string dcrMode;                         // "rpc" (default) or "spv"
  std::vector<std::string> dcrSpvServers;      // "host:port" strings
  size_t    dcrSpvMinServers  = 1;             // min servers for cross-check
  uint64_t  dcrSpvCheckpointHeight = 0;        // checkpoint anchor height
  std::string dcrSpvCheckpointHash;            // checkpoint hash (display hex)

  // BTC
  std::string btcHost;
  uint16_t    btcPort     = 8332;
  std::string btcRpcUser;
  std::string btcRpcPass;
  std::string btcWif;
  std::string btcNetwork;       // main | test | signet | regtest (full-node mode)

  // BTC SPV mode — when btcMode == "spv", use ElectrumSpvClient instead of RPC
  std::string btcMode;                         // "rpc" (default) or "spv"
  std::vector<std::string> btcSpvServers;      // "host:port" strings
  size_t    btcSpvMinServers  = 1;             // min servers for cross-check
  uint64_t  btcSpvCheckpointHeight = 0;        // checkpoint anchor height
  std::string btcSpvCheckpointHash;            // checkpoint hash (display hex)

  // LTC
  std::string ltcHost;
  uint16_t    ltcPort     = 9332;
  std::string ltcRpcUser;
  std::string ltcRpcPass;
  std::string ltcWif;
  std::string ltcNetwork;       // main | test | signet | regtest (full-node mode)

  // LTC SPV mode — when ltcMode == "spv", use ElectrumSpvClient instead of RPC
  std::string ltcMode;                         // "rpc" (default) or "spv"
  std::vector<std::string> ltcSpvServers;      // "host:port" strings
  size_t    ltcSpvMinServers  = 1;             // min servers for cross-check
  uint64_t  ltcSpvCheckpointHeight = 0;        // checkpoint anchor height
  std::string ltcSpvCheckpointHash;            // checkpoint hash (display hex)

  // KMD
  std::string kmdHost;
  uint16_t    kmdPort     = 7771;
  std::string kmdRpcUser;
  std::string kmdRpcPass;
  std::string kmdWif;

  // KMD SPV mode — when kmdMode == "spv", use ElectrumSpvClient instead of RPC
  std::string kmdMode;                         // "rpc" (default) or "spv"
  std::vector<std::string> kmdSpvServers;      // "host:port" strings
  size_t    kmdSpvMinServers  = 1;             // min servers for cross-check
  uint64_t  kmdSpvCheckpointHeight = 0;        // checkpoint anchor height
  std::string kmdSpvCheckpointHash;            // checkpoint hash (display hex)

  // Sia (SC) — siad / walletd
  std::string siaHost;
  uint16_t    siaPort = 9980;
  std::string siaApiPassword;

  // DOGE (Dogecoin — pre-SegWit UTXO, P2SH + legacy sighash)
  std::string dogeHost;
  uint16_t    dogePort     = 22556;
  std::string dogeRpcUser;
  std::string dogeRpcPass;
  std::string dogeWif;         // WIF-encoded private key (mainnet prefix 0x9E)

  // DASH (Dash — pre-SegWit UTXO, P2SH + legacy sighash)
  std::string dashHost;
  uint16_t    dashPort     = 9998;
  std::string dashRpcUser;
  std::string dashRpcPass;
  std::string dashWif;         // WIF-encoded private key (mainnet prefix 0xCC)
  bool        dashTestnet = false;

  // ZEC (Zcash — transparent-only, v4 tx serialization + legacy sighash)
  std::string zecHost;
  uint16_t    zecPort      = 8232;
  std::string zecRpcUser;
  std::string zecRpcPass;
  std::string zecWif;          // WIF-encoded private key (mainnet prefix 0x80)
  bool        zecTestnet = false;

  // ZANO (CryptoNote — shared 2-of-2 address via view-key adaptor scheme)
  std::string zanoDaemonHost;
  uint16_t    zanoDaemonPort = 11211;
  std::string zanoWalletHost;
  uint16_t    zanoWalletPort = 0;   // operator passes --rpc-bind-port
  std::string zanoSpendKeyHex;
  std::string zanoViewKeyHex;

  // TON (The Open Network — TVM, account-based, FunC contracts)
  std::string tonHost;
  uint16_t    tonPort       = 2990;
  std::string tonRpcUser;
  std::string tonRpcPass;
  std::string tonWalletKey;           // hex-encoded Ed25519 seed
  std::string tonHtlcAddress;         // deployed HTLC contract address
  int         tonWorkchain   = 0;

  // DOT (Polkadot Relay — Substrate, SS58 prefix 0)
  std::string dotHost;
  uint16_t    dotPort       = 9933;
  std::string dotAddress;           // SS58 address
  std::string dotSeedPhrase;        // Substrate seed phrase or hex seed

  // XFG wallet key for signing managed offers (hex-encoded 64-char Ed25519 secret key)
  std::string xfgSecretKeyHex;
  std::string xfgViewKeyHex;

  // Fuego wallet RPC config for escrow funding
  std::string xfgWalletRpcHost;
  uint16_t    xfgWalletRpcPort = 0;
  std::string xfgWalletRpcUser;
  std::string xfgWalletRpcPass;
};

class SwapDaemon {
  friend struct SwapDaemonTestAccess;
  // Pairs a test has opened. Only SwapDaemonTestAccess writes this: no
  // configuration, flag or environment variable reaches it.
  std::set<uint8_t> m_pairsOpenedForTest;
  bool openForNewSwaps(uint8_t pair) const;
public:
  // The buyer's claims are sent at once instead of spread over several blocks.
  void setClaimAllAtOnce(bool value) { m_claimAllAtOnce = value; }

  // Construct with only the Fuegod connection.  Chain clients are disabled;
  // processSwap() will log a warning and skip counterparty-chain steps.
  SwapDaemon(const std::string& fuegodHost, uint16_t fuegodPort,
             const std::string& dataDir, Logging::ILogger& logger);

  // Construct with Fuegod connection and counterparty chain RPC config.
  // For any chain whose host is empty the corresponding client is not created.
  SwapDaemon(const std::string& fuegodHost, uint16_t fuegodPort,
             const std::string& dataDir, Logging::ILogger& logger,
             const ChainClientConfig& chainCfg,
             const std::string& network = "mainnet",
             const std::string& profile = "mainnet");

  SwapDaemon(const std::string& fuegodHost, uint16_t fuegodPort,
             const std::string& dataDir, Logging::ILogger& logger,
             const std::string& network,
             const std::string& profile = "mainnet");

  ~SwapDaemon();

  // Load persisted non-terminal swaps, log recovery summary, and start the
  // background tick thread.  Call once after construction.
  // p2pPort: swap peer protocol listen port (0 = disable P2P).
  // p2pBind: bind address (default loopback).
  void start(uint16_t p2pPort = 18901, const std::string& p2pBind = "127.0.0.1");

  // Stop the background tick thread and P2P.  Safe to call multiple times.
  void stop();

  // Send a signed PeerMessage to the swap's peerEndpoint over SwapP2P.
  // Returns false if P2P is down, peerEndpoint empty, or send fails.
  bool deliverPeerMessage(const PeerMessage& msg);
  // The corroborating price source: Pyth when configured, because DeFiLlama
  // and CoinGecko resolve the same CoinGecko ids; CoinGecko otherwise.
  PriceFeed* corroboratingFeed(const ChainClientConfig& chainCfg);
  // Alice → Bob: signed notice of where the counterparty lock is (F22).
  void announceCounterpartyLock(const SwapParams& params);
  // Bob: bind the first lock notice; reject a conflicting one.
  bool acceptCounterpartyLockNotice(SwapStateMachine& sm, const MsgCtrLocked& notice);

  void setWalletRpc(const std::string& host, uint16_t port, const std::string& user, const std::string& password);

  void setSwapRelay(CryptoNote::SwapOfferRelay* relay) { m_swapRelay = relay; }

  // Forward fuegod swap-control token to the RPC client (X-Swap-Token header).
  void setSwapControlToken(const std::string& token) { m_rpc.setSwapControlToken(token); }

  // Set SOCKS5 proxy for P2P transport (e.g. Tor).
  void setSocks5Proxy(const std::string& proxy);

  // Publicly reachable swap P2P endpoint (host:port) advertised to takers in
  // fill results so they can reach this maker for AFK completion messages.
  void setPublicEndpoint(const std::string& endpoint) { m_publicEndpoint = endpoint; }

  void setMakerKeys(const Crypto::SecretKey& sk, const Crypto::PublicKey& pk);
  bool loadOfferConfig(const std::string& jsonPath);

  OfferManager& offerManager() { return *m_offerManager; }

  bool startStatusServer(uint16_t port);

  std::string buildStatusJson();
  // Oracle and per-feed health for the status endpoint. Reads only the worker's
  // published snapshot, so it never blocks on the network.
  std::string buildPriceStatusJson();
  std::string buildChainCatalogJson();

  struct ChainReadiness {
    bool configured = false;
    bool ready = false;
    std::string error;
  };
  ChainReadiness getChainReadiness(SwapPair pair, SwapRole role, bool refresh = false);

  // Gate A: can this node actually fund an escrow right now?
  // Fails CLOSED -- an unreachable or unparseable wallet RPC means "cannot prove
  // funding", never "funded". Cached briefly because OfferManager::tick consults this
  // once per offer per block, and a wallet RPC call per offer would be far too chatty.
  struct FundingReadiness {
    bool        funded = false;
    uint64_t    available = 0;
    std::string error;
  };
  FundingReadiness getFundingReadiness(uint64_t requiredAtomic, bool refresh = false);

  struct SwapFundingTotals {
    uint64_t escrow = 0;
    uint64_t fee = 0;
    std::vector<std::string> savedSales;
  };
  // What the seller's wallet answered about funding a swap; `refusal` is empty when it can.
  struct SwapFundingState {
    bool answered = false;
    uint64_t xfgAmount = 0;
    std::string swapId;
    CryptoNote::SwapFundingReport report;
    std::string refusal;
    bool ready() const { return answered && report.status == CryptoNote::SwapFundingStatus::Ready; }
  };
  bool swapFundingTotals(uint64_t xfgAmount, const std::string& swapId, SwapFundingTotals& totals);
  SwapFundingState checkSwapFunding(uint64_t xfgAmount, const std::string& swapId);
  bool offerCanBeFunded(uint64_t xfgAmount);
  uint64_t blockSeconds() const { return m_currency.difficultyTarget(); }
  // Sends only after the user's approval: nothing in the daemon calls it on its own.
  // `swapId` names a saved sale the split is for, or is empty for a new one.
  // `mayHaveBeenSent` says that a failure leaves it open whether the split went out.
  bool splitSwapOutputs(uint64_t xfgAmount, const std::string& swapId, uint64_t maxFee, std::string& txHash,
                        uint64_t& fee, std::string& error, bool* mayHaveBeenSent = nullptr,
                        uint64_t* neededFee = nullptr);

  // Start a new swap as initiator (Bob: has XFG, wants counterparty coin).
  // `funding` receives the wallet's answer when the swap is a sale.
  bool initiate(SwapParams& params, SwapFundingState* funding = nullptr);

  // Accept an incoming swap proposal.
  struct AcceptResult {
    bool success;
    std::string warning;
    std::optional<SwapFundingState> funding = std::nullopt;
  };
  AcceptResult accept(const std::string& swapId);
  
  // Handle an incoming swap request from a taker for a soft order
  bool handleSwapRequest(const std::string& offerId, uint64_t amount,
                         const std::string& takerPubKey, const std::string& proofOfFunds);

  // Returns active AFK offers that are still valid (>= 1 hour remaining)
  std::vector<SwapStateMachine> getActiveAfkOffers();

  // Scan active swaps and refund any that have timed out.

  bool checkTimeouts();

  // Advance a specific swap to its next state based on chain observations.
  bool processSwap(const std::string& swapId);
  bool processSwap(SwapStateMachine& sm);  // avoids duplicate DB load in tick loop

  // Print a summary of all swaps.
  void listSwaps();

  // Print detailed info about a specific swap.
  void showSwap(const std::string& swapId);

   // Attempt to refund a specific swap (if timeout has elapsed).
   bool refund(const std::string& swapId);
   bool clearPaymentIntent(const std::string& swapId);
  std::string recordLock(const std::string& swapId, const std::string& reference);

  // Access the price oracle for configuration.
  PriceOracle& priceOracle();
  PriceWorker& priceWorker() { return m_priceWorker; }

  // Produce an XMR reserve proof via the configured monero-wallet-rpc
  // (taker side; the maker verifies with check_reserve_proof).
  bool getXmrReserveProof(const std::string& address, const std::string& message,
                          std::string& signature);

  // Access the swap database (for RPC server).
  SwapDatabase& database() { return m_db; }
  const SwapDatabase& database() const { return m_db; }

  // Access a chain client for RPC enrichment (null if chain not configured).
  IChainClient* getChainClient(SwapPair pair) const { return m_chainRegistry.getClient(pair); }

 private:
  // A caller-supplied key constrains the first signed KEY_EXCHANGE; it must
  // not make the pending swap appear to have exchanged keys already.
  static bool preparePeerIdentity(SwapParams& params);

  // Scan non-terminal swaps and warn about any stuck longer than threshold.
  // Called from checkTimeouts().
  void checkStuckSwaps();

  static constexpr int SWAP_STUCK_THRESHOLD_ESCROW_SECS = 1800;  // 30 min
  static constexpr int SWAP_STUCK_THRESHOLD_KEYS_SECS   = 600;   // 10 min

  // Generate a unique swap ID from the current time and random data.
  std::string generateSwapId();

  // Per-state handlers extracted from processSwap for readability
  bool handlePreSigsReady(SwapStateMachine& sm);
  bool handleSecretRevealed(SwapStateMachine& sm);
  bool handleCtrLocked(SwapStateMachine& sm);
  bool handleEscrowFunded(SwapStateMachine& sm, uint32_t currentHeight);
  bool handleWaitingSpv(SwapStateMachine& sm);
  void replaceStalledClaim(SwapStateMachine& sm, IChainClient* client);
  void withdrawClaimThatNeverLeft(SwapStateMachine& sm);
  // What a sent claim changed in its record.
  struct SentClaim {
    std::set<std::string> replaces;  // claim ids the record may hold for this one to apply
    std::string txId;
    std::string slot;
    bool hasSlot = false;
    uint64_t submittedHeight = 0;
    uint64_t sentAt = 0;
    std::string chainState;
    bool revealedToPeer = false;

    bool fits(const SwapParams& record) const;
    void applyTo(SwapParams& record) const;
    SentClaim then(const SentClaim& later) const;
  };
  static SentClaim sentFrom(const SwapStateMachine& sm);
  // Saves it, or keeps it in memory until a later pass can.
  bool saveSentClaim(SwapStateMachine& sm, const SentClaim& sent);
  void applyUnsavedClaim(SwapStateMachine& sm);
  std::map<std::string, SentClaim> m_unsavedClaims;
  // The counterparty terms for a claim, with the slot saved as it changes.
  SwapParams claimTerms(SwapStateMachine& sm, bool secretIsPublic = false);
  // The terms to lock with: the lock is sent only once its slot is on disk.
  SwapParams lockTerms(SwapStateMachine& sm);
  // Records `reference` as this swap's own lock once the chain matches it.
  std::string takeOwnLock(SwapStateMachine& sm, IChainClient& client, const std::string& reference);
  void keepClaimSlot(SwapStateMachine& sm, const ChainClientResult& result);
  void keepClaimAlive(SwapStateMachine& sm, IChainClient* client);
  bool withdrawUnsentClaimIntent(SwapStateMachine& sm, const std::string& chainName,
                                 const std::string& reason);
  IChainClient::PointLockSupport pointLockSupport(SwapPair pair) const;
  bool pointLockAvailable(SwapPair pair) const;
  bool handleSecretConfirmedSpv(SwapStateMachine& sm);
  bool handleAfkAccepted(SwapStateMachine& sm);

  // Shared ring-sig finalization logic for ADAPTOR_SECRET_REVEALED and
  // ADAPTOR_SECRET_CONFIRMED_SPV (both perform the same spend flow).
  bool finalizeEscrowSpend(SwapStateMachine& sm, const std::string& logContext);

  // Verify that the escrow funding tx exists and contains an output
  // with the expected amount to the joint escrow key.
  // Returns true if the escrow is confirmed on chain.
  bool verifyEscrowFunding(const SwapParams& params);
  bool resolveEscrowGlobalIndex(SwapParams& params);

  // Why new swaps are refused at the node's next block height; empty when allowed.
  std::string newSwapRefusalFromNode();
  std::string upgradeRefusal(uint32_t refundHeight);
  bool refundFundedLeg(SwapStateMachine& sm, uint32_t currentHeight);

  Crypto::Hash claimSessionMessage(SwapParams& params);

  // XMR leg: generate the per-swap XMR keypair once and exchange key
  // material with the peer (XMR_KEYS). Runs from ADAPTOR_KEYS_EXCHANGED.
  bool handleXmrKeyExchange(SwapStateMachine& sm);

  // XMR leg: reveal our spend share to the peer. Alice reveals after the
  // XFG claim is on-chain; Bob reveals after the timeout. Returns true
  // once sent.
  bool revealXmrShare(SwapStateMachine& sm);

  // Applies only to new swaps and offers. Recovery of an existing swap keeps
  // access to its chain client even if current configuration is incomplete.
  bool hasConfirmedCounterpartyClaim(const SwapParams& params,
                                      IChainClient* client);

  SwapParams counterChainTerms(const SwapParams& params) const;
  std::string noteSwapAmountRefusal(const SwapParams& params) const;
  uint64_t noteSwapFunderCost(uint64_t xfgAmount) const;
  NoteSwapSession noteSession(SwapParams& params, bool refundRound) const;
  MinimumFee noteMinimumFee() const;
  void sendKeyExchange(const SwapParams& params);
  bool sendAdaptorExchange(const SwapParams& params);
  void sendNoteMessage(const SwapParams& params, PeerMessage& message);
  void announceNoteFunding(const SwapParams& params);
  bool findNotePayment(const SwapParams& params, bool feeNotes, SwapPayment& payment);
  bool findNoteFundings(const SwapParams& params, SwapPayment& escrow, SwapPayment& fee);
  void recordPartialFunding(SwapStateMachine& sm);
  bool fundNotes(SwapStateMachine& sm, bool feeNotes);
  void reportFundingStall(const SwapParams& params);
  // `funding` pays every note as agreed; `paying` pays any of them.
  bool findRequestedFunding(const NoteEscrowRecord& record, bool feeNotes, std::optional<Crypto::Hash>& funding,
                            std::optional<Crypto::Hash>* paying = nullptr);
  bool requestedFundingWasNeverSent(const SwapParams& params, bool feeNotes);
  bool completeNoteSpends(SwapStateMachine& sm, uint32_t height);
  bool sendNoteFee(const SwapParams& params, uint32_t height);
  bool settleFunderFee(SwapStateMachine& sm, uint32_t height);
  bool noteDecoys(const NoteEscrowRecord& record, uint64_t amount, std::vector<RandomOutputEntry>& decoys);
  bool buildNoteRings(const NoteEscrowRecord& record, std::vector<SwapNoteRingMembers>& rings);
  enum class RingState { Sound, Unknown, Locked, Differs, Unusable };
  using RingMember = std::pair<uint64_t, uint32_t>;
  RingState checkNoteRings(const NoteEscrowRecord& record, bool refundRound, RingMember* locked = nullptr);
  bool ringFaultIsFinal(const std::string& swapId, RingState rings, const RingMember& locked);
  bool giveUpNoteSwap(SwapStateMachine& sm);
  bool waitingForFeeFunding(const SwapParams& params);
  bool noteRefundRingMoved(const NoteEscrowRecord& record);
  bool counterLockWentBack(const SwapParams& params);
  bool noteClaimBackedByTheChain(const SwapParams& params);
  bool noteRefundOpenAfterClaim(const SwapParams& params, uint32_t height);
  void followNoteRefund(SwapStateMachine& sm);
  void supersedeSavedRefund(SwapParams& params);
  bool noteRefundSettled(const SwapParams& params);
  bool allNotesSpent(const SwapParams& params, bool& known);
  bool sendNoteSpends(SwapStateMachine& sm, SwapState settled);
  std::string noteClaimRefusal(uint64_t xfgAmount) const;
  bool anyNoteSpent(const NoteEscrowRecord& record, bool& known);
  bool trackNoteFunding(SwapStateMachine& sm, SwapPayment& payment);
  bool fundNoteSwap(SwapStateMachine& sm);
  bool setUpNoteSwap(SwapStateMachine& sm);
  bool advanceNoteRound(SwapStateMachine& sm, bool refundRound);
  std::string noteTimingRefusal(const SwapParams& params, uint32_t leadBlocks);
  std::string noteFundedRefusal(const SwapParams& params, const SwapPayment& payment);
  std::string noteLockRefusal(SwapStateMachine& sm);
  bool adoptSentLock(SwapStateMachine& sm);
  bool lockNoteCounterChain(SwapStateMachine& sm);
  bool claimNotes(SwapStateMachine& sm);
  bool resendNoteClaim(SwapStateMachine& sm, IChainClient* client);
  void resendRevertedClaim(SwapStateMachine& sm, IChainClient* client);
  bool settleNoteSpend(SwapStateMachine& sm, const std::string& txId, const std::string& txHex, SwapState settled);
  bool refundNoteEscrow(SwapStateMachine& sm);
  bool advanceCooperativeNoteRefund(SwapStateMachine& sm);
  bool processNoteSwap(SwapStateMachine& sm, uint32_t height);
  bool handleNoteMessage(SwapStateMachine& sm, const PeerMessage& msg);

  // Swaps whose unfinished claim was reported as past the lock's deadline.
  std::set<std::string> m_claimsPastDeadline;
  time_t m_refusalsListedAt = 0;
  void listRefusedRecords();

  // Save with conflict-retry. saveSwap() now fails when the on-disk record
  // advanced concurrently (P2P writeback between our load and save). For
  // steps with IRREVERSIBLE external side effects (escrow funding already
  // broadcast, spend/refund tx already broadcast), losing the update would
  // cause a double-fund or a re-broadcast. On conflict this reloads the
  // latest record, re-applies our fields via `apply`, and saves again.
  // apply must be idempotent and must capture its inputs BY VALUE (the
  // caller's SwapParams reference may be invalidated by the reload).
  // Called before anything is sent. False, and nothing may be sent, unless the
  // record is open, still the one on disk, and saved.
  bool saveIntent(SwapStateMachine& sm);
  // For a claim whose t is already public: it goes out although the record
  // cannot be saved, at most once in 180 s.
  bool allowUnsavedClaim(SwapStateMachine& sm);
  bool maySendPublicClaim(SwapStateMachine& sm) { return saveIntent(sm) || allowUnsavedClaim(sm); }

  template <typename F>
  bool saveSwapMerged(SwapStateMachine& sm, F&& apply) {
    const std::string swapId = sm.params().swapId;
    apply(sm);
    for (int attempt = 0; attempt < 5; ++attempt) {
      if (m_db.saveSwap(sm)) return true;
      SwapStateMachine latest;
      if (!m_db.loadSwap(swapId, latest)) return false;
      // Nobody else saved meanwhile, so it is the write that fails.
      if (latest.recordVersion() == sm.recordVersion()) return false;
      apply(latest);
      sm = std::move(latest);
    }
    return false;
  }

  // Returns the resolved XFG address. If input is an alias (@name or short name),
  // resolves via RPC. If already an address, returns as-is. Returns "" on failure.
  std::string resolveAddressOrAlias(const std::string& input);

  // Applies only to creating/offering/accepting new swaps. Existing records
  // keep their client for claim/refund even when current readiness fails.
  bool canStartNewSwap(SwapPair pair, SwapRole role, std::string* reason = nullptr,
                       bool refresh = true);

  // Legacy 2-of-2 KeyOutput escrows (funded before v11 escrow outputs) are
  // spent only by the collaborative ring signature. The owner of the
  // destination leads: it picks the ring and the 0x09 decision.
  enum class EscrowRoute { Cooperative, Unresolved };
  enum class CooperativeProgress { Failed, Waiting, Broadcast };
  struct CooperativeEscrowSpend {
    std::string txType;  // "spend" (claim to Alice) or "refund" (to Bob)
    SwapRole leader;
    SwapTxBuilder::CooperativeSpendTerms terms;
  };

  EscrowRoute escrowSpendRoute(const SwapParams& params);
  void cooperativeClaim(const SwapParams& params, CooperativeEscrowSpend& spend);
  void cooperativeRefund(const SwapParams& params, CooperativeEscrowSpend& spend);
  CooperativeProgress advanceCooperativeEscrowSpend(SwapStateMachine& sm, const CooperativeEscrowSpend& spend);
  bool sendLeaderRoundOne(SwapStateMachine& sm, const CooperativeEscrowSpend& spend);
  bool sendFollowerRoundOne(SwapStateMachine& sm);
  void sendRoundOne(const SwapParams& params);
  bool sendRoundTwo(SwapStateMachine& sm, const CooperativeEscrowSpend& spend);
  bool broadcastCooperativeEscrowSpend(const SwapParams& params, const CooperativeEscrowSpend& spend);
  bool recordCooperativeBroadcast(SwapStateMachine& sm, const CooperativeEscrowSpend& spend,
                                  uint32_t currentHeight);

  // Handle an incoming peer message for an active swap.
  bool handlePeerMessage(const PeerMessage& msg);

  // Feed TWAP/oracle from a completed swap (local authenticated path only).
  void recordCompletedTrade(const SwapStateMachine& sm);

  void refreshHearthPrice();
  PairQuote currentPairQuote(SwapPair pair, bool refresh);
  bool validateNewSwapRate(const SwapParams& params, std::string& reason,
                           bool refresh);

  // Background tick thread — runs checkTimeouts + processSwap every 30 s
  void tickLoop();
  // What start() does with the swaps already on disk.
  void recoverSwaps(uint32_t currentHeight);

  // Inbound SwapP2P callback: payload is serializePeerMessage() JSON.
  void onP2pMessage(const SwapMessage& msg);

  static constexpr int TICK_INTERVAL_SECS = 30;

   CryptoNote::Currency m_currency;
   FuegoRpcClient m_rpc;
   SwapDatabase m_db;
   PriceOracle m_oracle;
  PricePolicy   m_pricePolicy;
  DefiLlamaFeed m_defiLlamaFeed;
  CoinGeckoFeed m_coinGeckoFeed;
  PythFeed      m_pythFeed;
  PriceWorker   m_priceWorker;
   Logging::LoggerRef m_logger;
   ChainRegistry m_chainRegistry;
   struct ReadinessCacheEntry {
     ChainReadiness value;
     std::chrono::steady_clock::time_point checkedAt;
   };
   std::mutex m_readinessMutex;

  // Cached wallet balance. Not keyed by pair: spendable XFG is a wallet-wide quantity,
  // so one entry serves every pair and the per-call work is a single comparison.
  // `present` means "there is a cacheable entry"; `ok` is whether the fetch behind it
  // succeeded. These MUST be separate. An earlier version collapsed them into one
  // `valid` flag, so the failure path wrote an entry that the cache-hit test could never
  // match -- making the failure cache write-only. A down wallet RPC then produced one RPC
  // per offer per block, amplifying an outage into the tick thread.
  struct FundingCacheEntry {
    bool        present = false;
    bool        ok = false;
    uint64_t    available = 0;
    std::chrono::steady_clock::time_point checkedAt{};
  };
  FundingCacheEntry m_fundingCache;
  struct OfferFundingCache {
    std::chrono::steady_clock::time_point checkedAt;
    bool fundable = false;
  };
  std::map<uint64_t, OfferFundingCache> m_offerFunding;
  // Held from a sale's funding check until the sale is saved.
  SwapLock m_saleMutex{LockRank::SALE, m_db.dataDir() + "/sale.guard"};
  // Why each sale's funding was last not sent, so a tick says it once.
  std::map<std::string, int> m_fundingStalls;
  // What was last said under each key, and when.
  std::map<std::string, std::pair<std::string, std::chrono::steady_clock::time_point>> m_said;
  std::mutex m_saidMutex;
  std::map<std::string, std::chrono::steady_clock::time_point> m_unsavedClaimSentAt;
  // True at first, when the message changes and hourly after that.
  bool sayNow(const std::string& key, const std::string& message);
   std::map<std::pair<SwapPair, SwapRole>, ReadinessCacheEntry> m_readinessCache;
   std::unique_ptr<SwapP2P> m_p2p;

    CryptoNote::SwapOfferRelay* m_swapRelay = nullptr;
    std::unique_ptr<OfferManager> m_offerManager;
    std::unique_ptr<StatusServer> m_statusServer;

    Crypto::SecretKey m_makerSecretKey;
    Crypto::PublicKey m_makerPublicKey;
    Crypto::SecretKey m_makerViewSecretKey;
    bool m_makerKeysSet = false;
    bool m_claimAllAtOnce = false;

    // Publicly reachable swap P2P endpoint advertised in AFK fill results.
    std::string m_publicEndpoint;
    std::string m_network = "mainnet";
    std::string m_profile = "mainnet";

    std::string m_xfgWalletRpcHost;
    uint16_t m_xfgWalletRpcPort = 0;
    std::string m_xfgWalletRpcUser;
    std::string m_xfgWalletRpcPass;

   struct TakerRecord {
     std::vector<time_t> requestTimes;
     uint32_t failedSwaps = 0;
     time_t lastSeen = 0;
   };
   std::mutex m_takerMutex;
   std::map<std::string, TakerRecord> m_takerHistory;
   static constexpr uint32_t MAX_TAKER_REQUESTS_PER_HOUR = 5;
   static constexpr uint32_t TAKER_BAN_THRESHOLD = 3;
   // takerPubKey is self-asserted and free to mint, so an unbounded map is a
   // remote memory-exhaustion vector: every failed proof from a fresh key used
   // to leave a permanent entry. Entries expire by inactivity and the map is
   // hard-capped; a permanent ban was never worth anything anyway, since
   // rotating the key evades it.
   static constexpr time_t TAKER_RECORD_TTL_SECONDS = 7200;   // 2h since last activity
   static constexpr size_t MAX_TAKER_HISTORY_ENTRIES = 4096;

   bool isTakerRateLimited(const std::string& takerPubKey);
   void recordTakerFailure(const std::string& takerPubKey);

   // Prune stale taker history entries to free memory.
   void pruneTakerHistory();


   std::thread           m_tickThread;
   std::atomic<bool>     m_running{false};
   std::mutex            m_tickMutex;
   // Held by whoever advances, refunds or repairs a swap, sends included, in
   // this process or another. status and list take no guard.
   SwapLock m_swapMutex{LockRank::SWAP, m_db.dataDir() + "/swap.guard"};

    struct UnsavedLock {
      std::string reference;
      uint32_t vout = 0;
      std::string chainState;
    };
    std::map<std::string, UnsavedLock> m_unsavedLocks;
    struct LockedSince {
      std::pair<uint64_t, uint32_t> member;
      uint32_t height = 0;
    };
    std::map<std::string, LockedSince> m_lockedRingMembers;
    bool saveCounterpartyLock(SwapStateMachine& sm, const ChainClientResult& lock);
    bool keepUnsavedLock(SwapStateMachine& sm);
    std::condition_variable m_tickCv;

    // SPV header stores for Neutrino clients (must outlive the chain clients)
    std::map<SwapPair, std::shared_ptr<SpvHeaderStore>> m_spvHeaderStores;
};

// Load a ChainClientConfig from a JSON file.
// Returns true on success; sets errorMsg on failure.
bool loadChainClientConfig(const std::string& path,
                            ChainClientConfig& out,
                            std::string& errorMsg);

} // namespace XfgSwap
