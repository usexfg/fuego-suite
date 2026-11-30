#include <gtest/gtest.h>

#include <cstring>
#include <vector>

#include "CryptoNoteCore/TransactionExtra.h"
#include "CryptoNoteConfig.h"
#include "crypto/crypto.h"

namespace {

Crypto::Hash hashWithByte(uint8_t value) {
    Crypto::Hash hash{};
    std::memset(hash.data, value, sizeof(hash.data));
    return hash;
}

Crypto::Hash publicKeyHash(const Crypto::PublicKey& key) {
    Crypto::Hash hash{};
    std::memcpy(hash.data, key.data, sizeof(hash.data));
    return hash;
}

TEST(LimitOrderClaimKey, DifferentOrdersHaveDifferentKeys) {
    Crypto::PublicKey walletPublicKey{};
    Crypto::SecretKey walletSecret{};
    Crypto::generate_keys(walletPublicKey, walletSecret);

    const Crypto::Hash orderOne = hashWithByte(0x11);
    const Crypto::Hash orderTwo = hashWithByte(0x22);
    Crypto::PublicKey claimOne{}, claimTwo{}, repeatedOne{};
    Crypto::SecretKey secretOne{}, secretTwo{}, repeatedSecret{};

    ASSERT_TRUE(CryptoNote::deriveLimitClaimKeys(walletSecret, orderOne, claimOne, secretOne));
    ASSERT_TRUE(CryptoNote::deriveLimitClaimKeys(walletSecret, orderTwo, claimTwo, secretTwo));
    ASSERT_TRUE(CryptoNote::deriveLimitClaimKeys(walletSecret, orderOne, repeatedOne, repeatedSecret));

    EXPECT_NE(std::memcmp(claimOne.data, claimTwo.data, sizeof(claimOne.data)), 0);
    EXPECT_EQ(std::memcmp(claimOne.data, repeatedOne.data, sizeof(claimOne.data)), 0);
    EXPECT_EQ(std::memcmp(secretOne.data, repeatedSecret.data, sizeof(secretOne.data)), 0);
    EXPECT_NE(std::memcmp(claimOne.data, walletPublicKey.data, sizeof(claimOne.data)), 0);
}

TEST(LimitOrderClaimKey, CancellationUsesOrderClaimKeyNotWalletKey) {
    Crypto::PublicKey walletPublicKey{};
    Crypto::SecretKey walletSecret{};
    Crypto::generate_keys(walletPublicKey, walletSecret);

    const Crypto::Hash orderId = hashWithByte(0x33);
    const Crypto::Hash outputsHash = hashWithByte(0x44);
    Crypto::PublicKey claimPublicKey{};
    Crypto::SecretKey claimSecret{};
    ASSERT_TRUE(CryptoNote::deriveLimitClaimKeys(walletSecret, orderId, claimPublicKey, claimSecret));

    const Crypto::Hash claimKeyHash = publicKeyHash(claimPublicKey);
    const Crypto::Hash authHash = CryptoNote::getLimitWithdrawAuthHash(orderId, claimKeyHash, outputsHash);
    Crypto::Signature proof{};
    Crypto::generate_signature(authHash, claimPublicKey, claimSecret, proof);

    EXPECT_TRUE(Crypto::check_signature(authHash, claimPublicKey, proof));
    EXPECT_FALSE(Crypto::check_signature(authHash, walletPublicKey, proof));
    EXPECT_FALSE(Crypto::check_signature(authHash, claimPublicKey, Crypto::Signature{}));
}

TEST(LimitOrderClaimKey, PublicOrderExtraContainsNoWalletAddressHash) {
    Crypto::PublicKey walletPublicKey{};
    Crypto::SecretKey walletSecret{};
    Crypto::generate_keys(walletPublicKey, walletSecret);

    const Crypto::Hash orderId = hashWithByte(0x55);
    Crypto::PublicKey claimPublicKey{};
    Crypto::SecretKey claimSecret{};
    ASSERT_TRUE(CryptoNote::deriveLimitClaimKeys(walletSecret, orderId, claimPublicKey, claimSecret));

    std::vector<uint8_t> extra;
    ASSERT_TRUE(CryptoNote::addLimitDepositToExtra(extra, 1, 100, 1000, 0, orderId, publicKeyHash(claimPublicKey)));
    std::vector<CryptoNote::TransactionExtraField> fields;
    ASSERT_TRUE(CryptoNote::parseTransactionExtra(extra, fields));
    ASSERT_EQ(fields.size(), 1u);
    const auto& deposit = boost::get<CryptoNote::TransactionExtraLimitDeposit>(fields.front());
    EXPECT_EQ(std::memcmp(deposit.addressHash.data, claimPublicKey.data, sizeof(claimPublicKey.data)), 0);
    EXPECT_NE(std::memcmp(deposit.addressHash.data, walletPublicKey.data, sizeof(walletPublicKey.data)), 0);
}

TEST(LimitOrderClaimKey, LegacyDepositStaysWithdrawable) {
    Crypto::PublicKey spendPublicKey{};
    Crypto::SecretKey spendSecret{};
    Crypto::PublicKey viewPublicKey{};
    Crypto::SecretKey viewSecret{};
    Crypto::generate_keys(spendPublicKey, spendSecret);
    Crypto::generate_keys(viewPublicKey, viewSecret);

    std::vector<uint8_t> addressData(sizeof(spendPublicKey.data) + sizeof(viewPublicKey.data));
    std::memcpy(addressData.data(), spendPublicKey.data, sizeof(spendPublicKey.data));
    std::memcpy(addressData.data() + sizeof(spendPublicKey.data), viewPublicKey.data,
                sizeof(viewPublicKey.data));
    Crypto::Hash legacyAddressHash{};
    Crypto::cn_fast_hash(addressData.data(), addressData.size(), legacyAddressHash);

    CryptoNote::TransactionExtraLimitWithdraw withdraw{};
    withdraw.spendPublicKey = spendPublicKey;
    withdraw.viewPublicKey = viewPublicKey;

    EXPECT_TRUE(CryptoNote::ownsLimitDeposit(withdraw, legacyAddressHash, 1000));
    EXPECT_TRUE(CryptoNote::ownsLimitDeposit(withdraw, legacyAddressHash,
                                             CryptoNote::parameters::UPGRADE_HEIGHT_V11 - 1));
}

TEST(LimitOrderClaimKey, LegacyFormatRejectedForDepositsMadeAtV11OrLater) {
    Crypto::PublicKey spendPublicKey{};
    Crypto::SecretKey spendSecret{};
    Crypto::PublicKey viewPublicKey{};
    Crypto::SecretKey viewSecret{};
    Crypto::generate_keys(spendPublicKey, spendSecret);
    Crypto::generate_keys(viewPublicKey, viewSecret);

    std::vector<uint8_t> addressData(sizeof(spendPublicKey.data) + sizeof(viewPublicKey.data));
    std::memcpy(addressData.data(), spendPublicKey.data, sizeof(spendPublicKey.data));
    std::memcpy(addressData.data() + sizeof(spendPublicKey.data), viewPublicKey.data,
                sizeof(viewPublicKey.data));
    Crypto::Hash legacyAddressHash{};
    Crypto::cn_fast_hash(addressData.data(), addressData.size(), legacyAddressHash);

    CryptoNote::TransactionExtraLimitWithdraw withdraw{};
    withdraw.spendPublicKey = spendPublicKey;
    withdraw.viewPublicKey = viewPublicKey;

    EXPECT_FALSE(CryptoNote::ownsLimitDeposit(withdraw, legacyAddressHash,
                                              CryptoNote::parameters::UPGRADE_HEIGHT_V11));
}

TEST(LimitOrderClaimKey, ClaimKeyDepositRejectsOtherKeys) {
    Crypto::PublicKey walletPublicKey{};
    Crypto::SecretKey walletSecret{};
    Crypto::generate_keys(walletPublicKey, walletSecret);

    const Crypto::Hash orderId = hashWithByte(0x66);
    Crypto::PublicKey claimPublicKey{};
    Crypto::SecretKey claimSecret{};
    ASSERT_TRUE(CryptoNote::deriveLimitClaimKeys(walletSecret, orderId, claimPublicKey, claimSecret));

    CryptoNote::TransactionExtraLimitWithdraw withdraw{};
    withdraw.spendPublicKey = claimPublicKey;
    EXPECT_TRUE(CryptoNote::ownsLimitDeposit(withdraw, publicKeyHash(claimPublicKey),
                                             CryptoNote::parameters::UPGRADE_HEIGHT_V11));

    withdraw.spendPublicKey = walletPublicKey;
    EXPECT_FALSE(CryptoNote::ownsLimitDeposit(withdraw, publicKeyHash(claimPublicKey),
                                              CryptoNote::parameters::UPGRADE_HEIGHT_V11));
}

} // namespace
