// Copyright (c) 2017-2026 Fuego Developers
//
// This file is part of Fuego.
//
// walletd refuses to expose an unauthenticated RPC on a non-loopback address, and
// RPC secrets are compared through fixed-size digests.

#include "gtest/gtest.h"

#include <string>

#include "PaymentGateService/PaymentServiceConfiguration.h"
#include "crypto/constant_time.h"

namespace {

PaymentService::Configuration configurationWith(const std::string& bindAddress, const std::string& rpcPassword) {
  PaymentService::Configuration configuration;
  configuration.bindAddress = bindAddress;
  configuration.rpcPassword = rpcPassword;
  return configuration;
}

}

TEST(WalletdRpcAuth, WildcardBindWithoutPasswordIsRefused) {
  EXPECT_THROW(configurationWith("0.0.0.0", "").validateRpcAuthentication(), PaymentService::ConfigurationError);
}

TEST(WalletdRpcAuth, RefusalNamesTheRpcPasswordFlag) {
  try {
    configurationWith("0.0.0.0", "").validateRpcAuthentication();
    FAIL() << "expected ConfigurationError";
  } catch (const PaymentService::ConfigurationError& error) {
    EXPECT_NE(std::string(error.what()).find("--rpc-password"), std::string::npos);
  }
}

TEST(WalletdRpcAuth, LoopbackBindWithoutPasswordIsAllowed) {
  EXPECT_NO_THROW(configurationWith("127.0.0.1", "").validateRpcAuthentication());
  EXPECT_NO_THROW(configurationWith("127.45.6.7", "").validateRpcAuthentication());
  EXPECT_NO_THROW(configurationWith("::1", "").validateRpcAuthentication());
}

TEST(WalletdRpcAuth, WildcardBindWithPasswordIsAllowed) {
  EXPECT_NO_THROW(configurationWith("0.0.0.0", "secret").validateRpcAuthentication());
}

TEST(WalletdRpcAuth, PublicAndUnparseableBindWithoutPasswordIsRefused) {
  EXPECT_THROW(configurationWith("192.168.1.10", "").validateRpcAuthentication(), PaymentService::ConfigurationError);
  EXPECT_THROW(configurationWith("128.0.0.1", "").validateRpcAuthentication(), PaymentService::ConfigurationError);
  EXPECT_THROW(configurationWith("localhost.example", "").validateRpcAuthentication(), PaymentService::ConfigurationError);
  EXPECT_THROW(configurationWith("", "").validateRpcAuthentication(), PaymentService::ConfigurationError);
}

TEST(SecretsEqual, MatchesOnlyIdenticalSecrets) {
  EXPECT_TRUE(Crypto::secretsEqual("token", "token"));
  EXPECT_TRUE(Crypto::secretsEqual("", ""));
  EXPECT_FALSE(Crypto::secretsEqual("token", "tokeN"));
  EXPECT_FALSE(Crypto::secretsEqual("token", "token2"));
  EXPECT_FALSE(Crypto::secretsEqual("token", ""));
}

TEST(SecretsEqual, DifferenceInLastDigestByteIsDetected) {
  const unsigned char left[4] = {1, 2, 3, 4};
  const unsigned char right[4] = {1, 2, 3, 5};
  EXPECT_FALSE(Crypto::equalBytesWithoutEarlyExit(left, right, 4));
  EXPECT_TRUE(Crypto::equalBytesWithoutEarlyExit(left, left, 4));
}
