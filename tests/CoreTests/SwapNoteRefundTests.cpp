#include "CoreTestNode.h"

#include "CryptoNoteCore/SubaddressTx.h"
#include "CryptoNoteCore/TransactionUtils.h"
#include "../UnitTests/fixtures/Release11013InputTags.h"
#include "crypto/SwapNote.h"
#include "BlockchainExplorer/BlockchainExplorerDataBuilder.h"
#include "CryptoNoteProtocol/ICryptoNoteProtocolQuery.h"
extern "C" {
#include "crypto/crypto-ops.h"
}

namespace {

constexpr uint32_t BOUNDARY_PADDING = 6;
constexpr size_t TAG_OFFSET_AFTER_VERSION_UNLOCK_COUNT = 3;
constexpr const char* NOTE_REFUND_V11_LOG_MARK = "Swap note refund input before v11 rejected";

Crypto::SecretKey addScalars(const Crypto::EllipticCurveScalar& first, const Crypto::EllipticCurveScalar& second) {
  Crypto::SecretKey sum;
  sc_add(reinterpret_cast<unsigned char*>(&sum), reinterpret_cast<const unsigned char*>(&first),
         reinterpret_cast<const unsigned char*>(&second));
  return sum;
}

struct SwapSecrets {
  Crypto::SecretKey partyA;
  Crypto::SecretKey partyB;
  Crypto::SecretKey refund;
  Crypto::PublicKey partyAPublic;
  Crypto::PublicKey partyBPublic;
  Crypto::PublicKey refundPublic;
  Crypto::Hash binding;
};

SwapSecrets makeSwapSecrets() {
  SwapSecrets secrets;
  Crypto::generate_keys(secrets.partyAPublic, secrets.partyA);
  Crypto::generate_keys(secrets.partyBPublic, secrets.partyB);
  Crypto::generate_keys(secrets.refundPublic, secrets.refund);
  Crypto::PublicKey bindingSeed;
  Crypto::SecretKey bindingDiscard;
  Crypto::generate_keys(bindingSeed, bindingDiscard);
  secrets.binding = Crypto::cn_fast_hash(&bindingSeed, sizeof(bindingSeed));
  return secrets;
}

struct EscrowNote {
  Crypto::SwapNoteTerms terms;
  Crypto::PublicKey key;
  Crypto::SecretKey spendSecret;
  Crypto::KeyImage keyImage;
  Crypto::KeyImage partyAImage;
  Crypto::KeyImage partyBImage;
  Crypto::DLEQProof partyAProof;
  Crypto::DLEQProof partyBProof;
  Crypto::Hash fundingTxId;
  uint32_t outputIndex = 0;
};

EscrowNote makeNote(const SwapSecrets& secrets, uint32_t noteIndex, uint64_t amount, uint32_t refundHeight) {
  EscrowNote note;
  note.terms.partyAKey = secrets.partyAPublic;
  note.terms.partyBKey = secrets.partyBPublic;
  note.terms.refundKey = secrets.refundPublic;
  note.terms.refundHeight = refundHeight;
  note.terms.binding = secrets.binding;
  note.terms.noteIndex = noteIndex;
  note.terms.amount = amount;

  Crypto::EllipticCurveScalar tweak;
  Crypto::swapNoteTweak(note.terms, tweak);
  const Crypto::SecretKey partyASecret = addScalars(secrets.partyA, tweak);
  note.spendSecret = addScalars(partyASecret, secrets.partyB);
  Crypto::swapNoteKey(note.terms, note.key);

  Crypto::PublicKey partyAPublic;
  Crypto::swapNotePartyAPublic(note.terms, partyAPublic);
  Crypto::generateSwapNotePartialKeyImage(
      partyASecret, partyAPublic, note.key,
      Crypto::swapNoteKeyImageContext(secrets.binding, noteIndex, Crypto::SwapNoteRole::PartyA), note.partyAImage,
      note.partyAProof);
  Crypto::generateSwapNotePartialKeyImage(
      secrets.partyB, secrets.partyBPublic, note.key,
      Crypto::swapNoteKeyImageContext(secrets.binding, noteIndex, Crypto::SwapNoteRole::PartyB), note.partyBImage,
      note.partyBProof);
  Crypto::generate_key_image(note.key, note.spendSecret, note.keyImage);
  return note;
}

SwapNoteKeyImageProof toWireProof(const Crypto::DLEQProof& proof) {
  SwapNoteKeyImageProof wire;
  wire.challenge = proof.challenge;
  wire.response = proof.response;
  return wire;
}

TransactionInputSwapNoteRefund refundInputFor(const EscrowNote& note) {
  TransactionInputSwapNoteRefund input;
  input.amount = note.terms.amount;
  input.fundingTxId = note.fundingTxId;
  input.outputIndex = note.outputIndex;
  input.partyAKey = note.terms.partyAKey;
  input.partyBKey = note.terms.partyBKey;
  input.refundKey = note.terms.refundKey;
  input.refundHeight = static_cast<uint32_t>(note.terms.refundHeight);
  input.noteIndex = note.terms.noteIndex;
  input.binding = note.terms.binding;
  input.keyImage = note.keyImage;
  input.partyAKeyImage = note.partyAImage;
  input.partyBKeyImage = note.partyBImage;
  input.partyAProof = toWireProof(note.partyAProof);
  input.partyBProof = toWireProof(note.partyBProof);
  return input;
}

std::vector<uint64_t> noteAmountsSevenWay() {
  return {10000000ULL * 100, 30000000ULL * 10, 100000000ULL, 30000000ULL, 10000000ULL, 3000000ULL, 1000000ULL};
}

struct EscrowScenario {
  TestNode node;
  SwapSecrets secrets = makeSwapSecrets();
  std::vector<EscrowNote> notes;
  Crypto::Hash fundingTxId{};

  explicit EscrowScenario(uint32_t v11Height = 0) : node(v11Height) {}
};

std::vector<SpendableOutput> matureCoinbaseSources(TestNode& node, uint64_t needed) {
  std::vector<SpendableOutput> sources;
  uint64_t total = 0;
  for (uint32_t blockHeight = 1; blockHeight + 2 < node.height() && total < needed; ++blockHeight) {
    sources.push_back(node.largestCoinbaseOutputOfBlock(blockHeight));
    total += sources.back().amount;
  }
  return sources;
}

Transaction fundingTransaction(TestNode& node, std::vector<EscrowNote>& notes, uint8_t blockMajorVersion,
                               uint64_t unlockTime, const TransactionOutputTarget* targetOverride = nullptr) {
  uint64_t escrowTotal = 0;
  for (const EscrowNote& note : notes) escrowTotal += note.terms.amount;

  uint64_t budget = escrowTotal + 4 * node.currency.minimumFee(blockMajorVersion, notes.size() + 8);
  std::vector<SpendableOutput> sources = matureCoinbaseSources(node, budget);
  uint64_t inputTotal = 0;
  for (const SpendableOutput& source : sources) inputTotal += source.amount;

  std::vector<uint64_t> changeNotes;
  uint64_t fee = node.currency.minimumFee(blockMajorVersion, notes.size() + 8);
  for (size_t attempt = 0; attempt < 4; ++attempt) {
    changeNotes.clear();
    splitIntoNotes(AssetType::XFG, inputTotal - escrowTotal - fee, changeNotes);
    uint64_t paid = escrowTotal;
    for (uint64_t change : changeNotes) paid += change;
    fee = inputTotal - paid;
    if (fee >= node.currency.minimumFee(blockMajorVersion, notes.size() + changeNotes.size())) break;
    fee = node.currency.minimumFee(blockMajorVersion, notes.size() + changeNotes.size()) + (inputTotal - paid);
  }

  std::vector<TransactionDestinationEntry> destinations;
  for (const EscrowNote& note : notes) destinations.emplace_back(note.terms.amount, node.minerAddress());
  for (uint64_t change : changeNotes) destinations.emplace_back(change, node.minerAddress());

  std::vector<TransactionSourceEntry> sourceEntries;
  for (const SpendableOutput& source : sources) sourceEntries.push_back(source.source);
  Transaction tx;
  Crypto::SecretKey txSecret;
  constructTransaction(node.minerAccount.getAccountKeys(), sourceEntries, destinations, {}, tx, unlockTime, node.log,
                       txSecret);

  std::vector<bool> taken(tx.outputs.size(), false);
  for (EscrowNote& note : notes) {
    for (size_t index = 0; index < tx.outputs.size(); ++index) {
      if (!taken[index] && tx.outputs[index].amount == note.terms.amount) {
        taken[index] = true;
        KeyOutput keyOutput;
        keyOutput.key = note.key;
        tx.outputs[index].target = targetOverride ? *targetOverride : TransactionOutputTarget(keyOutput);
        note.outputIndex = static_cast<uint32_t>(index);
        break;
      }
    }
  }
  if (targetOverride) tx.version = TRANSACTION_VERSION_2;
  node.signAgain(tx, sources);
  const Crypto::Hash fundingId = getObjectHash(tx);
  for (EscrowNote& note : notes) note.fundingTxId = fundingId;
  return tx;
}

bool fundEscrow(EscrowScenario& scenario, const std::vector<uint64_t>& amounts, uint32_t refundHeight,
                uint64_t unlockTime = 0) {
  const uint8_t major = scenario.node.nextTemplate().majorVersion;
  scenario.notes.clear();
  for (size_t i = 0; i < amounts.size(); ++i) {
    scenario.notes.push_back(makeNote(scenario.secrets, static_cast<uint32_t>(i), amounts[i], refundHeight));
  }
  const Transaction funding = fundingTransaction(scenario.node, scenario.notes, major, unlockTime);
  scenario.fundingTxId = getObjectHash(funding);
  return scenario.node.poolAccepts(funding) && scenario.node.mineNext() &&
         scenario.node.chain().haveTransaction(scenario.fundingTxId);
}

std::vector<TransactionDestinationEntry> payoutDestinations(TestNode& node, uint64_t payoutTotal) {
  std::vector<uint64_t> payoutNotes;
  splitIntoNotes(AssetType::XFG, payoutTotal, payoutNotes);
  std::vector<TransactionDestinationEntry> destinations;
  for (uint64_t note : payoutNotes) destinations.emplace_back(note, node.minerAddress());
  return destinations;
}

void addPayoutOutputs(TestNode& node, Transaction& tx, uint64_t payoutTotal) {
  Crypto::PublicKey txPublic;
  Crypto::SecretKey txSecret;
  Crypto::generate_keys(txPublic, txSecret);
  addTransactionPublicKeyToExtra(tx.extra, txPublic);
  Crypto::KeyDerivation derivation;
  Crypto::generate_key_derivation(node.minerAddress().viewPublicKey, txSecret, derivation);
  size_t index = 0;
  for (const TransactionDestinationEntry& destination : payoutDestinations(node, payoutTotal)) {
    TransactionOutput output;
    output.amount = destination.amount;
    KeyOutput key;
    Crypto::derive_public_key(derivation, index++, node.minerAddress().spendPublicKey, key.key);
    output.target = key;
    tx.outputs.push_back(output);
  }
}

uint64_t payoutAfterFee(TestNode& node, uint8_t major, uint64_t inputTotal) {
  uint64_t fee = node.currency.minimumFee(major, 1);
  uint64_t payout = inputTotal - fee;
  for (size_t round = 0; round < 6; ++round) {
    std::vector<uint64_t> notes;
    splitIntoNotes(AssetType::XFG, payout, notes);
    uint64_t paid = 0;
    for (uint64_t note : notes) paid += note;
    const uint64_t floor = node.currency.minimumFee(major, notes.size());
    if (inputTotal - paid >= floor) return paid;
    payout = inputTotal - floor;
  }
  return 0;
}

void signRefundInputs(Transaction& tx, const Crypto::PublicKey& refundPublic, const Crypto::SecretKey& refundSecret) {
  Crypto::Hash prefixHash;
  getObjectHash(*static_cast<TransactionPrefix*>(&tx), prefixHash);
  tx.signatures.clear();
  for (size_t i = 0; i < tx.inputs.size(); ++i) {
    tx.signatures.emplace_back(1);
    Crypto::generate_signature(prefixHash, refundPublic, refundSecret, tx.signatures.back()[0]);
  }
}

Transaction refundTransaction(EscrowScenario& scenario, const std::vector<TransactionInputSwapNoteRefund>& inputs,
                              uint8_t major) {
  Transaction tx;
  tx.version = TRANSACTION_VERSION_2;
  tx.unlockTime = 0;
  uint64_t inputTotal = 0;
  for (const auto& input : inputs) {
    tx.inputs.push_back(input);
    inputTotal += input.amount;
  }
  addPayoutOutputs(scenario.node, tx, payoutAfterFee(scenario.node, major, inputTotal));
  signRefundInputs(tx, scenario.secrets.refundPublic, scenario.secrets.refund);
  return tx;
}

Transaction refundTransactionOfNotes(EscrowScenario& scenario, const std::vector<size_t>& noteIndexes, uint8_t major) {
  std::vector<TransactionInputSwapNoteRefund> inputs;
  for (size_t index : noteIndexes) inputs.push_back(refundInputFor(scenario.notes[index]));
  return refundTransaction(scenario, inputs, major);
}

Transaction claimTransactionOfNotes(EscrowScenario& scenario, const std::vector<size_t>& noteIndexes, uint8_t major) {
  Transaction tx;
  tx.version = TRANSACTION_VERSION_2;
  tx.unlockTime = 0;
  uint64_t inputTotal = 0;
  for (size_t index : noteIndexes) {
    const EscrowNote& note = scenario.notes[index];
    std::vector<uint32_t> globalIndexes;
    scenario.node.chain().getTransactionOutputGlobalIndexes(note.fundingTxId, globalIndexes);
    KeyInput input;
    input.amount = note.terms.amount;
    input.outputIndexes = {globalIndexes[note.outputIndex]};
    input.keyImage = note.keyImage;
    tx.inputs.push_back(input);
    inputTotal += note.terms.amount;
  }
  Crypto::PublicKey txPublic;
  Crypto::SecretKey txSecret;
  Crypto::generate_keys(txPublic, txSecret);
  addJanusFillerWhenMissing(tx.extra, txSecret);
  addPayoutOutputs(scenario.node, tx, payoutAfterFee(scenario.node, major, inputTotal));

  Crypto::Hash prefixHash;
  getObjectHash(*static_cast<TransactionPrefix*>(&tx), prefixHash);
  for (size_t slot = 0; slot < noteIndexes.size(); ++slot) {
    const EscrowNote& note = scenario.notes[noteIndexes[slot]];
    const Crypto::PublicKey* ring[] = {&note.key};
    tx.signatures.emplace_back(1);
    Crypto::generate_ring_signature(prefixHash, note.keyImage, ring, 1, note.spendSecret, 0,
                                    tx.signatures.back().data());
  }
  return tx;
}

Block blockOf(TestNode& node, const std::vector<Transaction>& transactions) {
  Block block = node.nextTemplate();
  block.transactionHashes.clear();
  for (const Transaction& tx : transactions) block.transactionHashes.push_back(getObjectHash(tx));
  return block;
}

bool connects(TestNode& node, const std::vector<Transaction>& transactions) {
  return node.blockWithTransactionsConnects(transactions);
}

bool keyImageSpent(TestNode& node, const Crypto::KeyImage& image) {
  return node.chain().have_tx_keyimg_as_spent(image);
}

bool keptByBlockAccepts(TestNode& node, const Transaction& tx, uint8_t containingMajor) {
  tx_verification_context tvc = boost::value_initialized<tx_verification_context>();
  return node.daemonCore->handle_incoming_tx(toBinaryArray(tx), tvc, true, containingMajor) &&
         !tvc.m_verification_failed;
}

uint32_t scenarioRefundHeight(TestNode& node, uint32_t blocksAhead) { return node.height() + blocksAhead; }

template <typename Mutate>
Transaction mutatedRefund(EscrowScenario& scenario, size_t noteIndex, uint8_t major, Mutate mutate) {
  TransactionInputSwapNoteRefund input = refundInputFor(scenario.notes[noteIndex]);
  mutate(input);
  return refundTransaction(scenario, {input}, major);
}

void testNoteKeysAreDistinctAndBound() {
  const SwapSecrets secrets = makeSwapSecrets();
  std::set<std::string> keys;
  std::set<std::string> images;
  for (uint32_t i = 0; i < 32; ++i) {
    const EscrowNote note = makeNote(secrets, i, 1000000, 500);
    TEST(keys.insert(Common::podToHex(note.key)).second);
    TEST(images.insert(Common::podToHex(note.keyImage)).second);
  }

  const EscrowNote base = makeNote(secrets, 3, 1000000, 500);
  TEST(Common::podToHex(makeNote(secrets, 3, 1000000, 501).key) != Common::podToHex(base.key));
  TEST(Common::podToHex(makeNote(secrets, 3, 1000001, 500).key) != Common::podToHex(base.key));
  TEST(Common::podToHex(makeNote(secrets, 4, 1000000, 500).key) != Common::podToHex(base.key));
  SwapSecrets otherBinding = secrets;
  otherBinding.binding.data[0] ^= 1;
  TEST(Common::podToHex(makeNote(otherBinding, 3, 1000000, 500).key) != Common::podToHex(base.key));
  SwapSecrets otherRefund = secrets;
  Crypto::generate_keys(otherRefund.refundPublic, otherRefund.refund);
  TEST(Common::podToHex(makeNote(otherRefund, 3, 1000000, 500).key) != Common::podToHex(base.key));
}

void testPartialKeyImagesSumToTheNoteKeyImage() {
  const SwapSecrets secrets = makeSwapSecrets();
  for (uint32_t i = 0; i < 8; ++i) {
    const EscrowNote note = makeNote(secrets, i, 3000000, 900);
    Crypto::EllipticCurvePoint partyA;
    Crypto::EllipticCurvePoint partyB;
    std::memcpy(&partyA, &note.partyAImage, sizeof(partyA));
    std::memcpy(&partyB, &note.partyBImage, sizeof(partyB));
    Crypto::EllipticCurvePoint sum;
    TEST(Crypto::addPoints(partyA, partyB, sum));
    TEST(std::memcmp(&sum, &note.keyImage, sizeof(sum)) == 0);

    Crypto::PublicKey partyAPublic;
    TEST(Crypto::swapNotePartyAPublic(note.terms, partyAPublic));
    TEST(Crypto::checkSwapNotePartialKeyImage(
        partyAPublic, note.key, note.partyAImage,
        Crypto::swapNoteKeyImageContext(secrets.binding, i, Crypto::SwapNoteRole::PartyA), note.partyAProof));
    TEST(!Crypto::checkSwapNotePartialKeyImage(
        partyAPublic, note.key, note.partyAImage,
        Crypto::swapNoteKeyImageContext(secrets.binding, i, Crypto::SwapNoteRole::PartyB), note.partyAProof));
    TEST(!Crypto::checkSwapNotePartialKeyImage(
        partyAPublic, note.key, note.partyAImage,
        Crypto::swapNoteKeyImageContext(secrets.binding, i + 1, Crypto::SwapNoteRole::PartyA), note.partyAProof));
  }
}

void testInputSerializationRoundTrip() {
  EscrowScenario scenario(0);
  scenario.notes.push_back(makeNote(scenario.secrets, 0, 3000000, 77));
  scenario.notes[0].fundingTxId.data[5] = 9;
  Transaction tx = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
  const BinaryArray blob = toBinaryArray(tx);
  Transaction parsed;
  TEST(fromBinaryArray(parsed, blob));
  TEST(toBinaryArray(parsed) == blob);
  TEST(parsed.inputs.size() == 1 && parsed.inputs[0].type() == typeid(TransactionInputSwapNoteRefund));
  const auto& original = boost::get<TransactionInputSwapNoteRefund>(tx.inputs[0]);
  const auto& decoded = boost::get<TransactionInputSwapNoteRefund>(parsed.inputs[0]);
  TEST(original.amount == decoded.amount && original.outputIndex == decoded.outputIndex);
  TEST(original.fundingTxId == decoded.fundingTxId && original.binding == decoded.binding);
  TEST(original.partyAKey == decoded.partyAKey && original.partyBKey == decoded.partyBKey);
  TEST(original.refundKey == decoded.refundKey && original.refundHeight == decoded.refundHeight);
  TEST(original.noteIndex == decoded.noteIndex && original.keyImage == decoded.keyImage);
  TEST(original.partyAKeyImage == decoded.partyAKeyImage && original.partyBKeyImage == decoded.partyBKeyImage);
  TEST(std::memcmp(&original.partyAProof, &decoded.partyAProof, sizeof(original.partyAProof)) == 0);
  TEST(std::memcmp(&original.partyBProof, &decoded.partyBProof, sizeof(original.partyBProof)) == 0);
  TEST(parsed.signatures.size() == 1 && parsed.signatures[0].size() == 1);
}

void testRefundAtTheTimelockBoundary() {
  EscrowScenario scenario;
  TEST(scenario.node.ok);
  const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.mineUpTo(v11Height + 3));
  const uint32_t refundHeight = scenarioRefundHeight(scenario.node, BOUNDARY_PADDING);
  TEST(fundEscrow(scenario, {3000000}, refundHeight));

  const Transaction refund = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.mineUpTo(refundHeight - 2));
  TEST(scenario.node.height() == refundHeight - 2);
  TEST(!scenario.node.poolAccepts(refund));
  TEST(!connects(scenario.node, {refund}));

  TEST(scenario.node.mineNext());
  TEST(scenario.node.height() == refundHeight - 1);
  TEST(!scenario.node.poolAccepts(refund));
  TEST(!connects(scenario.node, {refund}));
  TEST(!keyImageSpent(scenario.node, scenario.notes[0].keyImage));

  TEST(scenario.node.mineNext());
  TEST(scenario.node.height() == refundHeight);
  TEST(scenario.node.poolAccepts(refund));
  TEST(scenario.node.mineNext());
  TEST(scenario.node.chain().haveTransaction(getObjectHash(refund)));
  TEST(keyImageSpent(scenario.node, scenario.notes[0].keyImage));
}

struct ForgeryCase {
  const char* label;
  std::function<void(TransactionInputSwapNoteRefund&)> mutate;
};

Crypto::KeyImage addTorsion(const Crypto::KeyImage& image) {
  static const unsigned char ORDER_TWO[32] = {0xec, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                              0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                              0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f};
  Crypto::EllipticCurvePoint original;
  Crypto::EllipticCurvePoint torsion;
  std::memcpy(&original, &image, sizeof(original));
  std::memcpy(&torsion, ORDER_TWO, sizeof(torsion));
  Crypto::EllipticCurvePoint sum;
  Crypto::addPoints(original, torsion, sum);
  Crypto::KeyImage result;
  std::memcpy(&result, &sum, sizeof(result));
  return result;
}

void testForgedRefundInputsAreRefused() {
  EscrowScenario scenario;
  TEST(scenario.node.ok);
  const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.mineUpTo(v11Height + 3));
  const uint32_t refundHeight = scenarioRefundHeight(scenario.node, BOUNDARY_PADDING);
  TEST(fundEscrow(scenario, {3000000, 1000000}, refundHeight));
  TEST(scenario.node.mineUpTo(refundHeight));

  const Crypto::DLEQProof otherNoteProof = scenario.notes[1].partyAProof;
  const Crypto::KeyImage otherNoteImage = scenario.notes[1].keyImage;
  const std::vector<ForgeryCase> cases = {
      {"challenge of party A proof flipped", [](TransactionInputSwapNoteRefund& in) { in.partyAProof.challenge.data[0] ^= 1; }},
      {"response of party A proof flipped", [](TransactionInputSwapNoteRefund& in) { in.partyAProof.response.data[0] ^= 1; }},
      {"challenge of party B proof flipped", [](TransactionInputSwapNoteRefund& in) { in.partyBProof.challenge.data[0] ^= 1; }},
      {"response of party B proof flipped", [](TransactionInputSwapNoteRefund& in) { in.partyBProof.response.data[0] ^= 1; }},
      {"party A proof taken from another note",
       [&](TransactionInputSwapNoteRefund& in) { in.partyAProof = toWireProof(otherNoteProof); }},
      {"party A and B proofs swapped",
       [](TransactionInputSwapNoteRefund& in) { std::swap(in.partyAProof, in.partyBProof); }},
      {"key image of another note",
       [&](TransactionInputSwapNoteRefund& in) { in.keyImage = otherNoteImage; }},
      {"key image not the sum of the parts",
       [&](TransactionInputSwapNoteRefund& in) { in.partyAKeyImage = otherNoteImage; }},
      {"key image with an order-two component",
       [](TransactionInputSwapNoteRefund& in) { in.keyImage = addTorsion(in.keyImage); }},
      {"party images shifted by opposite torsion",
       [](TransactionInputSwapNoteRefund& in) {
         in.partyAKeyImage = addTorsion(in.partyAKeyImage);
         in.partyBKeyImage = addTorsion(in.partyBKeyImage);
       }},
      {"party images swapped", [](TransactionInputSwapNoteRefund& in) { std::swap(in.partyAKeyImage, in.partyBKeyImage); }},
      {"refund height lowered", [](TransactionInputSwapNoteRefund& in) { in.refundHeight -= 1; }},
      {"refund height raised", [](TransactionInputSwapNoteRefund& in) { in.refundHeight += 1; }},
      {"note index changed", [](TransactionInputSwapNoteRefund& in) { in.noteIndex += 1; }},
      {"binding changed", [](TransactionInputSwapNoteRefund& in) { in.binding.data[3] ^= 1; }},
      {"party A key replaced", [](TransactionInputSwapNoteRefund& in) { in.partyAKey = in.partyBKey; }},
      {"amount raised", [](TransactionInputSwapNoteRefund& in) { in.amount += 1; }},
      {"output index of another output", [](TransactionInputSwapNoteRefund& in) { in.outputIndex ^= 1; }},
      {"unknown funding transaction", [](TransactionInputSwapNoteRefund& in) { in.fundingTxId.data[0] ^= 1; }},
      {"output index out of range", [](TransactionInputSwapNoteRefund& in) { in.outputIndex = 4096; }},
  };
  for (const ForgeryCase& item : cases) {
    const Transaction forged = mutatedRefund(scenario, 0, BLOCK_MAJOR_VERSION_11, item.mutate);
    TEST_NAMED(item.label, !scenario.node.poolAccepts(forged));
    TEST_NAMED(item.label, !connects(scenario.node, {forged}));
    TEST_NAMED(item.label, !keyImageSpent(scenario.node, scenario.notes[0].keyImage));
  }

  Transaction wrongSigner = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
  Crypto::PublicKey strangerPublic;
  Crypto::SecretKey strangerSecret;
  Crypto::generate_keys(strangerPublic, strangerSecret);
  signRefundInputs(wrongSigner, scenario.secrets.refundPublic, strangerSecret);
  TEST(!scenario.node.poolAccepts(wrongSigner));
  TEST(!connects(scenario.node, {wrongSigner}));

  Transaction signedBeforeEdit = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
  signedBeforeEdit.extra.push_back(0x00);
  TEST(!scenario.node.poolAccepts(signedBeforeEdit));
  TEST(!connects(scenario.node, {signedBeforeEdit}));

  Transaction noSignature = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
  noSignature.signatures[0].clear();
  TEST(!connects(scenario.node, {noSignature}));

  const Transaction honest = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.poolAccepts(honest));
  TEST(scenario.node.mineNext());
  TEST(keyImageSpent(scenario.node, scenario.notes[0].keyImage));
}

void testSelfConsistentInputFromForeignSecretsIsRefused() {
  EscrowScenario scenario;
  TEST(scenario.node.ok);
  const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.mineUpTo(v11Height + 3));
  const uint32_t refundHeight = scenarioRefundHeight(scenario.node, BOUNDARY_PADDING);
  TEST(fundEscrow(scenario, {3000000}, refundHeight));
  TEST(scenario.node.mineUpTo(refundHeight));

  const SwapSecrets thief = makeSwapSecrets();
  EscrowNote forgedNote = makeNote(thief, 0, scenario.notes[0].terms.amount, refundHeight);
  forgedNote.fundingTxId = scenario.notes[0].fundingTxId;
  forgedNote.outputIndex = scenario.notes[0].outputIndex;
  Transaction theft = refundTransaction(scenario, {refundInputFor(forgedNote)}, BLOCK_MAJOR_VERSION_11);
  signRefundInputs(theft, thief.refundPublic, thief.refund);
  TEST(!scenario.node.poolAccepts(theft));
  TEST(!connects(scenario.node, {theft}));
  TEST(!keyImageSpent(scenario.node, forgedNote.keyImage));
}

void testRefundOfAnOutputWorthLessThanItsKeyTermsIsRefused() {
  EscrowScenario scenario;
  TEST(scenario.node.ok);
  const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.mineUpTo(v11Height + 3));
  const uint32_t refundHeight = scenarioRefundHeight(scenario.node, BOUNDARY_PADDING);

  EscrowNote claimedNote = makeNote(scenario.secrets, 0, 3000000, refundHeight);
  EscrowNote fundedNote = claimedNote;
  fundedNote.terms.amount = 1000000;
  std::vector<EscrowNote> funded = {fundedNote};
  const Transaction funding =
      fundingTransaction(scenario.node, funded, scenario.node.nextTemplate().majorVersion, 0);
  TEST(scenario.node.poolAccepts(funding));
  TEST(scenario.node.mineNext());
  claimedNote.fundingTxId = funded[0].fundingTxId;
  claimedNote.outputIndex = funded[0].outputIndex;
  TEST(scenario.node.chain().haveTransaction(claimedNote.fundingTxId));
  TEST(scenario.node.mineUpTo(refundHeight));

  const Transaction inflating = refundTransaction(scenario, {refundInputFor(claimedNote)}, BLOCK_MAJOR_VERSION_11);
  TEST(!scenario.node.poolAccepts(inflating));
  TEST(!connects(scenario.node, {inflating}));
  TEST(!keyImageSpent(scenario.node, claimedNote.keyImage));
}

bool grindTorsionProof(const EscrowNote& note, const SwapSecrets& secrets, const Crypto::KeyImage& shiftedImage,
                       Crypto::DLEQProof& proof) {
  Crypto::EllipticCurveScalar tweak;
  Crypto::swapNoteTweak(note.terms, tweak);
  const Crypto::SecretKey partyASecret = addScalars(secrets.partyA, tweak);
  Crypto::PublicKey partyAPublic;
  Crypto::swapNotePartyAPublic(note.terms, partyAPublic);
  Crypto::PublicKey base;
  Crypto::hashToPoint(note.key, base);
  Crypto::PublicKey shiftedPoint;
  std::memcpy(&shiftedPoint, &shiftedImage, sizeof(shiftedPoint));
  const Crypto::Hash context =
      Crypto::swapNoteKeyImageContext(secrets.binding, note.terms.noteIndex, Crypto::SwapNoteRole::PartyA);
  for (size_t attempt = 0; attempt < 64; ++attempt) {
    if (Crypto::generate_dleq_proof(base, partyAPublic, shiftedPoint, partyASecret, context, proof) &&
        Crypto::check_dleq_proof(base, partyAPublic, shiftedPoint, context, proof)) {
      return true;
    }
  }
  return false;
}

void testTorsionShiftedKeyImageWithGroundProofIsRefused() {
  EscrowScenario scenario;
  TEST(scenario.node.ok);
  const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.mineUpTo(v11Height + 3));
  const uint32_t refundHeight = scenarioRefundHeight(scenario.node, BOUNDARY_PADDING);
  TEST(fundEscrow(scenario, {3000000}, refundHeight));
  TEST(scenario.node.mineUpTo(refundHeight));

  const EscrowNote& note = scenario.notes[0];
  TransactionInputSwapNoteRefund input = refundInputFor(note);
  input.keyImage = addTorsion(note.keyImage);
  input.partyAKeyImage = addTorsion(note.partyAImage);
  Crypto::DLEQProof ground;
  TEST(grindTorsionProof(note, scenario.secrets, input.partyAKeyImage, ground));
  input.partyAProof = toWireProof(ground);

  const Transaction doubleSpend = refundTransaction(scenario, {input}, BLOCK_MAJOR_VERSION_11);
  TEST(!scenario.node.poolAccepts(doubleSpend));
  TEST(!connects(scenario.node, {doubleSpend}));
  TEST(!keyImageSpent(scenario.node, input.keyImage));
}

Transaction escrowClaim(const EscrowNote& funded, const Crypto::KeyImage& image, const Crypto::SecretKey& claimSecret,
                        const Crypto::PublicKey& claimPublic, TestNode& node, uint8_t major, uint8_t extraTag) {
  Transaction tx;
  tx.version = TRANSACTION_VERSION_2;
  tx.unlockTime = 0;
  TransactionInputSwapEscrow input;
  input.amount = funded.terms.amount;
  input.escrowTxId = funded.fundingTxId;
  input.escrowOutputIndex = static_cast<uint16_t>(funded.outputIndex);
  input.mode = 0;
  input.keyImage = image;
  tx.inputs.push_back(input);
  addPayoutOutputs(node, tx, payoutAfterFee(node, major, funded.terms.amount));
  tx.extra.push_back(extraTag);
  Crypto::Hash prefixHash;
  getObjectHash(*static_cast<TransactionPrefix*>(&tx), prefixHash);
  tx.signatures.emplace_back(1);
  Crypto::generate_signature(prefixHash, claimPublic, claimSecret, tx.signatures.back()[0]);
  return tx;
}

void testTwoClaimsOfOneSwapEscrowNeverShareATemplate() {
  EscrowScenario scenario;
  TEST(scenario.node.ok);
  const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.mineUpTo(v11Height + 3));

  Crypto::PublicKey claimPublic;
  Crypto::SecretKey claimSecret;
  Crypto::generate_keys(claimPublic, claimSecret);
  TransactionOutputSwapEscrow escrow;
  escrow.claimKey = claimPublic;
  escrow.refundKey = scenario.secrets.refundPublic;
  escrow.adaptorPoint = scenario.secrets.partyAPublic;
  escrow.refundTimeout = scenario.node.height() + 500;
  const TransactionOutputTarget target = escrow;

  std::vector<EscrowNote> notes = {makeNote(scenario.secrets, 0, 3000000, escrow.refundTimeout)};
  const Transaction funding = fundingTransaction(scenario.node, notes, scenario.node.nextTemplate().majorVersion, 0, &target);
  TEST(scenario.node.poolAccepts(funding));
  TEST(scenario.node.mineNext());
  TEST(scenario.node.chain().haveTransaction(notes[0].fundingTxId));

  Crypto::PublicKey imagePublic;
  Crypto::SecretKey imageSecret;
  Crypto::generate_keys(imagePublic, imageSecret);
  Crypto::KeyImage image;
  Crypto::generate_key_image(imagePublic, imageSecret, image);

  const Transaction first = escrowClaim(notes[0], image, claimSecret, claimPublic, scenario.node, BLOCK_MAJOR_VERSION_11, 0x00);
  const Transaction second = escrowClaim(notes[0], image, claimSecret, claimPublic, scenario.node, BLOCK_MAJOR_VERSION_11, 0x01);
  TEST(getObjectHash(first) != getObjectHash(second));
  TEST(scenario.node.poolAccepts(first));
  TEST(!scenario.node.poolAccepts(second));
  TEST(keptByBlockAccepts(scenario.node, second, BLOCK_MAJOR_VERSION_11));

  const Block templateBlock = scenario.node.nextTemplate();
  size_t claimsInTemplate = 0;
  for (const Crypto::Hash& hash : templateBlock.transactionHashes) {
    if (hash == getObjectHash(first) || hash == getObjectHash(second)) ++claimsInTemplate;
  }
  TEST(claimsInTemplate == 1);
  TEST(scenario.node.mineNext());
  TEST(scenario.node.chain().haveTransaction(getObjectHash(first)));
  TEST(!scenario.node.chain().haveTransaction(getObjectHash(second)));
}

struct SilentProtocolQuery : ICryptoNoteProtocolQuery {
  bool addObserver(ICryptoNoteProtocolObserver*) override { return true; }
  bool removeObserver(ICryptoNoteProtocolObserver*) override { return true; }
  uint32_t getObservedHeight() const override { return 0; }
  size_t getPeerCount() const override { return 0; }
  bool isSynchronized() const override { return true; }
};

void testExplorerDescribesABlockWithARefund() {
  EscrowScenario scenario;
  TEST(scenario.node.ok);
  const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.mineUpTo(v11Height + 3));
  const uint32_t refundHeight = scenarioRefundHeight(scenario.node, BOUNDARY_PADDING);
  TEST(fundEscrow(scenario, {3000000}, refundHeight));
  TEST(scenario.node.mineUpTo(refundHeight));

  const Transaction refund = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.poolAccepts(refund));
  TEST(scenario.node.mineNext());

  Block tip;
  TEST(scenario.node.chain().getBlockByHash(scenario.node.chain().getTailId(), tip));
  SilentProtocolQuery protocol;
  BlockchainExplorerDataBuilder builder(*scenario.node.daemonCore, protocol);
  BlockDetails details;
  TEST(builder.fillBlockDetails(tip, details));
  bool described = false;
  for (const TransactionDetails& transaction : details.transactions) {
    if (transaction.hash != getObjectHash(refund)) continue;
    described = transaction.inputs.size() == 1 &&
                transaction.inputs[0].input.type() == typeid(TransactionInputToKeyDetails) &&
                boost::get<TransactionInputToKeyDetails>(transaction.inputs[0].input).keyImage ==
                    scenario.notes[0].keyImage;
  }
  TEST(described);
}

void testClaimAndRefundOfOneNoteExcludeEachOther() {
  for (bool claimFirst : {true, false}) {
    EscrowScenario scenario;
    TEST(scenario.node.ok);
    const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
    TEST(scenario.node.mineUpTo(v11Height + 3));
    const uint32_t refundHeight = scenarioRefundHeight(scenario.node, BOUNDARY_PADDING);
    TEST(fundEscrow(scenario, {3000000}, refundHeight));
    TEST(scenario.node.mineUpTo(refundHeight));

    const Transaction claim = claimTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
    const Transaction refund = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
    const Transaction& first = claimFirst ? claim : refund;
    const Transaction& second = claimFirst ? refund : claim;
    const char* label = claimFirst ? "claim then refund" : "refund then claim";

    TEST_NAMED(label, keptByBlockAccepts(scenario.node, first, BLOCK_MAJOR_VERSION_11));
    TEST_NAMED(label, !scenario.node.poolAccepts(second));
    TEST_NAMED(label, !keyImageSpent(scenario.node, scenario.notes[0].keyImage));

    TEST_NAMED(label, scenario.node.mineNext());
    TEST_NAMED(label, scenario.node.chain().haveTransaction(getObjectHash(first)));
    TEST_NAMED(label, keyImageSpent(scenario.node, scenario.notes[0].keyImage));
    TEST_NAMED(label, !scenario.node.poolAccepts(second));
    TEST_NAMED(label, !connects(scenario.node, {second}));
    TEST_NAMED(label, !connects(scenario.node, {first}));
    TEST_NAMED(label, !scenario.node.poolAccepts(first));
  }
}

void testDoubleRefundIsRefused() {
  EscrowScenario scenario;
  TEST(scenario.node.ok);
  const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.mineUpTo(v11Height + 3));
  const uint32_t refundHeight = scenarioRefundHeight(scenario.node, BOUNDARY_PADDING);
  TEST(fundEscrow(scenario, {3000000, 1000000}, refundHeight));
  TEST(scenario.node.mineUpTo(refundHeight));

  const Transaction refund = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
  Transaction sameNoteOtherTx = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
  sameNoteOtherTx.extra.push_back(0x00);
  sameNoteOtherTx.extra.push_back(0x00);
  signRefundInputs(sameNoteOtherTx, scenario.secrets.refundPublic, scenario.secrets.refund);
  TEST(getObjectHash(sameNoteOtherTx) != getObjectHash(refund));

  TEST(scenario.node.poolAccepts(refund));
  TEST(!scenario.node.poolAccepts(sameNoteOtherTx));
  TEST(!connects(scenario.node, {refund, sameNoteOtherTx}));
  TEST(!keyImageSpent(scenario.node, scenario.notes[0].keyImage));

  Transaction twiceInOneTx = refundTransactionOfNotes(scenario, {0, 0}, BLOCK_MAJOR_VERSION_11);
  TEST(!connects(scenario.node, {twiceInOneTx}));
  TEST(!keyImageSpent(scenario.node, scenario.notes[0].keyImage));

  TEST(scenario.node.mineNext());
  TEST(keyImageSpent(scenario.node, scenario.notes[0].keyImage));
  TEST(!scenario.node.poolAccepts(sameNoteOtherTx));
  TEST(!connects(scenario.node, {sameNoteOtherTx}));
  TEST(!connects(scenario.node, {refund}));

  const Transaction otherNote = refundTransactionOfNotes(scenario, {1}, BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.poolAccepts(otherNote));
  TEST(scenario.node.mineNext());
  TEST(keyImageSpent(scenario.node, scenario.notes[1].keyImage));
}

void testRefundWaitsForTheFundingTransactionToUnlock() {
  EscrowScenario scenario;
  TEST(scenario.node.ok);
  const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.mineUpTo(v11Height + 3));
  const uint32_t refundHeight = scenarioRefundHeight(scenario.node, BOUNDARY_PADDING);
  const uint32_t unlockHeight = refundHeight + 5;
  TEST(fundEscrow(scenario, {3000000}, refundHeight, unlockHeight));
  const Transaction refund = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);

  TEST(scenario.node.mineUpTo(refundHeight + 1));
  TEST(!scenario.node.poolAccepts(refund));
  TEST(!connects(scenario.node, {refund}));
  TEST(scenario.node.mineUpTo(unlockHeight + 1));
  TEST(scenario.node.poolAccepts(refund));
  TEST(scenario.node.mineNext());
  TEST(keyImageSpent(scenario.node, scenario.notes[0].keyImage));
}

void testSevenNoteRoundTrip() {
  for (bool refund : {true, false}) {
    EscrowScenario scenario;
    TEST(scenario.node.ok);
    const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
    TEST(scenario.node.mineUpTo(v11Height + 3));
    const uint32_t refundHeight = scenarioRefundHeight(scenario.node, BOUNDARY_PADDING);
    const std::vector<uint64_t> amounts = noteAmountsSevenWay();
    TEST(fundEscrow(scenario, amounts, refundHeight));
    TEST(scenario.notes.size() == 7);
    std::set<uint32_t> outputIndexes;
    for (const EscrowNote& note : scenario.notes) outputIndexes.insert(note.outputIndex);
    TEST(outputIndexes.size() == 7);

    std::vector<size_t> everyNote = {0, 1, 2, 3, 4, 5, 6};
    uint64_t escrowTotal = 0;
    for (uint64_t amount : amounts) escrowTotal += amount;
    const char* label = refund ? "seven notes refunded" : "seven notes claimed";
    Transaction spend;
    if (refund) {
      TEST_NAMED(label, scenario.node.mineUpTo(refundHeight));
      spend = refundTransactionOfNotes(scenario, everyNote, BLOCK_MAJOR_VERSION_11);
    } else {
      spend = claimTransactionOfNotes(scenario, everyNote, BLOCK_MAJOR_VERSION_11);
    }
    TEST_NAMED(label, spend.inputs.size() == 7);
    uint64_t paid = 0;
    for (const TransactionOutput& output : spend.outputs) paid += output.amount;
    TEST_NAMED(label, paid < escrowTotal && escrowTotal - paid >= scenario.node.currency.minimumFee(BLOCK_MAJOR_VERSION_11, spend.outputs.size()));
    if (refund) {
      TEST_NAMED(label, scenario.node.poolAccepts(spend));
      TEST_NAMED(label, scenario.node.mineNext());
    } else {
      TEST_NAMED(label, connects(scenario.node, {spend}));
    }
    TEST_NAMED(label, scenario.node.chain().haveTransaction(getObjectHash(spend)));
    for (const EscrowNote& note : scenario.notes) {
      TEST_NAMED(label, keyImageSpent(scenario.node, note.keyImage));
    }
    const Transaction& lastNoteAgain = refund ? claimTransactionOfNotes(scenario, {6}, BLOCK_MAJOR_VERSION_11)
                                              : refundTransactionOfNotes(scenario, {6}, BLOCK_MAJOR_VERSION_11);
    TEST_NAMED(label, !connects(scenario.node, {lastNoteAgain}));
  }
}

bool mineBlockWith(TestNode& node, const std::vector<Transaction>& transactions, Block& mined) {
  mined = blockOf(node, transactions);
  block_verification_context bvc = boost::value_initialized<block_verification_context>();
  const uint32_t blockHeight = node.height();
  std::lock_guard<decltype(node.chain().m_blockchain_lock)> lock(node.chain().m_blockchain_lock);
  return node.chain().pushBlock(mined, transactions, get_block_hash(mined), bvc, blockHeight) &&
         bvc.m_added_to_main_chain;
}

bool pushKnownBlock(TestNode& node, const Block& block, const std::vector<Transaction>& transactions) {
  block_verification_context bvc = boost::value_initialized<block_verification_context>();
  std::lock_guard<decltype(node.chain().m_blockchain_lock)> lock(node.chain().m_blockchain_lock);
  return node.chain().pushBlock(block, transactions, get_block_hash(block), bvc, node.height()) &&
         bvc.m_added_to_main_chain;
}

void popTip(TestNode& node) {
  const Crypto::Hash tip = node.chain().getTailId();
  std::lock_guard<decltype(node.chain().m_blockchain_lock)> lock(node.chain().m_blockchain_lock);
  node.chain().popBlock(tip);
}

void testReorgAcrossARefundAndAClaim() {
  for (bool refundFirst : {true, false}) {
    EscrowScenario scenario;
    TEST(scenario.node.ok);
    const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
    TEST(scenario.node.mineUpTo(v11Height + 3));
    const uint32_t refundHeight = scenarioRefundHeight(scenario.node, BOUNDARY_PADDING);
    TEST(fundEscrow(scenario, {3000000, 1000000}, refundHeight));
    TEST(scenario.node.mineUpTo(refundHeight + 1));

    const char* label = refundFirst ? "refund replaced by claim" : "claim replaced by refund";
    const Transaction refund = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
    const Transaction claim = claimTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
    const Transaction& firstSpend = refundFirst ? refund : claim;
    const Transaction& rivalSpend = refundFirst ? claim : refund;
    const Crypto::KeyImage image = scenario.notes[0].keyImage;
    const Crypto::KeyImage untouchedImage = scenario.notes[1].keyImage;
    const uint32_t forkHeight = scenario.node.height();

    Block firstBlock;
    TEST_NAMED(label, mineBlockWith(scenario.node, {firstSpend}, firstBlock));
    TEST_NAMED(label, keyImageSpent(scenario.node, image));
    popTip(scenario.node);
    TEST_NAMED(label, scenario.node.height() == forkHeight);
    TEST_NAMED(label, !keyImageSpent(scenario.node, image));
    TEST_NAMED(label, !scenario.node.chain().haveTransaction(getObjectHash(firstSpend)));

    Block rivalOne;
    TEST_NAMED(label, mineBlockWith(scenario.node, {rivalSpend}, rivalOne));
    TEST_NAMED(label, keyImageSpent(scenario.node, image));
    TEST_NAMED(label, !connects(scenario.node, {firstSpend}));
    TEST_NAMED(label, scenario.node.mineNext());
    TEST_NAMED(label, scenario.node.height() == forkHeight + 2);
    TEST_NAMED(label, keyImageSpent(scenario.node, image));
    TEST_NAMED(label, !keyImageSpent(scenario.node, untouchedImage));
    TEST_NAMED(label, !scenario.node.poolAccepts(firstSpend));

    popTip(scenario.node);
    popTip(scenario.node);
    TEST_NAMED(label, scenario.node.height() == forkHeight);
    TEST_NAMED(label, !keyImageSpent(scenario.node, image));
    TEST_NAMED(label, pushKnownBlock(scenario.node, firstBlock, {firstSpend}));
    TEST_NAMED(label, keyImageSpent(scenario.node, image));
    TEST_NAMED(label, !connects(scenario.node, {rivalSpend}));
  }
}

size_t occurrences(TestNode& node, const std::string& text) {
  const std::string log = node.logText.str();
  size_t count = 0;
  for (size_t at = log.find(text); at != std::string::npos; at = log.find(text, at + 1)) ++count;
  return count;
}

constexpr uint32_t ROOMY_V11_HEIGHT = 60;
constexpr const char* NOTE_REFUND_BLOCK_LOG_MARK = "carries a swap note refund input before v11";

void testRefundIsRefusedBelowV11() {
  EscrowScenario scenario(ROOMY_V11_HEIGHT);
  TEST(scenario.node.ok);
  TEST(scenario.node.mineUpTo(FIRST_V10_HEIGHT + 12));
  TEST(scenario.node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);
  TEST(fundEscrow(scenario, {3000000}, FIRST_V10_HEIGHT));
  TEST(scenario.node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  const Transaction tx = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_10);
  const size_t refusalsBefore = scenario.node.predicateRefusals();

  size_t gateHits = occurrences(scenario.node, NOTE_REFUND_V11_LOG_MARK);
  tx_verification_context poolVerdict = boost::value_initialized<tx_verification_context>();
  TEST(!scenario.node.daemonCore->handle_incoming_tx(toBinaryArray(tx), poolVerdict, false, 0));
  TEST(poolVerdict.m_verification_failed && !poolVerdict.m_added_to_pool);
  TEST(occurrences(scenario.node, NOTE_REFUND_V11_LOG_MARK) == gateHits + 1);

  gateHits = occurrences(scenario.node, NOTE_REFUND_V11_LOG_MARK);
  tx_verification_context keptVerdict = boost::value_initialized<tx_verification_context>();
  TEST(!scenario.node.daemonCore->handle_incoming_tx(toBinaryArray(tx), keptVerdict, true, BLOCK_MAJOR_VERSION_10));
  TEST(keptVerdict.m_verification_failed && !keptVerdict.m_added_to_pool);
  TEST(occurrences(scenario.node, NOTE_REFUND_V11_LOG_MARK) == gateHits + 1);
  TEST(scenario.node.daemonCore->m_mempool.get_transactions_count() == 0);

  const size_t blockGateHits = occurrences(scenario.node, NOTE_REFUND_BLOCK_LOG_MARK);
  TEST(!connects(scenario.node, {tx}));
  TEST(occurrences(scenario.node, NOTE_REFUND_BLOCK_LOG_MARK) == blockGateHits + 1);
  TEST(!keyImageSpent(scenario.node, scenario.notes[0].keyImage));
  TEST(scenario.node.predicateRefusals() == refusalsBefore);

  TEST(scenario.node.mineUpTo(ROOMY_V11_HEIGHT + 2));
  TEST(scenario.node.nextTemplate().majorVersion >= BLOCK_MAJOR_VERSION_11);
  const Transaction atV11 = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.poolAccepts(atV11));
  TEST(scenario.node.mineNext());
  TEST(keyImageSpent(scenario.node, scenario.notes[0].keyImage));
}

void testRefundIsRefusedInTheLastBlockBeforeV11() {
  EscrowScenario scenario;
  TEST(scenario.node.ok);
  const uint32_t v11Height = scenario.node.currency.upgradeHeight(BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.mineUpTo(v11Height - 2));
  TEST(fundEscrow(scenario, {3000000}, v11Height - 1));
  TEST(scenario.node.mineUpTo(v11Height));
  TEST(scenario.node.height() == v11Height);
  TEST(scenario.node.chain().getBlockMajorVersionForHeight(v11Height) == BLOCK_MAJOR_VERSION_10);
  TEST(scenario.node.nextTemplate().majorVersion == BLOCK_MAJOR_VERSION_10);

  const Transaction refund = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_10);
  const size_t gateHits = occurrences(scenario.node, NOTE_REFUND_V11_LOG_MARK);
  const size_t blockGateHits = occurrences(scenario.node, NOTE_REFUND_BLOCK_LOG_MARK);
  TEST(!scenario.node.poolAccepts(refund));
  TEST(!keptByBlockAccepts(scenario.node, refund, BLOCK_MAJOR_VERSION_10));
  TEST(occurrences(scenario.node, NOTE_REFUND_V11_LOG_MARK) == gateHits + 2);
  TEST(!connects(scenario.node, {refund}));
  TEST(occurrences(scenario.node, NOTE_REFUND_BLOCK_LOG_MARK) == blockGateHits + 1);
  TEST(scenario.node.height() == v11Height);

  TEST(scenario.node.mineNext());
  TEST(scenario.node.nextTemplate().majorVersion >= BLOCK_MAJOR_VERSION_11);
  const Transaction atV11 = refundTransactionOfNotes(scenario, {0}, BLOCK_MAJOR_VERSION_11);
  TEST(scenario.node.poolAccepts(atV11));
}

void testInputTagsAgreeWithRelease11013() {
  const std::vector<std::pair<uint8_t, TransactionInput>> alternatives = {
      {0xff, BaseInput{}},
      {0x2, KeyInput{}},
      {0x3, MultisignatureInput{}},
      {0x4, TransactionInputCommitmentSpend{}},
      {0x8, TransactionInputCommitmentTransfer{}},
      {0x5, TransactionInputUnified{}},
      {0x6, TransactionInputSwapEscrow{}},
      {0x9, TransactionInputSwapNoteRefund{}},
  };
  std::set<uint8_t> introducedAfterRelease;
  for (const auto& alternative : alternatives) {
    Transaction tx = boost::value_initialized<Transaction>();
    tx.version = TRANSACTION_VERSION_1;
    tx.inputs.push_back(alternative.second);
    tx.signatures.emplace_back(getRequiredSignaturesCount(alternative.second));
    const BinaryArray blob = toBinaryArray(tx);
    const uint8_t tagByte = blob[TAG_OFFSET_AFTER_VERSION_UNLOCK_COUNT];
    TEST(tagByte == alternative.first);
    if (!Release11013::inputTagParses(tagByte)) introducedAfterRelease.insert(tagByte);
  }
  TEST((introducedAfterRelease == std::set<uint8_t>{0x6, 0x9}));
  for (uint32_t tag = 0; tag < 256; ++tag) {
    const bool released = Release11013::inputTagParses(static_cast<uint8_t>(tag));
    const bool known = tag == 0xff || tag == 0x2 || tag == 0x3 || tag == 0x4 || tag == 0x5 || tag == 0x8;
    TEST(released == known);
  }
}

}  // namespace

int main() {
  testNoteKeysAreDistinctAndBound();
  testPartialKeyImagesSumToTheNoteKeyImage();
  testInputSerializationRoundTrip();
  testInputTagsAgreeWithRelease11013();
  testRefundAtTheTimelockBoundary();
  testForgedRefundInputsAreRefused();
  testSelfConsistentInputFromForeignSecretsIsRefused();
  testRefundOfAnOutputWorthLessThanItsKeyTermsIsRefused();
  testTorsionShiftedKeyImageWithGroundProofIsRefused();
  testTwoClaimsOfOneSwapEscrowNeverShareATemplate();
  testExplorerDescribesABlockWithARefund();
  testClaimAndRefundOfOneNoteExcludeEachOther();
  testDoubleRefundIsRefused();
  testRefundWaitsForTheFundingTransactionToUnlock();
  testSevenNoteRoundTrip();
  testReorgAcrossARefundAndAClaim();
  testRefundIsRefusedBelowV11();
  testRefundIsRefusedInTheLastBlockBeforeV11();
  fprintf(stderr, "=== Swap note refund tests ===\nPassed: %d / %d\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
