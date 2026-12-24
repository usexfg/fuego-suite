// The v11 ring minimum: a ring has at least min(ring minimum, outputs of its amount and asset
// usable LAG blocks earlier) distinct members, at the mainnet minimum of 8.

#include <chrono>
#include <fstream>
#include <random>

#include "CoreTestNode.h"
#include "CryptoNoteCore/TransactionExtra.h"
#include "CryptoNoteCore/TransactionUtils.h"
#include "Rpc/CoreRpcServerCommandsDefinitions.h"
#include "crypto/crypto.h"

namespace {

constexpr uint32_t V11_HEIGHT = 260;
constexpr uint32_t LAG = parameters::RING_COUNT_LAG_BLOCKS;
constexpr uint32_t FUNDING_HEIGHT = 40;
constexpr size_t RING_MINIMUM = 8;
constexpr uint8_t V10 = BLOCK_MAJOR_VERSION_10;
constexpr uint8_t V11 = BLOCK_MAJOR_VERSION_11;

Crypto::PublicKey freshKey() {
  Crypto::PublicKey key;
  Crypto::SecretKey secret;
  Crypto::generate_keys(key, secret);
  return key;
}

Crypto::PublicKey offCurveKey() {
  Crypto::PublicKey key{};
  for (uint8_t candidate = 2; Crypto::check_key(key) || key.data[0] == 0; ++candidate) key.data[0] = candidate;
  return key;
}

struct Note {
  SpendableOutput spendable;
  uint32_t globalIndex = 0;
};

struct RingNode {
  TestNode node;
  uint32_t nextSource = 1;

  explicit RingNode(uint32_t v11Height = V11_HEIGHT) : node(v11Height) {
    node.currency.m_testnetMinMixin = RING_MINIMUM;
    node.currency.m_v10HeatwaveRefusalHeight = std::numeric_limits<uint32_t>::max();
  }

  Blockchain& chain() { return node.chain(); }

  // Coinbase outputs, spent with rings of one: allowed below v11 only.
  std::vector<SpendableOutput> coinbaseSources(uint64_t needed) {
    std::vector<SpendableOutput> sources;
    for (uint64_t total = 0; total < needed; total += sources.back().amount) {
      sources.push_back(node.largestCoinbaseOutputOfBlock(nextSource++));
    }
    return sources;
  }

  Transaction fundingTransaction(const std::vector<uint64_t>& amounts, uint64_t unlockTime = 0,
                                 std::vector<SpendableOutput>* spent = nullptr) {
    uint64_t needed = 0;
    for (uint64_t amount : amounts) needed += amount;
    needed += node.currency.minimumFee(V11, amounts.size()) * 2;
    std::vector<TransactionSourceEntry> sources;
    const std::vector<SpendableOutput> coinbase = coinbaseSources(needed);
    for (const SpendableOutput& spendable : coinbase) sources.push_back(spendable.source);
    if (spent != nullptr) *spent = coinbase;
    std::vector<TransactionDestinationEntry> destinations;
    for (uint64_t amount : amounts) destinations.emplace_back(amount, node.minerAddress());
    Transaction tx;
    Crypto::SecretKey txSecret;
    constructTransaction(node.minerAccount.getAccountKeys(), sources, destinations, {}, tx, unlockTime, node.log,
                         txSecret);
    return tx;
  }

  std::vector<Note> notesOf(const Transaction& tx, uint64_t amount) {
    std::vector<uint32_t> globalIndexes;
    chain().getTransactionOutputGlobalIndexes(getObjectHash(tx), globalIndexes);
    std::vector<Note> notes;
    for (size_t i = 0; i < tx.outputs.size(); ++i) {
      if (tx.outputs[i].amount != amount) continue;
      Note note;
      note.globalIndex = globalIndexes[i];
      note.spendable.amount = amount;
      note.spendable.source.amount = amount;
      note.spendable.source.realTransactionPublicKey = getTransactionPublicKeyFromExtra(tx.extra);
      note.spendable.source.realOutputIndexInTransaction = i;
      note.spendable.source.outputs.push_back(
          {globalIndexes[i], boost::get<KeyOutput>(tx.outputs[i].target).key});
      notes.push_back(note);
    }
    return notes;
  }

  std::vector<Note> fund(uint64_t amount, size_t count, uint64_t unlockTime = 0) {
    const Transaction tx = fundingTransaction(std::vector<uint64_t>(count, amount), unlockTime);
    if (!node.blockWithTransactionsConnects({tx})) return {};
    return notesOf(tx, amount);
  }

  // Spends the first of `members` in a ring of all of them, repeats included.
  Transaction spend(const std::vector<Note>& members) {
    TransactionSourceEntry source = members.front().spendable.source;
    std::vector<Note> sorted = members;
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const Note& a, const Note& b) { return a.globalIndex < b.globalIndex; });
    source.outputs.clear();
    for (const Note& member : sorted) source.outputs.push_back(member.spendable.source.outputs.front());
    for (size_t i = 0; i < sorted.size(); ++i) {
      if (sorted[i].globalIndex == members.front().globalIndex) source.realOutput = i;
    }
    Transaction tx;
    Crypto::SecretKey txSecret;
    std::vector<uint64_t> paid;
    const uint64_t amount = members.front().spendable.amount;
    splitIntoNotes(AssetType::XFG, amount - node.currency.minimumFee(V11, 16), paid);
    std::vector<TransactionDestinationEntry> destinations;
    for (uint64_t note : paid) destinations.emplace_back(note, node.minerAddress());
    constructTransaction(node.minerAccount.getAccountKeys(), {source}, destinations, {}, tx, 0, node.log, txSecret);
    return tx;
  }

  Transaction ring(const std::vector<Note>& notes, size_t size) {
    return spend(std::vector<Note>(notes.begin(), notes.begin() + size));
  }

  bool meets(const Transaction& tx, uint8_t version = V11) { return chain().ringsMeetMinimum(tx, version); }

  // The state push and pop keep equals the one the stored blocks give.
  bool stateMatchesChain() {
    UsableRingOutputs expected;
    for (uint32_t height = 0; height < chain().m_blocks.size(); ++height) {
      const auto block = chain().m_blocks[height];
      for (const auto& entry : block.transactions) {
        for (const auto& usable : chain().usableRingOutputsOf(entry.tx, height, block.bl.majorVersion)) {
          expected.add(usable);
        }
      }
    }
    return expected == chain().m_usableRingOutputs;
  }

  uint64_t usable(uint64_t amount, uint32_t height, uint64_t limit = 100) {
    SpendIndex index;
    index.amount = amount;
    return chain().m_usableRingOutputs.count(index, height, limit);
  }
};

void popTip(TestNode& node) {
  const Crypto::Hash tip = node.chain().getTailId();
  std::lock_guard<decltype(node.chain().m_blockchain_lock)> lock(node.chain().m_blockchain_lock);
  node.chain().popBlock(tip);
}

bool templateHolds(TestNode& node, const Transaction& tx) {
  const Block block = node.nextTemplate();
  return std::find(block.transactionHashes.begin(), block.transactionHashes.end(), getObjectHash(tx)) !=
         block.transactionHashes.end();
}

void testWhichOutputsCount() {
  RingNode ring;
  TEST(ring.node.ok);
  ring.node.currency.m_minedMoneyUnlockWindow = 6;
  constexpr uint32_t HEIGHT = 100;
  constexpr uint32_t AT_DEPTH = HEIGHT + 6;

  const auto from = [&](const TransactionOutputTarget& target, uint64_t unlockTime, uint8_t version, bool coinbase) {
    TransactionPrefix tx;
    tx.unlockTime = unlockTime;
    tx.inputs.push_back(coinbase ? TransactionInput(BaseInput{HEIGHT}) : TransactionInput(KeyInput{}));
    TransactionOutput output;
    output.amount = 5000000;
    output.target = target;
    tx.outputs.push_back(output);
    return ring.chain().usableRingOutputsOf(tx, HEIGHT, version);
  };
  const auto counts = [&](const std::vector<UsableRingOutput>& usable, uint32_t first) {
    return usable.size() == 1 && usable.front().usableFrom == first;
  };
  const auto key = [](const Crypto::PublicKey& point) { return TransactionOutputTarget(KeyOutput{point}); };
  const auto commitment = [](const Crypto::PublicKey& point, uint32_t term) {
    TransactionOutputCommitment output{};
    output.commitKey = point;
    output.term = term;
    return TransactionOutputTarget(output);
  };

  ring.node.currency.m_minedMoneyUnlockWindow = 0;
  TEST_NAMED("never in its own block", counts(from(key(freshKey()), 0, V11, false), HEIGHT + 1));
  ring.node.currency.m_minedMoneyUnlockWindow = 6;
  TEST_NAMED("key output at depth", counts(from(key(freshKey()), 0, V11, false), AT_DEPTH));
  TEST_NAMED("coinbase key output", counts(from(key(freshKey()), AT_DEPTH, V11, true), AT_DEPTH));
  TEST_NAMED("off-curve key", from(key(offCurveKey()), 0, V11, false).empty());
  TEST_NAMED("height lock", counts(from(key(freshKey()), HEIGHT + 50, V11, false), HEIGHT + 50));
  TEST_NAMED("height lock reached before depth", counts(from(key(freshKey()), HEIGHT + 2, V11, false), AT_DEPTH));
  TEST_NAMED("open timestamp lock", from(key(freshKey()), parameters::CRYPTONOTE_MAX_BLOCK_NUMBER, V11, false).empty());

  TEST_NAMED("HEAT note", counts(from(commitment(freshKey(), 0), 0, V11, false), AT_DEPTH));
  TEST_NAMED("off-curve commitment", from(commitment(offCurveKey(), 0), 0, V11, false).empty());
  TEST_NAMED("coinbase commitment", from(commitment(freshKey(), 0), 0, V11, true).empty());
  TEST_NAMED("pool XFG marker", from(commitment(freshKey(), parameters::DEPOSIT_TERM_POOL_XFG), 0, V11, false).empty());
  TEST_NAMED("pool HEAT marker", from(commitment(freshKey(), parameters::DEPOSIT_TERM_POOL_HEAT), 0, V11, false).empty());
  TEST_NAMED("DIGM", from(commitment(freshKey(), parameters::DIGM_TERM), 0, V11, false).empty());
  TEST_NAMED("pre-v11 burn", from(commitment(freshKey(), parameters::HEAT_TERM), 0, V10, false).empty());
  TEST_NAMED("HEAT minted from v11", counts(from(commitment(freshKey(), parameters::HEAT_TERM), 0, V11, false), AT_DEPTH));
  const uint32_t term = ring.node.currency.depositMinTerm();
  TEST_NAMED("CD from maturity", counts(from(commitment(freshKey(), term), 0, V11, false),
                                        std::max(HEIGHT + term, AT_DEPTH)));
  TEST(HEIGHT + term > AT_DEPTH);

  const auto heat = from(commitment(freshKey(), 0), 0, V11, false);
  const auto lp = from(commitment(freshKey(), parameters::DEPOSIT_TERM_LP), 0, V11, false);
  const auto xfg = from(key(freshKey()), 0, V11, false);
  TEST(heat.size() == 1 && lp.size() == 1 && xfg.size() == 1);
  if (heat.size() != 1 || lp.size() != 1 || xfg.size() != 1) return;
  TEST_NAMED("one count per asset", heat.front().index.asset != lp.front().index.asset);
  TEST_NAMED("key and commitment apart", !(heat.front().index == xfg.front().index));
}

void testSevenAndEightAtTheFork() {
  RingNode ring;
  TEST(ring.node.ok);
  TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
  constexpr uint64_t SEVEN = 123456789, NINE_LESS_ONE = 234567891;
  const std::vector<Note> seven = ring.fund(SEVEN, 7);
  const std::vector<Note> eight = ring.fund(NINE_LESS_ONE, 8);
  TEST(seven.size() == 7 && eight.size() == 8);
  if (seven.size() != 7 || eight.size() != 8) return;

  TEST(ring.node.mineUpTo(V11_HEIGHT));
  const Transaction small = ring.ring(eight, 1);
  TEST_NAMED("v10 keeps its verdict", ring.meets(small, V10));
  TEST_NAMED("v11 refuses it", !ring.meets(small, V11));
  TEST_NAMED("the last v10 block takes it", ring.node.blockWithTransactionsConnects({small}));
  TEST(ring.chain().getBlockMajorVersionForHeight(V11_HEIGHT) == V10);
  popTip(ring.node);
  Transaction taken;
  size_t blobSize = 0;
  uint64_t fee = 0;
  TEST(ring.node.daemonCore->m_mempool.take_tx(getObjectHash(small), taken, blobSize, fee));

  TEST(ring.node.mineUpTo(V11_HEIGHT + 1));
  TEST(ring.chain().getBlockMajorVersionForHeight(ring.node.height()) == V11);
  TEST_NAMED("the first v11 block refuses it", !ring.node.blockWithTransactionsConnects({small}));
  TEST_NAMED("so does the pool", !ring.node.poolAccepts(small));

  const Transaction sixOfSeven = ring.ring(seven, 6);
  const Transaction allSeven = ring.ring(seven, 7);
  const Transaction sevenOfEight = ring.ring(eight, 7);
  const Transaction allEight = ring.ring(eight, 8);
  TEST_NAMED("six of seven", !ring.node.poolAccepts(sixOfSeven) &&
                                 !ring.node.blockWithTransactionsConnects({sixOfSeven}));
  TEST_NAMED("seven of eight", !ring.node.poolAccepts(sevenOfEight) &&
                                   !ring.node.blockWithTransactionsConnects({sevenOfEight}));
  std::vector<Note> repeated(eight.begin(), eight.begin() + 7);
  repeated.push_back(eight[1]);
  TEST_NAMED("a repeated member is one member", !ring.meets(ring.spend(repeated)));

  TEST_NAMED("seven of seven", ring.node.poolAccepts(allSeven) && templateHolds(ring.node, allSeven));
  TEST_NAMED("eight of eight", ring.node.poolAccepts(allEight) && templateHolds(ring.node, allEight));
  TEST(ring.node.mineNext());
  TEST(ring.chain().haveTransaction(getObjectHash(allSeven)));
  TEST(ring.chain().haveTransaction(getObjectHash(allEight)));
  TEST(ring.stateMatchesChain());
}

void testDepthOfUsableOutputs() {
  RingNode ring;
  TEST(ring.node.ok);
  constexpr uint32_t WINDOW = 6;
  ring.node.currency.m_minedMoneyUnlockWindow = WINDOW;
  TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
  constexpr uint64_t AMOUNT = 123456789;
  const uint32_t fundedAt = ring.node.height();
  const std::vector<Note> notes = ring.fund(AMOUNT, 8);
  TEST(notes.size() == 8);
  if (notes.size() != 8) return;
  const Transaction alone = ring.ring(notes, 1);
  TEST(ring.node.mineUpTo(fundedAt + WINDOW + LAG - 1));
  TEST_NAMED("one block short of the depth", ring.meets(alone));
  TEST(ring.node.mineNext());
  TEST_NAMED("at the depth", !ring.meets(alone));
}

// Five outputs, then a sixth that opens at a height lock. A ring of the five holds for LAG blocks
// more, in the pool, the template and a block; then the pool drops it and takes a ring of six.
void testSmallerRingOutlivesANewOutput() {
  std::filesystem::path dir;
  constexpr uint32_t OPENS = V11_HEIGHT + 10;
  constexpr uint32_t EDGE = OPENS + LAG;
  Transaction tx;
  {
    RingNode ring;
    TEST(ring.node.ok);
    TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
    constexpr uint64_t AMOUNT = 123456789;
    std::vector<Note> notes = ring.fund(AMOUNT, 5);
    const std::vector<Note> sixth = ring.fund(AMOUNT, 1, OPENS);
    TEST(notes.size() == 5 && sixth.size() == 1);
    if (notes.size() != 5 || sixth.size() != 1) return;

    TEST(ring.node.mineUpTo(OPENS));
    tx = ring.spend(notes);
    TEST_NAMED("accepted when the sixth opens", ring.node.poolAccepts(tx));
    TEST_NAMED("and templated", templateHolds(ring.node, tx));
    Transaction taken;
    size_t blobSize = 0;
    uint64_t fee = 0;
    TEST(ring.node.daemonCore->m_mempool.take_tx(getObjectHash(tx), taken, blobSize, fee));

    TEST(ring.node.mineUpTo(EDGE - 1));
    TEST_NAMED("one block before the edge", ring.meets(tx));
    std::vector<Note> other = {notes[1], notes[0], notes[2], notes[3], notes[4]};
    const Transaction mined = ring.spend(other);
    TEST_NAMED("a block holds it", ring.node.blockWithTransactionsConnects({mined}));
    popTip(ring.node);
    TEST(ring.node.daemonCore->m_mempool.take_tx(getObjectHash(mined), taken, blobSize, fee));
    TEST(ring.stateMatchesChain());

    const Block without = ring.node.nextTemplate();
    TEST_NAMED("still accepted", ring.node.poolAccepts(tx));
    TEST_NAMED("still templated", templateHolds(ring.node, tx));
    std::vector<Note> six = notes;
    six.push_back(sixth.front());
    const Transaction replacement = ring.spend(six);
    TEST_NAMED("its key image is held", !ring.node.poolAccepts(replacement));
    TEST(ring.node.submitBlock(without));
    TEST(ring.node.height() == EDGE);

    TEST_NAMED("at the edge", !ring.meets(tx));
    TEST_NAMED("dropped from the pool", !ring.node.daemonCore->m_mempool.have_tx(getObjectHash(tx)));
    TEST_NAMED("a block holding it is refused", !ring.node.blockWithTransactionsConnects({tx}));
    TEST_NAMED("the ring of six is taken",
               ring.node.poolAccepts(replacement) && templateHolds(ring.node, replacement));
    TEST_NAMED("and mined", ring.node.mineNext() && ring.chain().haveTransaction(getObjectHash(replacement)));
    TEST_NAMED("one block past the edge", !ring.meets(tx));

    popTip(ring.node);
    popTip(ring.node);
    TEST(ring.node.height() == EDGE - 1);
    TEST_NAMED("accepted again after the pops", ring.meets(tx));
    TEST(ring.stateMatchesChain());
    ring.node.keepDirectory = true;
    dir = ring.node.dir;
  }
  TestNode reloaded(V11_HEIGHT, dir, true);
  reloaded.currency.m_testnetMinMixin = RING_MINIMUM;
  reloaded.blockClock += 12 * 60 * 60;
  TEST(reloaded.ok);
  TEST(reloaded.height() == EDGE - 1);
  TEST_NAMED("before the edge after a reload", reloaded.chain().ringsMeetMinimum(tx, V11));
  TEST(reloaded.mineUpTo(EDGE));
  TEST_NAMED("at the edge after a reload", !reloaded.chain().ringsMeetMinimum(tx, V11));
}

// An output that opened LAG blocks before the second v11 block counts in it and not in the first.
void testSmallerRingAcrossTheFork() {
  RingNode ring;
  TEST(ring.node.ok);
  TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
  constexpr uint64_t AMOUNT = 123456789;
  std::vector<Note> notes = ring.fund(AMOUNT, 5);
  const std::vector<Note> sixth = ring.fund(AMOUNT, 1, V11_HEIGHT + 2 - LAG);
  TEST(notes.size() == 5 && sixth.size() == 1);
  if (notes.size() != 5 || sixth.size() != 1) return;
  TEST(ring.node.mineUpTo(V11_HEIGHT + 1));
  TEST(ring.chain().getBlockMajorVersionForHeight(ring.node.height()) == V11);
  const Transaction five = ring.spend(notes);
  TEST_NAMED("first v11 block: four refused", !ring.meets(ring.ring(notes, 4)));
  TEST_NAMED("first v11 block: five taken", ring.node.poolAccepts(five) && templateHolds(ring.node, five));
  const Block without = [&] {
    Transaction taken;
    size_t blobSize = 0;
    uint64_t fee = 0;
    ring.node.daemonCore->m_mempool.take_tx(getObjectHash(five), taken, blobSize, fee);
    const Block block = ring.node.nextTemplate();
    ring.node.poolAccepts(five);
    return block;
  }();
  TEST(ring.node.submitBlock(without));
  TEST_NAMED("second v11 block: five refused", !ring.meets(five));
  TEST_NAMED("and dropped", !ring.node.daemonCore->m_mempool.have_tx(getObjectHash(five)));
}

// The template re-checks every entry.
void testTemplateRechecksEveryEntry() {
  std::filesystem::path dir;
  Transaction tx;
  {
    RingNode ring;
    TEST(ring.node.ok);
    TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
    const std::vector<Note> eight = ring.fund(123456789, 8);
    TEST(eight.size() == 8);
    if (eight.size() != 8) return;
    TEST(ring.node.mineUpTo(V11_HEIGHT + 2));
    tx = ring.ring(eight, 3);
    tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
    ring.node.daemonCore->handle_incoming_tx(toBinaryArray(tx), tvc, true, 0);
    TEST_NAMED("pooled", ring.node.daemonCore->m_mempool.have_tx(getObjectHash(tx)));
    TEST_NAMED("never templated", !templateHolds(ring.node, tx));
    ring.node.keepDirectory = true;
    dir = ring.node.dir;
  }
  TestNode reloaded(V11_HEIGHT, dir, true);
  reloaded.currency.m_testnetMinMixin = RING_MINIMUM;
  reloaded.blockClock += 12 * 60 * 60;
  TEST(reloaded.ok);
  TEST_NAMED("loaded with the pool", reloaded.daemonCore->m_mempool.have_tx(getObjectHash(tx)));
  TEST_NAMED("still never templated", !templateHolds(reloaded, tx));
  TEST(reloaded.mineNext());
  TEST(!reloaded.chain().haveTransaction(getObjectHash(tx)));
  TEST_NAMED("still pooled after the reload", reloaded.daemonCore->m_mempool.have_tx(getObjectHash(tx)));
}

void testStateAcrossFailedBlocksReorgsAndRestarts() {
  std::filesystem::path dir;
  UsableRingOutputs saved;
  {
    RingNode ring;
    TEST(ring.node.ok);
    TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
    constexpr uint64_t AMOUNT = 123456789;
    const std::vector<Note> seven = ring.fund(AMOUNT, 7);
    TEST(seven.size() == 7);
    if (seven.size() != 7) return;
    TEST(ring.node.mineUpTo(V11_HEIGHT + 2));
    const Transaction tx = ring.ring(seven, 7);
    const Transaction tooSmall = ring.ring(seven, 2);
    const UsableRingOutputs before = ring.chain().m_usableRingOutputs;
    TEST_NAMED("a refused block", !ring.node.blockWithTransactionsConnects({tx, tooSmall}));
    TEST_NAMED("leaves the state", ring.chain().m_usableRingOutputs == before);

    const Block empty = ring.node.nextTemplate();
    TEST(ring.node.submitBlock(empty));
    popTip(ring.node);
    TEST(ring.stateMatchesChain());

    Block rival = ring.node.nextTemplate();
    rival.timestamp = empty.timestamp + 1;
    TEST(ring.node.submitBlock(rival));
    TEST(ring.stateMatchesChain());
    popTip(ring.node);
    TEST(ring.stateMatchesChain());
    TEST(ring.usable(AMOUNT, ring.node.height()) == 7);
    TEST(ring.meets(tx));

    ring.node.keepDirectory = true;
    dir = ring.node.dir;
    saved = ring.chain().m_usableRingOutputs;
  }
  {
    TestNode reloaded(V11_HEIGHT, dir, true);
    reloaded.keepDirectory = true;
    TEST(reloaded.ok);
    TEST_NAMED("loaded from the cache", !reloaded.logHolds("Rebuilding cache"));
    TEST(reloaded.chain().m_usableRingOutputs == saved);
  }
  for (const auto& file : std::filesystem::directory_iterator(dir)) {
    if (file.path().filename().string().find("blockscache") != std::string::npos) std::filesystem::remove(file);
  }
  TestNode rebuilt(V11_HEIGHT, dir, true);
  TEST(rebuilt.ok);
  TEST_NAMED("rebuilt", rebuilt.logHolds("Rebuilding cache"));
  TEST(rebuilt.chain().m_usableRingOutputs == saved);
}

// The alternative chain path checks the merge mining tag, which the node's clock here outdates.
void seal(Block& block) {
  if (block.majorVersion < BLOCK_MAJOR_VERSION_2) return;
  TransactionExtraMergeMiningTag tag = boost::value_initialized<TransactionExtraMergeMiningTag>();
  get_aux_block_header_hash(block, tag.merkleRoot);
  block.parentBlock.baseTransaction.extra.clear();
  appendMergeMiningTagToExtra(block.parentBlock.baseTransaction.extra, tag);
}

void testChainSwitch() {
  RingNode ring;
  TEST(ring.node.ok);
  TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
  constexpr uint64_t AMOUNT = 123456789;
  const Transaction funding = ring.fundingTransaction(std::vector<uint64_t>(8, AMOUNT));
  const uint32_t split = ring.node.height();

  Block altOne = ring.node.nextTemplate();
  altOne.transactionHashes = {getObjectHash(funding)};
  seal(altOne);
  {
    block_verification_context bvc = boost::value_initialized<block_verification_context>();
    std::lock_guard<decltype(ring.chain().m_blockchain_lock)> lock(ring.chain().m_blockchain_lock);
    TEST(ring.chain().pushBlock(altOne, {funding}, get_block_hash(altOne), bvc, split));
  }
  Block altTwo = ring.node.nextTemplate();
  seal(altTwo);
  TEST(ring.node.submitBlock(altTwo));
  popTip(ring.node);
  popTip(ring.node);
  TEST(ring.node.height() == split);
  Transaction taken;
  size_t blobSize = 0;
  uint64_t fee = 0;
  ring.node.daemonCore->m_mempool.take_tx(getObjectHash(funding), taken, blobSize, fee);
  TEST(ring.node.mineNext());
  TEST(ring.usable(AMOUNT, ring.node.height() + 1) == 0);
  TEST(ring.stateMatchesChain());

  tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
  ring.node.daemonCore->handle_incoming_tx(toBinaryArray(funding), tvc, true, 0);
  TEST(ring.node.daemonCore->m_mempool.have_tx(getObjectHash(funding)));
  for (const Block& block : {altOne, altTwo}) {
    block_verification_context bvc = boost::value_initialized<block_verification_context>();
    ring.node.daemonCore->handle_incoming_block_blob(toBinaryArray(block), bvc, false, false);
  }
  TEST_NAMED("switched", ring.chain().getTailId() == get_block_hash(altTwo));
  TEST(ring.usable(AMOUNT, ring.node.height()) == 8);
  TEST(ring.stateMatchesChain());
}

// Commitment rings count outputs of their asset, from real pre-v11 outputs.
void testCommitmentRings() {
  RingNode ring;
  TEST(ring.node.ok);
  TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
  constexpr uint64_t AMOUNT = 5000000;
  const auto commitmentFunding = [&](const std::vector<uint32_t>& terms) {
    std::vector<SpendableOutput> spent;
    Transaction tx = ring.fundingTransaction(std::vector<uint64_t>(terms.size(), AMOUNT), 0, &spent);
    for (size_t i = 0; i < terms.size(); ++i) {
      TransactionOutputCommitment output{};
      output.commitKey = freshKey();
      output.term = terms[i];
      tx.outputs[i].target = output;
    }
    ring.node.signAgain(tx, spent);
    return tx;
  };
  std::vector<uint32_t> terms(7, 0);
  terms.push_back(parameters::DEPOSIT_TERM_LP);
  terms.push_back(parameters::HEAT_TERM);
  terms.push_back(parameters::DIGM_TERM);
  terms.push_back(parameters::DEPOSIT_TERM_POOL_HEAT);
  TEST(ring.node.blockWithTransactionsConnects({commitmentFunding(terms)}));
  TEST(ring.node.mineUpTo(V11_HEIGHT + 2));

  const auto spendOf = [&](uint32_t members, bool transfer, bool repeatLast = false) {
    Transaction tx = boost::value_initialized<Transaction>();
    tx.version = TRANSACTION_VERSION_2;
    std::vector<uint32_t> offsets(members, 1);
    offsets.front() = 0;
    if (repeatLast) offsets.back() = 0;
    const Crypto::PublicKey image = freshKey();
    if (transfer) {
      TransactionInputCommitmentTransfer input{};
      input.amount = AMOUNT;
      input.outputIndexes = offsets;
      std::memcpy(&input.keyImage, &image, sizeof(input.keyImage));
      tx.inputs.push_back(input);
    } else {
      TransactionInputCommitmentSpend input{};
      input.amount = AMOUNT;
      input.outputIndexes = offsets;
      std::memcpy(&input.keyImage, &image, sizeof(input.keyImage));
      tx.inputs.push_back(input);
    }
    tx.signatures.assign(1, std::vector<Crypto::Signature>(members));
    return tx;
  };
  const auto checked = [&](const Transaction& tx) {
    return ring.chain().checkTransactionInputs(tx, static_cast<uint32_t*>(nullptr), V11);
  };
  for (bool transfer : {false, true}) {
    TEST_NAMED(transfer ? "transfer of six" : "spend of six", !checked(spendOf(6, transfer)));
    TEST_NAMED(transfer ? "transfer of seven" : "spend of seven", checked(spendOf(7, transfer)));
    TEST_NAMED(transfer ? "transfer repeating one" : "spend repeating one", !checked(spendOf(7, transfer, true)));
  }

  // What a wallet is offered for a HEAT note is what the rule counts: the seven term-0 notes.
  const auto offered = [&](uint32_t ringTerm) {
    std::vector<COMMAND_RPC_GET_RANDOM_COMMITMENT_OUTPUTS_out_entry> outs;
    ring.chain().getRandomCommitmentOutputsForAmount(AMOUNT, 64, outs, 0, ringTerm);
    std::set<uint32_t> indexes;
    for (const auto& out : outs) indexes.insert(out.global_amount_index);
    return indexes;
  };
  SpendIndex heat;
  heat.kind = SpendIndexKind::Commitment;
  heat.asset = AssetType::HEAT;
  heat.amount = AMOUNT;
  TEST(ring.chain().m_usableRingOutputs.count(heat, ring.node.height(), 100) == 7);
  TEST_NAMED("asked as a HEAT note", offered(parameters::HEAT_TERM) == (std::set<uint32_t>{0, 1, 2, 3, 4, 5, 6}));
  TEST_NAMED("asked for a term-0 note", offered(decoyRingTerm(0)) == offered(parameters::HEAT_TERM));
  TEST_NAMED("LP shares apart", offered(parameters::DEPOSIT_TERM_LP) == (std::set<uint32_t>{7}));

  TEST(ring.stateMatchesChain());
  popTip(ring.node);
  while (ring.node.height() > FUNDING_HEIGHT) popTip(ring.node);
  TEST(ring.stateMatchesChain());
}

// A block asks about each ring once, and reads at most the minimum however many outputs of the
// amount there are.
void testCostWithManyOutputsThatDoNotCount() {
  RingNode ring;
  TEST(ring.node.ok);
  TEST(ring.node.mineUpTo(V11_HEIGHT + 2));
  constexpr size_t AMOUNTS = 10, OUTPUTS = 200000, INPUTS = 3000;
  for (size_t a = 0; a < AMOUNTS; ++a) {
    UsableRingOutput output;
    output.index.amount = 1000 + a;
    output.delayed = true;
    for (size_t i = 0; i < OUTPUTS; ++i) {
      output.usableFrom = static_cast<uint32_t>(1000000 + i);
      ring.chain().m_usableRingOutputs.add(output);
    }
  }
  Transaction tx = boost::value_initialized<Transaction>();
  for (size_t i = 0; i < INPUTS; ++i) {
    KeyInput input;
    input.amount = 1000 + i % AMOUNTS;
    input.outputIndexes = {0};
    tx.inputs.push_back(input);
  }
  const auto start = std::chrono::steady_clock::now();
  TEST(ring.meets(tx));
  const auto micros =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();

  const Crypto::PublicKey key = freshKey();
  const auto keyStart = std::chrono::steady_clock::now();
  size_t valid = 0;
  for (size_t i = 0; i < OUTPUTS; ++i) valid += Crypto::check_key(key);
  const auto keyMillis =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - keyStart).count();
  TEST(valid == OUTPUTS);
  printf("%zu inputs over %zu amounts of %zu uncounted outputs: %lld us; %zu key checks: %lld ms\n", INPUTS, AMOUNTS,
         OUTPUTS, static_cast<long long>(micros), OUTPUTS, static_cast<long long>(keyMillis));
  TEST(micros < 1000000);
}

}  // namespace

// From v11 every new HEAT output of a note is a HEAT_TERM one: term 0 is refused everywhere.
void testNoNewTermZeroOutputs() {
  RingNode ring;
  TEST(ring.node.ok);
  TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
  const auto withTerm = [&](uint32_t term, bool note = true) {
    std::vector<SpendableOutput> spent;
    Transaction tx = ring.fundingTransaction({5000000}, 0, &spent);
    if (note) {
      tx.outputs.front().target = TransactionOutputNote{Crypto::SIGNATURE_SCHEME_ED25519, freshKey(), term};
    } else {
      TransactionOutputCommitment output{};
      output.commitKey = freshKey();
      output.term = term;
      tx.outputs.front().target = output;
    }
    tx.version = TRANSACTION_VERSION_2;
    ring.node.signAgain(tx, spent);
    return tx;
  };
  const Transaction zero = withTerm(0, false);
  const uint32_t height = ring.node.height();
  TEST_NAMED("v10 keeps its verdict", ring.chain().check_tx_outputs(zero, height, V10));
  TEST_NAMED("v11 refuses a commitment", !ring.chain().check_tx_outputs(zero, height, V11));
  TEST_NAMED("v11 refuses a note", !ring.chain().check_tx_outputs(withTerm(0), height, V11));
  TEST(ring.node.mineUpTo(V11_HEIGHT + 2));
  const auto refusedSaying = [&](const std::string& reason, const std::function<bool()>& accepted) {
    ring.node.logText.str("");
    return !accepted() && ring.node.logHolds(reason);
  };
  TEST_NAMED("the pool refuses the term",
             refusedSaying("invalid term", [&] { return ring.node.poolAccepts(withTerm(0)); }));
  TEST_NAMED("so does a block", refusedSaying("has invalid term: 0", [&] {
               return ring.node.blockWithTransactionsConnects({withTerm(0)});
             }));
  Block block = ring.node.nextTemplate();
  TEST(ring.chain().prevalidate_miner_transaction(block, ring.node.height()));
  block.baseTransaction.outputs.front().target =
      TransactionOutputNote{Crypto::SIGNATURE_SCHEME_ED25519, freshKey(), 0};
  TEST_NAMED("a coinbase pays keys only", !ring.chain().prevalidate_miner_transaction(block, ring.node.height()));
}

// The pool's fixed ring minimum ends with the last v10 block, the one at the activation height.
void testPoolMinimumAroundTheFork() {
  RingNode ring;
  TEST(ring.node.ok);
  TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
  const std::vector<Note> five = ring.fund(123456789, 5);
  TEST(five.size() == 5);
  if (five.size() != 5) return;
  const Transaction tx = ring.spend(five);
  for (uint32_t next : {V11_HEIGHT - 1, V11_HEIGHT}) {
    TEST(ring.node.mineUpTo(next));
    ring.node.logText.str("");
    TEST_NAMED("a v10 block is next", !ring.node.poolAccepts(tx) && ring.node.logHolds("below the required minimum 8"));
  }
  TEST(ring.node.mineUpTo(V11_HEIGHT + 1));
  TEST_NAMED("a v11 block is next", ring.node.poolAccepts(tx) && templateHolds(ring.node, tx));
}

// A testnet with no minimum set has none before v11 and the mainnet one from v11.
void testDefaultTestnetMinimum() {
  RingNode ring;
  TEST(ring.node.ok);
  ring.node.currency.m_testnetMinMixin.reset();
  TEST(ring.node.currency.minMixin(V10) == 0);
  TEST(ring.node.currency.minMixin(V11) == RING_MINIMUM);
  TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
  const std::vector<Note> eight = ring.fund(123456789, 8);
  TEST(eight.size() == 8);
  if (eight.size() != 8) return;
  TEST(ring.node.mineUpTo(V11_HEIGHT));
  TEST_NAMED("no minimum while a v10 block is next", ring.node.poolAccepts(ring.ring(eight, 1)));
  TEST(ring.node.mineUpTo(V11_HEIGHT + 1));
  std::vector<Note> others(eight.rbegin(), eight.rend());
  TEST_NAMED("seven of eight refused", !ring.node.poolAccepts(ring.ring(others, 7)));
  TEST_NAMED("eight taken", ring.node.poolAccepts(ring.ring(others, 8)));
  ring.node.currency.m_testnetMinMixin = 0;
  TEST_NAMED("an explicit minimum replaces it", ring.node.currency.minMixin(V11) == 0);
}

// Two locked outputs that open at one height, then an unlocked one: popped one block at a time,
// reloaded and reset, and a second input below the minimum in a transaction whose first is not.
void testDelayedCountsAndSecondInput() {
  std::filesystem::path dir;
  UsableRingOutputs saved;
  constexpr uint32_t OPENS = V11_HEIGHT;
  constexpr uint64_t LOCKED = 123456789, FIRST = 234567891, SECOND = 345678912;
  {
    RingNode ring;
    TEST(ring.node.ok);
    TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
    const std::vector<Note> first = ring.fund(FIRST, 8);
    const std::vector<Note> second = ring.fund(SECOND, 8);
    TEST(ring.fund(LOCKED, 1, OPENS).size() == 1);
    TEST(ring.fund(LOCKED, 1, OPENS).size() == 1);
    TEST(ring.fund(LOCKED, 1).size() == 1);
    TEST(first.size() == 8 && second.size() == 8);
    if (first.size() != 8 || second.size() != 8) return;
    const uint32_t after = ring.node.height();
    TEST_NAMED("a locked output does not hide a later one", ring.usable(LOCKED, after) == 1);
    TEST_NAMED("all three once open", ring.usable(LOCKED, OPENS) == 3);

    TEST(ring.node.mineUpTo(V11_HEIGHT + 1));
    const auto two = [&](size_t firstRing, size_t secondRing) {
      Transaction tx = boost::value_initialized<Transaction>();
      tx.version = TRANSACTION_VERSION_2;
      for (const auto& input : {std::make_pair(&first, firstRing), std::make_pair(&second, secondRing)}) {
        const Transaction one = ring.ring(*input.first, input.second);
        tx.inputs.push_back(one.inputs.front());
      }
      return tx;
    };
    TEST_NAMED("both rings full", ring.meets(two(8, 8)));
    TEST_NAMED("the second ring small", !ring.meets(two(8, 7)));
    TEST_NAMED("the first ring small", !ring.meets(two(7, 8)));
    while (ring.node.height() > after) popTip(ring.node);
    saved = ring.chain().m_usableRingOutputs;
    ring.node.keepDirectory = true;
    dir = ring.node.dir;
  }
  TestNode reloaded(V11_HEIGHT, dir, true);
  TEST(reloaded.ok);
  TEST_NAMED("loaded from the cache", !reloaded.logHolds("Rebuilding cache"));
  TEST_NAMED("with the delayed counts", reloaded.chain().m_usableRingOutputs == saved);
  SpendIndex locked;
  locked.amount = LOCKED;
  const auto count = [&] { return reloaded.chain().m_usableRingOutputs.count(locked, OPENS, 100); };
  TEST(count() == 3);
  popTip(reloaded);
  TEST(count() == 2);
  popTip(reloaded);
  TEST_NAMED("one of the two that opened together", count() == 1);
  TEST(reloaded.chain().resetAndSetGenesisBlock(reloaded.currency.genesisBlock()));
  TEST_NAMED("nothing left after a reset", count() == 0);
}

// Every input is judged, also after one whose ring holds all there is and is below eight.
void testEveryInputAfterASmallFullRing() {
  RingNode ring;
  TEST(ring.node.ok);
  TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
  const std::vector<Note> five = ring.fund(234567891, 5);
  const std::vector<Note> eight = ring.fund(345678912, 8);
  TEST(five.size() == 5 && eight.size() == 8);
  if (five.size() != 5 || eight.size() != 8) return;
  TEST(ring.node.mineUpTo(V11_HEIGHT + 1));
  const auto two = [&](size_t secondRing) {
    Transaction tx = ring.ring(five, 5);
    tx.inputs.push_back(ring.ring(eight, secondRing).inputs.front());
    return tx;
  };
  TEST_NAMED("five of five and eight of eight", ring.meets(two(8)));
  TEST_NAMED("five of five and seven of eight", !ring.meets(two(7)));
}

// The pool drops by the version of the next block, which at the fork is above the tip's.
void testPoolDropsByTheNextBlocksVersion() {
  RingNode ring;
  TEST(ring.node.ok);
  ring.node.currency.m_testnetMinMixin.reset();
  TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
  const std::vector<Note> eight = ring.fund(123456789, 8);
  TEST(eight.size() == 8);
  if (eight.size() != 8) return;
  TEST(ring.node.mineUpTo(V11_HEIGHT));
  const Block without = ring.node.nextTemplate();
  const Transaction alone = ring.ring(eight, 1);
  TEST(ring.node.poolAccepts(alone));
  TEST(ring.node.submitBlock(without));
  TEST(ring.chain().getBlockMajorVersionForHeight(ring.node.height() - 1) == V10);
  TEST(ring.chain().getBlockMajorVersionForHeight(ring.node.height()) == V11);
  TEST_NAMED("dropped before the first v11 template", !ring.node.daemonCore->m_mempool.have_tx(getObjectHash(alone)));
}

// A block cache of the version before the ring counts is rebuilt, not loaded.
void testOlderCacheIsRebuilt() {
  std::filesystem::path dir;
  UsableRingOutputs saved;
  {
    RingNode ring;
    TEST(ring.node.ok);
    TEST(ring.node.mineUpTo(FUNDING_HEIGHT));
    TEST(ring.fund(123456789, 8).size() == 8);
    saved = ring.chain().m_usableRingOutputs;
    ring.node.keepDirectory = true;
    dir = ring.node.dir;
  }
  size_t patched = 0;
  for (const auto& file : std::filesystem::directory_iterator(dir)) {
    if (file.path().filename().string().find("blockscache") == std::string::npos) continue;
    std::fstream cache(file.path(), std::ios::in | std::ios::out | std::ios::binary);
    cache.put(31);
    ++patched;
  }
  TEST(patched == 1);
  TestNode reloaded(V11_HEIGHT, dir, true);
  TEST(reloaded.ok);
  TEST_NAMED("rebuilt", reloaded.logHolds("Rebuilding cache"));
  TEST(reloaded.chain().m_usableRingOutputs == saved);
}

// The counts the blocks alone give at height `at`, without the code that keeps them.
std::map<std::tuple<bool, AssetType, uint64_t>, uint64_t> countFromBlocks(Blockchain& chain, const Currency& currency,
                                                                          uint32_t at) {
  std::map<std::tuple<bool, AssetType, uint64_t>, uint64_t> counts;
  const uint64_t depth = std::max<uint64_t>(currency.minedMoneyUnlockWindow(), 1);
  for (uint32_t height = 0; height < chain.m_blocks.size(); ++height) {
    const auto block = chain.m_blocks[height];
    for (size_t t = 0; t < block.transactions.size(); ++t) {
      const Transaction& tx = block.transactions[t].tx;
      if (tx.unlockTime >= parameters::CRYPTONOTE_MAX_BLOCK_NUMBER) continue;
      if (uint64_t(at) + currency.lockedTxAllowedDeltaBlocks() < tx.unlockTime + 1) continue;
      if (height + depth > at) continue;
      for (const TransactionOutput& output : tx.outputs) {
        if (const KeyOutput* key = boost::get<KeyOutput>(&output.target)) {
          if (Crypto::check_key(key->key)) ++counts[{false, AssetType::XFG, output.amount}];
          continue;
        }
        const auto* commitment = boost::get<TransactionOutputCommitment>(&output.target);
        if (commitment == nullptr || t == 0 || !Crypto::check_key(commitment->commitKey)) continue;
        const uint32_t term = commitment->term;
        const bool burn = term == parameters::HEAT_TERM && block.bl.majorVersion < V11;
        if (burn || term == parameters::DIGM_TERM || term == parameters::DEPOSIT_TERM_POOL_XFG ||
            term == parameters::DEPOSIT_TERM_POOL_HEAT) {
          continue;
        }
        if (term >= currency.depositMinTerm() && term <= currency.depositMaxTerm() && uint64_t(height) + term > at) {
          continue;
        }
        const AssetType asset = term == parameters::DEPOSIT_TERM_LP ? AssetType::LP : AssetType::HEAT;
        ++counts[{true, asset, output.amount}];
      }
    }
  }
  return counts;
}

// A random walk of pushes and pops across the activation, with height and time locks, then the
// same counts from the block cache and from a rebuild.
void testCountsOverARandomWalk() {
  constexpr uint32_t FORK = 70;
  const uint64_t amounts[] = {1000, 3000, 10000};
  std::filesystem::path dir;
  int disagreements = 0, funded = 0, pops = 0, commitments = 0;
  const auto agrees = [&](TestNode& node) {
    for (uint32_t at : {node.height(), node.height() + 3, node.height() + 30, node.height() + 2000, 4000000000u}) {
      auto expected = countFromBlocks(node.chain(), node.currency, at);
      for (bool commitment : {false, true}) {
        for (AssetType asset : {AssetType::XFG, AssetType::HEAT, AssetType::LP}) {
          for (uint64_t amount : amounts) {
            SpendIndex index;
            index.kind = commitment ? SpendIndexKind::Commitment : SpendIndexKind::Key;
            index.asset = asset;
            index.amount = amount;
            const uint64_t blocks = expected[{commitment, asset, amount}];
            if (node.chain().m_usableRingOutputs.count(index, at, 1000000) != blocks) ++disagreements;
          }
        }
      }
    }
  };
  {
    RingNode ring(FORK);
    TEST(ring.node.ok);
    std::mt19937 random(20261223);
    TEST(ring.node.mineUpTo(45));
    std::map<uint32_t, uint32_t> sourceAt;
    for (int step = 0; step < 160; ++step) {
      const uint32_t height = ring.node.height();
      sourceAt[height] = ring.nextSource;
      const uint32_t what = random() % 10;
      if (what < 2 && height > 50) {
        for (uint32_t back = random() % 3 + 1; back > 0 && ring.node.height() > 50; --back, ++pops) popTip(ring.node);
        const auto saved = sourceAt.find(ring.node.height());
        if (saved != sourceAt.end()) ring.nextSource = saved->second;
      } else if (what < 7 && ring.nextSource + 6 < height) {
        std::vector<uint64_t> outputs;
        for (uint32_t i = random() % 5 + 1; i > 0; --i) outputs.push_back(amounts[random() % 3]);
        uint64_t unlockTime = 0;
        switch (random() % 4) {
          case 0: unlockTime = height + random() % 20; break;
          case 1: unlockTime = parameters::CRYPTONOTE_MAX_BLOCK_NUMBER + (random() % 2) * 2000000000ull; break;
          default: break;
        }
        std::vector<SpendableOutput> spent;
        Transaction tx = ring.fundingTransaction(outputs, unlockTime, &spent);
        const bool beforeV11 = ring.chain().getBlockMajorVersionForHeight(height) < V11;
        if (beforeV11 && random() % 2 == 0) {
          const uint32_t terms[] = {0, parameters::HEAT_TERM, parameters::DEPOSIT_TERM_LP};
          for (auto& output : tx.outputs) {
            TransactionOutputCommitment commitment{};
            commitment.commitKey = freshKey();
            commitment.term = terms[random() % 3];
            output.target = commitment;
            ++commitments;
          }
          ring.node.signAgain(tx, spent);
        }
        funded += ring.node.blockWithTransactionsConnects({tx});
      } else {
        ring.node.mineNext();
      }
      agrees(ring.node);
    }
    ring.node.keepDirectory = true;
    dir = ring.node.dir;
    TEST(ring.node.height() > FORK);
  }
  TEST(funded > 20 && pops > 20 && commitments > 10);
  for (bool rebuild : {false, true}) {
    for (const auto& file : std::filesystem::directory_iterator(dir)) {
      if (rebuild && file.path().filename().string().find("blockscache") != std::string::npos) {
        std::filesystem::remove(file);
      }
    }
    TestNode node(FORK, dir, true);
    node.keepDirectory = !rebuild;
    TEST(node.ok);
    TEST(node.logHolds("Rebuilding cache") == rebuild);
    agrees(node);
  }
  if (disagreements != 0) printf("%d counts differ from the blocks\n", disagreements);
  TEST_NAMED("the counts are the ones the blocks give", disagreements == 0);
}

int main() {
  testWhichOutputsCount();
  testSevenAndEightAtTheFork();
  testDepthOfUsableOutputs();
  testSmallerRingOutlivesANewOutput();
  testSmallerRingAcrossTheFork();
  testTemplateRechecksEveryEntry();
  testStateAcrossFailedBlocksReorgsAndRestarts();
  testChainSwitch();
  testCommitmentRings();
  testNoNewTermZeroOutputs();
  testPoolMinimumAroundTheFork();
  testDefaultTestnetMinimum();
  testDelayedCountsAndSecondInput();
  testCountsOverARandomWalk();
  testEveryInputAfterASmallFullRing();
  testPoolDropsByTheNextBlocksVersion();
  testOlderCacheIsRebuilt();
  testCostWithManyOutputsThatDoNotCount();
  printf("%d/%d passed\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
