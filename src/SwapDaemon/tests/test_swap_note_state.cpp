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

#include "SwapDaemon/SwapStateMachine.h"
#include "SwapDaemon/SwapTypes.h"
#include "Common/JsonValue.h"
#include "crypto/crypto.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace XfgSwap;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool condition, const char* label) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::printf("FAIL: %s\n%d checks, %d failures\n", label, g_checks, g_failures);
    std::exit(1);
  }
}

template <typename T>
static bool same(const T& a, const T& b) {
  return std::memcmp(&a, &b, sizeof(T)) == 0;
}

static const char* const ENCRYPTION_KEY = "0123456789abcdef0123456789abcdef";

static Crypto::PublicKey randomKey() {
  Crypto::PublicKey pub;
  Crypto::SecretKey sec;
  Crypto::generate_keys(pub, sec);
  return pub;
}

static SwapParams paramsWithNotes(size_t count, uint8_t amountProtocolVersion = 2) {
  SwapParams params{};
  params.swapId = "note-state-swap";
  params.pair = SwapPair::BCH;
  params.role = SwapRole::BOB;
  params.xfgAmount = 1000 * count;
  params.ctrAmount = 5;
  params.amountProtocolVersion = amountProtocolVersion;
  params.escrowFormat = EscrowFormat::NOTE_SPLIT;
  params.noteEscrow.format = EscrowFormat::NOTE_SPLIT;
  params.noteEscrow.fundingTxHash = Crypto::rand<Crypto::Hash>();
  params.noteEscrow.refundHeight = 777777;
  params.noteEscrow.refundKey = randomKey();
  const Crypto::Hash binding = Crypto::rand<Crypto::Hash>();
  for (size_t i = 0; i < count; ++i) {
    NoteEscrowNote entry;
    entry.note.terms.partyAKey = randomKey();
    entry.note.terms.partyBKey = randomKey();
    entry.note.terms.refundKey = params.noteEscrow.refundKey;
    entry.note.terms.refundHeight = params.noteEscrow.refundHeight;
    entry.note.terms.binding = binding;
    entry.note.terms.noteIndex = static_cast<uint32_t>(i);
    entry.note.terms.amount = 1000 + 3000 * i;
    entry.note.key = randomKey();
    entry.note.fundingTxId = params.noteEscrow.fundingTxHash;
    entry.note.outputIndex = static_cast<uint32_t>(i + 2);
    entry.note.globalIndex = static_cast<uint32_t>(900 + i);
    entry.note.keyImage = Crypto::rand<Crypto::KeyImage>();
    entry.note.imagesKnown = true;
    entry.adaptorHashed = randomKey();
    entry.adaptorKnown = true;
    entry.ring.globalIndices = {5, 17, 900 + static_cast<uint32_t>(i)};
    entry.ring.keys = {randomKey(), randomKey(), entry.note.key};
    entry.ring.realIndex = 2;
    entry.ringAgreed = true;
    SwapNoteSigner signer(binding, static_cast<uint32_t>(i), entry.note.key);
    signer.prepare();
    entry.signer = signer.state();
    params.noteEscrow.notes.push_back(entry);
  }
  return params;
}

static SwapStateMachine reload(const SwapStateMachine& sm, const std::string& key = ENCRYPTION_KEY) {
  SwapStateMachine loaded = SwapStateMachine::deserialize(sm.serialize());
  loaded.setEncryptionKey(key);
  loaded.decryptStoredSecret();
  return loaded;
}

static void testRoundTrip() {
  for (size_t count : {size_t(1), size_t(2), size_t(7)}) {
    SwapStateMachine sm(paramsWithNotes(count));
    sm.setEncryptionKey(ENCRYPTION_KEY);
    SwapStateMachine loaded = reload(sm);
    const NoteEscrowRecord& before = sm.params().noteEscrow;
    const NoteEscrowRecord& after = loaded.params().noteEscrow;
    check(loaded.params().escrowFormat == EscrowFormat::NOTE_SPLIT, "format survives the round trip");
    check(after.notes.size() == count, "note count survives");
    check(same(before.fundingTxHash, after.fundingTxHash) && before.refundHeight == after.refundHeight &&
              same(before.refundKey, after.refundKey),
          "funding hash, refund height and refund key survive");
    for (size_t i = 0; i < count; ++i) {
      const NoteEscrowNote& a = before.notes[i];
      const NoteEscrowNote& b = after.notes[i];
      check(a.note.terms.amount == b.note.terms.amount && same(a.note.key, b.note.key) &&
                a.note.outputIndex == b.note.outputIndex && a.note.globalIndex == b.note.globalIndex &&
                same(a.note.keyImage, b.note.keyImage) && a.note.imagesKnown == b.note.imagesKnown,
            "note data survives");
      check(a.ring.globalIndices == b.ring.globalIndices && a.ring.realIndex == b.ring.realIndex && a.ringAgreed == b.ringAgreed,
            "ring survives");
      check(same(a.signer.ourNonce.secret, b.signer.ourNonce.secret), "nonce secret is recovered after decryption");
      check(same(a.signer.ourCommitment, b.signer.ourCommitment) && b.signer.prepared, "nonce commitment survives");
    }
  }
}

static void testNonceSecretIsNotWrittenInTheClear() {
  SwapStateMachine sm(paramsWithNotes(2));
  sm.setEncryptionKey(ENCRYPTION_KEY);
  const std::string wire = sm.serialize();
  const Crypto::SecretKey secret = sm.params().noteEscrow.notes[0].signer.ourNonce.secret;
  check(wire.find(Common::podToHex(secret)) == std::string::npos, "nonce secret is not in the record");
  SwapStateMachine unkeyed(paramsWithNotes(2));
  check(unkeyed.serialize().empty(), "a live nonce without an encryption key is not written");
}

static void testSpentSessionRestarts() {
  SwapStateMachine sm(paramsWithNotes(3));
  sm.setEncryptionKey(ENCRYPTION_KEY);
  NoteEscrowNote& spent = sm.params().noteEscrow.notes[1];
  spent.signer.nonceConsumed = true;
  std::memset(&spent.signer.ourNonce.secret, 0, sizeof(spent.signer.ourNonce.secret));
  spent.peerResponseReceived = true;
  NoteEscrowNote& answered = sm.params().noteEscrow.notes[2];
  answered.signer.nonceConsumed = true;
  answered.ourResponseStored = true;

  Common::JsonValue written = Common::JsonValue::fromString(sm.serialize());
  const Common::JsonValue& writtenNotes = written("noteEscrow")("notes");
  check(writtenNotes[1]("signer")("ourNonceSecretEnc").getString().empty() &&
            writtenNotes[2]("signer")("ourNonceSecretEnc").getString().empty() &&
            !writtenNotes[0]("signer")("ourNonceSecretEnc").getString().empty(),
        "only a live nonce secret is written");

  SwapStateMachine loaded = reload(sm);
  const NoteEscrowRecord& after = loaded.params().noteEscrow;
  check(!after.notes[1].signer.prepared && !after.notes[1].signer.nonceConsumed && !after.notes[1].peerResponseReceived,
        "a consumed nonce without our stored response starts a new session");
  SwapNoteSigner resumed(after.notes[1].signer);
  Crypto::EllipticCurveScalar challenge{};
  Crypto::EllipticCurveScalar response;
  Crypto::SecretKey partialSecret;
  Crypto::PublicKey unusedPublic;
  Crypto::generate_keys(unusedPublic, partialSecret);
  check(!resumed.partialResponse(challenge, partialSecret, response), "a restarted session cannot sign without fresh nonces");
  check(after.notes[1].note.globalIndex == sm.params().noteEscrow.notes[1].note.globalIndex &&
            same(after.notes[1].note.key, sm.params().noteEscrow.notes[1].note.key),
        "the restart keeps the note itself");
  check(!after.notes[2].signer.nonceConsumed && !after.notes[2].ourResponseStored,
        "a restart takes every note with it, including one whose response is stored");
  check(!after.notes[0].signer.prepared, "an untouched session restarts with the others");
}

static void testRestartClearsTheFeeTable() {
  SwapParams params = paramsWithNotes(3);
  for (size_t i = 1; i <= CLAIM_FEE_TABLE_SIZE; ++i) params.noteEscrow.claimFeeFloors.push_back(1000 + i);
  params.noteEscrow.notes[1].signer.nonceConsumed = true;
  const size_t restarted = restoreNoteEscrowSecrets(params.noteEscrow, [](const std::vector<uint8_t>&, Crypto::SecretKey&) {
    return true;
  });
  check(restarted == 3, "one spent session restarts every note");
  check(params.noteEscrow.claimFeeFloors.empty(), "a restart clears the fee table");
  for (const NoteEscrowNote& entry : params.noteEscrow.notes) check(!entry.signer.prepared, "every signer is fresh");

  SwapParams intact = paramsWithNotes(2);
  for (size_t i = 1; i <= CLAIM_FEE_TABLE_SIZE; ++i) intact.noteEscrow.claimFeeFloors.push_back(i);
  for (NoteEscrowNote& entry : intact.noteEscrow.notes) {
    entry.signer.nonceConsumed = true;
    entry.ourResponseStored = true;
  }
  check(restoreNoteEscrowSecrets(intact.noteEscrow, [](const std::vector<uint8_t>&, Crypto::SecretKey&) { return true; }) == 0 &&
            intact.noteEscrow.claimFeeFloors.size() == CLAIM_FEE_TABLE_SIZE,
        "a signed session whose responses are stored keeps its fee table");
}

static bool floorsLoad(const std::string& first) {
  SwapParams params = paramsWithNotes(1);
  for (size_t i = 0; i < CLAIM_FEE_TABLE_SIZE; ++i) params.noteEscrow.claimFeeFloors.push_back(7);
  Common::JsonValue json;
  const NonceSecretPacker pack = [](const Crypto::SecretKey&, std::string& hexOut) {
    hexOut = "00";
    return true;
  };
  if (!noteEscrowToJson(params.noteEscrow, pack, json)) return false;
  Common::JsonValue floors(Common::JsonValue::ARRAY);
  floors.pushBack(first);
  for (size_t i = 1; i < CLAIM_FEE_TABLE_SIZE; ++i) floors.pushBack(std::string("7"));
  json.erase("claimFeeFloors");
  json.insert("claimFeeFloors", floors);
  NoteEscrowRecord loaded;
  return noteEscrowFromJson(json, loaded);
}

static void testFeeFloorsAreParsedStrictly() {
  check(floorsLoad("18446744073709551615"), "the largest floor loads");
  check(!floorsLoad("18446744073709551616"), "a floor above 2^64 - 1 is refused without throwing");
  check(!floorsLoad("99999999999999999999"), "a 20 digit overflow is refused");
  check(!floorsLoad("012"), "a floor with a leading zero is refused");
  check(!floorsLoad(""), "an empty floor is refused");
  check(!floorsLoad("1x"), "a floor with a non-digit is refused");
  check(!floorsLoad("-5"), "a negative floor is refused");
  check(!floorsLoad("000000000000000000001"), "a floor of more than 20 characters is refused");
}

static void testWrongKeyRestartsInsteadOfSigningWithZero() {
  SwapStateMachine sm(paramsWithNotes(2));
  sm.setEncryptionKey(ENCRYPTION_KEY);
  SwapStateMachine loaded = reload(sm, "fedcba9876543210fedcba9876543210");
  for (const NoteEscrowNote& entry : loaded.params().noteEscrow.notes) {
    check(!entry.signer.prepared, "a nonce that cannot be decrypted restarts the session");
  }
}

static void testMigrationDefaults() {
  for (uint8_t version : {uint8_t(1), uint8_t(2)}) {
    SwapParams params = paramsWithNotes(1, version);
    params.noteEscrow = NoteEscrowRecord();
    params.escrowFormat = escrowFormatOfLegacyRecord(version);
    SwapStateMachine sm(params);
    sm.setEncryptionKey(ENCRYPTION_KEY);
    Common::JsonValue root = Common::JsonValue::fromString(sm.serialize());
    Common::JsonValue older = root;
    older.erase("escrowFormat");
    older.erase("noteEscrow");
    older.erase("serVersion");
    older.insert("serVersion", static_cast<int64_t>(6));
    SwapStateMachine loaded = SwapStateMachine::deserialize(older.toString());
    check(loaded.params().escrowFormat == (version >= 2 ? EscrowFormat::SWAP_ESCROW_OUTPUT : EscrowFormat::LEGACY_KEYOUTPUT),
          "a record without an escrow format takes the one its amount protocol implies");
    check(loaded.params().noteEscrow.notes.empty(), "a migrated record carries no notes");
  }
  check(SwapParams{}.escrowFormat == EscrowFormat::LEGACY_KEYOUTPUT, "a swap is not note-split until it adopts notes");
}

static void testTheAgreedPriceSurvives() {
  SwapParams params = paramsWithNotes(1);
  params.ctrAmount = 101;
  params.ctrQuoted = 100;
  SwapStateMachine sm(params);
  sm.setEncryptionKey(ENCRYPTION_KEY);
  const SwapParams after = reload(sm).params();
  check(after.ctrAmount == 101 && after.ctrQuoted == 100, "the lock and the agreed price survive");
  Common::JsonValue root = Common::JsonValue::fromString(sm.serialize());
  root.erase("ctrQuoted");
  check(SwapStateMachine::deserialize(root.toString()).params().agreedPrice() == 101,
        "an older record's one amount is its price");
}

static void testSpendsOfEveryGroupSurvive() {
  SwapParams params = paramsWithNotes(3);
  params.noteEscrow.spends = {{"aa", "11"}, {"", ""}, {"bbcc", "22"}};
  SwapStateMachine sm(params);
  sm.setEncryptionKey(ENCRYPTION_KEY);
  const std::vector<NoteSpend> after = reload(sm).params().noteEscrow.spends;
  check(after.size() == 3, "one entry per group survives");
  for (size_t i = 0; i < after.size(); ++i) {
    check(after[i].txHex == params.noteEscrow.spends[i].txHex && after[i].txId == params.noteEscrow.spends[i].txId,
          "the transaction and its id survive in place");
  }

  Common::JsonValue root = Common::JsonValue::fromString(sm.serialize());
  Common::JsonValue record = root("noteEscrow");
  record.erase("spends");
  root.erase("noteEscrow");
  root.insert("noteEscrow", record);
  const SwapStateMachine older = SwapStateMachine::deserialize(root.toString());
  check(older.params().noteEscrow.spends.empty() && older.params().noteEscrow.notes.size() == 3,
        "a record written before the spends loads");

  for (const char* broken : {"{}", "[1]", "[{\"txHex\":\"aa\"}]", "[{\"txHex\":1,\"txId\":\"11\"}]"}) {
    Common::JsonValue damaged = record;
    damaged.erase("spends");
    damaged.insert("spends", Common::JsonValue::fromString(broken));
    NoteEscrowRecord loaded;
    check(!noteEscrowFromJson(damaged, loaded), "a damaged spend list is refused");
  }
}

static void testLegacySwapPersistsAsLegacy() {
  check(SwapParams{}.escrowFormat == EscrowFormat::LEGACY_KEYOUTPUT, "a swap is not note-split until it adopts notes");
  SwapParams params{};
  params.swapId = "legacy-path-swap";
  params.role = SwapRole::BOB;
  params.xfgAmount = 10000;
  params.pair = SwapPair::BCH;
  params.amountProtocolVersion = 2;
  Crypto::generate_keys(params.ourSwapPubKey, params.ourSwapSecKey);
  SwapStateMachine sm(params);
  sm.setEncryptionKey(ENCRYPTION_KEY);
  const std::string wire = sm.serialize();
  check(!wire.empty(), "a swap that never adopted notes persists");
  check(wire.find("\"noteEscrow\"") == std::string::npos, "a swap that never adopted notes persists no note record");
  SwapStateMachine loaded = SwapStateMachine::deserialize(wire);
  check(loaded.params().escrowFormat == EscrowFormat::LEGACY_KEYOUTPUT, "it reloads as a legacy escrow");

  SwapParams split = params;
  split.escrowFormat = EscrowFormat::NOTE_SPLIT;
  SwapStateMachine empty(split);
  empty.setEncryptionKey(ENCRYPTION_KEY);
  check(empty.serialize().empty(), "a note-split swap without notes is not persisted");

  SwapStateMachine withNotes(paramsWithNotes(2));
  withNotes.setEncryptionKey(ENCRYPTION_KEY);
  Common::JsonValue root = Common::JsonValue::fromString(withNotes.serialize());
  Common::JsonValue record = root("noteEscrow");
  record.erase("notes");
  record.insert("notes", Common::JsonValue(Common::JsonValue::ARRAY));
  root.erase("noteEscrow");
  root.insert("noteEscrow", record);
  bool threw = false;
  try { SwapStateMachine::deserialize(root.toString()); } catch (const std::exception&) { threw = true; }
  check(threw, "a note-split record without notes is refused on load");
}

static void testCorruptRecordsAreRefused() {
  SwapStateMachine sm(paramsWithNotes(2));
  sm.setEncryptionKey(ENCRYPTION_KEY);
  const std::string wire = sm.serialize();

  std::string noFormat = wire;
  noFormat.replace(noFormat.find("\"escrowFormat\""), 14, "\"escrowFormaX\"");
  bool threw = false;
  try { SwapStateMachine::deserialize(noFormat); } catch (const std::exception&) { threw = true; }
  check(threw, "a version 7 record without an escrow format is refused");

  std::string badFormat = wire;
  const size_t at = badFormat.find("\"escrowFormat\":2");
  badFormat.replace(at, 16, "\"escrowFormat\":9");
  threw = false;
  try { SwapStateMachine::deserialize(badFormat); } catch (const std::exception&) { threw = true; }
  check(threw, "an unknown escrow format is refused");

  std::string noNotes = wire;
  noNotes.replace(noNotes.find("\"noteEscrow\""), 12, "\"noteEscrowX\"");
  threw = false;
  try { SwapStateMachine::deserialize(noNotes); } catch (const std::exception&) { threw = true; }
  check(threw, "a note-split record without its note record is refused");

  SwapStateMachine tooMany(paramsWithNotes(33));
  tooMany.setEncryptionKey(ENCRYPTION_KEY);
  threw = false;
  try { SwapStateMachine::deserialize(tooMany.serialize()); } catch (const std::exception&) { threw = true; }
  check(threw, "a record of 33 notes is refused");

  std::string badAmount = wire;
  const size_t amountAt = badAmount.find("\"amount\":\"1000\"");
  badAmount.replace(amountAt, 15, "\"amount\":\"01000\"");
  threw = false;
  try { SwapStateMachine::deserialize(badAmount); } catch (const std::exception&) { threw = true; }
  check(threw, "a zero-padded note amount is refused");
}

int main() {
  testLegacySwapPersistsAsLegacy();
  testRoundTrip();
  testTheAgreedPriceSurvives();
  testSpendsOfEveryGroupSurvive();
  testNonceSecretIsNotWrittenInTheClear();
  testSpentSessionRestarts();
  testRestartClearsTheFeeTable();
  testFeeFloorsAreParsedStrictly();
  testWrongKeyRestartsInsteadOfSigningWithZero();
  testMigrationDefaults();
  testCorruptRecordsAreRefused();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
