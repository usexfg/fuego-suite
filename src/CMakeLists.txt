add_definitions(-DSTATICLIB)
add_definitions(-DCPPHTTPLIB_OPENSSL_SUPPORT)
include_directories(${CMAKE_SOURCE_DIR}/external/parallel_hashmap)
include_directories(${CMAKE_SOURCE_DIR}/external/httplib)

# Add JSON include directories globally for all targets
if(JSONCPP_INCLUDE_DIRS)
  include_directories(SYSTEM ${JSONCPP_INCLUDE_DIRS})
endif()

file(GLOB_RECURSE BlockchainExplorer BlockchainExplorer/*)
file(GLOB_RECURSE Common Common/*)
file(GLOB_RECURSE Crypto crypto/*)
add_library(Crypto STATIC ${Crypto})
file(GLOB_RECURSE CryptoNoteCore CryptoNoteCore/* CryptoNoteConfig.h DynamicRingSize.cpp OSPEADDecoySelection.cpp)
file(GLOB_RECURSE Treasury Treasury/*)
list(APPEND CryptoNoteCore ${Treasury})
file(GLOB_RECURSE CryptoNoteProtocol CryptoNoteProtocol/*)
file(GLOB_RECURSE Daemon Daemon/*)
list(APPEND Daemon SwapDaemon/SwapHashLock.cpp)
file(GLOB_RECURSE Http HTTP/*)
file(GLOB_RECURSE InProcessNode InProcessNode/*)
file(GLOB_RECURSE Logging Logging/*)
# Optimizer sources
file(GLOB_RECURSE NodeRpcProxy NodeRpcProxy/*)
file(GLOB_RECURSE P2p P2p/*)
file(GLOB_RECURSE Net net/*)
file(GLOB_RECURSE RPC_SOURCES Rpc/*)
file(GLOB_RECURSE Serialization Serialization/*)
# Source files defined directly in add_executable calls

file(GLOB_RECURSE Transfers Transfers/*)
file(GLOB_RECURSE Wallet Wallet/*)
file(GLOB_RECURSE WalletLegacy WalletLegacy/*)
file(GLOB_RECURSE JsonRpcServer JsonRpcServer/*)
file(GLOB_RECURSE PaymentGate PaymentGate/*)
file(GLOB_RECURSE PaymentGateService PaymentGateService/*)
file(GLOB_RECURSE SimpleWallet SimpleWallet/*)

# Remove duplicate glob definition and explicitly define library sources
list(REMOVE_ITEM SimpleWallet SimpleWallet/main.cpp)

# Adaptor swap protocol helpers needed by wallet commands
list(APPEND SimpleWallet
    SwapDaemon/AdaptorSwap.cpp
    SwapDaemon/SwapTypes.cpp
)

# Optimizer sources - explicit path
set(OPTIMIZER_SOURCES
    OptimizerSrc/Optimizer.cpp
)

# Tor integration - only if enabled via top-level option
if(ENABLE_FUEGOTOR)
  add_subdirectory(FuegoTor)
endif()

# I2P integration
add_subdirectory(FuegoI2P)

# Meshtastic integration for offline/off-grid fallback
#add_subdirectory(FuegoMeshtastic)

# Define ENABLE_FUEGOMESH globally for targets that need it
#add_compile_definitions(ENABLE_FUEGOMESH)

# Eldernode services
# add_subdirectory(EldernodeIndexManager)
# add_subdirectory(BurnDepositValidationService)

# System files
if(MSVC)
  file(GLOB_RECURSE System Platform/Windows/System/* System/*)
elseif(APPLE)
  file(GLOB_RECURSE System Platform/OSX/System/* System/*)
elseif(ANDROID)
  file(GLOB_RECURSE System Platform/Android/System/* System/* Platform/Posix/System/*)
elseif(FREEBSD)
  file(GLOB_RECURSE System Platform/FreeBSD/System/* System/* Platform/Posix/System/*)
else()
  file(GLOB_RECURSE System System/* Platform/Linux/System/* Platform/Posix/System/*)
endif()

# Explicitly include platform-specific files
if(MSVC)
  list(APPEND System Platform/Windows/System/Ipv4Resolver.cpp Platform/Windows/System/ErrorMessage.cpp Platform/Windows/System/Future.h)
elseif(APPLE)
  list(APPEND System Platform/OSX/System/Ipv4Resolver.cpp Platform/OSX/System/ErrorMessage.cpp Platform/OSX/System/Future.h)
elseif(ANDROID)
  list(APPEND System Platform/Android/System/Ipv4Resolver.cpp Platform/Android/System/ErrorMessage.cpp Platform/Android/System/Future.h)
elseif(FREEBSD)
  list(APPEND System Platform/FreeBSD/System/Ipv4Resolver.cpp Platform/FreeBSD/System/ErrorMessage.cpp Platform/FreeBSD/System/Future.h)
else()
  list(APPEND System Platform/Linux/System/Ipv4Resolver.cpp Platform/Linux/System/ErrorMessage.cpp Platform/Linux/System/Future.h)
endif()

  # Add Boost linking to existing System target

# Explicitly include ContextGroupTimeout files for all platforms
list(APPEND System
  System/ContextGroupTimeout.cpp
  System/ContextGroupTimeout.h
)

# Add platform-specific files
if(MSVC)
  list(APPEND System Platform/Windows/System/Ipv4Resolver.cpp Platform/Windows/System/ErrorMessage.cpp Platform/Windows/System/Future.h)
elseif(APPLE)
  list(APPEND System Platform/OSX/System/Ipv4Resolver.cpp Platform/OSX/System/ErrorMessage.cpp Platform/OSX/System/Future.h)
elseif(ANDROID)
  list(APPEND System Platform/Android/System/Ipv4Resolver.cpp Platform/Android/System/ErrorMessage.cpp Platform/Android/System/Future.h)
elseif(FREEBSD)
  list(APPEND System Platform/FreeBSD/System/Ipv4Resolver.cpp Platform/FreeBSD/System/ErrorMessage.cpp Platform/FreeBSD/System/Future.h)
else()
  list(APPEND System Platform/Linux/System/Ipv4Resolver.cpp Platform/Linux/System/ErrorMessage.cpp Platform/Linux/System/Future.h)
endif()

# Add ContextGroupTimeout.cpp directly to System library
set(SYSTEM_SOURCES ${System})

source_group("" FILES ${Common} ${Crypto} ${CryptoNoteCore} ${CryptoNoteProtocol} ${Daemon} ${JsonRpcServer} ${Http} ${Logging} ${NodeRpcProxy} ${P2p} ${Rpc} ${Serialization} ${SimpleWallet} ${SYSTEM_SOURCES} ${Transfers} ${Wallet} ${WalletLegacy})

# --------------------------
# Libraries
# --------------------------
add_library(BlockchainExplorer STATIC ${BlockchainExplorer})
target_include_directories(BlockchainExplorer SYSTEM PUBLIC ${JSONCPP_INCLUDE_DIRS} ${Boost_INCLUDE_DIRS})
target_link_libraries(BlockchainExplorer PUBLIC ${JSONCPP_LIBRARIES} ${Boost_LIBRARIES})
add_library(Common STATIC ${Common})
# System target already defined at line 81 - removing duplicate definition

if(NOT TARGET System)
  add_library(System STATIC ${SYSTEM_SOURCES})

  # Fix ucontext compilation issues on macOS
  if (CMAKE_SYSTEM_NAME STREQUAL "Darwin")
      # Define _XOPEN_SOURCE for ucontext functions on macOS
      target_compile_definitions(System PRIVATE _XOPEN_SOURCE=700)
      target_compile_definitions(System PRIVATE __MAC_OS_X_VERSION_MIN_REQUIRED=101200)
      message(STATUS "macOS detected, added ucontext compatibility definitions for System library")
  endif()
endif()


add_library(CryptoNoteCore STATIC ${CryptoNoteCore})
if(MSVC)
    target_compile_options(CryptoNoteCore PRIVATE /W0)
else()
    target_compile_options(CryptoNoteCore PRIVATE -Wno-deprecated-declarations)
endif()
target_link_libraries(CryptoNoteCore PUBLIC
    Crypto
    Common
    P2P
    Serialization
    Logging
    Transfers
    System
    BlockchainExplorer
)
target_include_directories(CryptoNoteCore PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/external
)
target_include_directories(CryptoNoteCore SYSTEM PUBLIC ${Boost_INCLUDE_DIRS})
add_dependencies(CryptoNoteCore version)

# --------------------------
# Apply AES/SSE compile options to Crypto library for slow-hash.c
# --------------------------
# Robust AES-NI configuration that works in CI environments

# Always try to enable AES-NI for GCC/Clang on non-Android x86_64 systems
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND NOT ANDROID)
    if (CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND (CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64" OR CMAKE_OSX_ARCHITECTURES STREQUAL "arm64"))
        # Apple Silicon: enable ARM crypto extensions for hardware AES.
        # Apple M-series CPUs have ARMv8 crypto extensions (AES, PMULL, SHA1, SHA2).
        # We MUST use hardware AES on ARM64, not the NO_AES software fallback —
        # the portable software path in slow-hash.c produces CryptoNight hashes
        # that diverge from the x86_64/ARM hardware paths used by network miners,
        # causing "too weak proof of work" rejections when syncing the mainnet chain.
        # FORCE_USE_HEAP: allocate cn_slow_hash scratchpad on heap instead of stack
        # to avoid stack overflow (2MB buffer vs 512KB default thread stack size).
        target_compile_options(Crypto PRIVATE -march=armv8-a+crypto)
        target_compile_definitions(Crypto PRIVATE FORCE_USE_HEAP)
        message(STATUS "Apple Silicon detected, using ARM hardware AES (armv8-a+crypto) with heap allocation for Crypto library")
    elseif (CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|armv8-a")
        # Linux/Generic ARM64 (e.g. Raspberry Pi): enable ARM crypto extensions.
        target_compile_options(Crypto PRIVATE -march=armv8-a+crypto)
        message(STATUS "ARM64 detected, using ARM hardware AES (armv8-a+crypto) for Crypto library")
    else()
        # Enable AES-NI and SSE instructions for cryptographic operations
        target_compile_options(Crypto PRIVATE -maes -msse2 -msse4.1 -msse4.2)

        # Add preprocessor definitions for AES-NI support
        target_compile_definitions(Crypto PRIVATE __AES__ __SSE2__ __SSE4_1__ __SSE4_2__ HAVE_AES_NI)

        # Special handling for CI environments
        if (DEFINED ENV{CI} OR DEFINED ENV{GITHUB_ACTIONS} OR DEFINED ENV{GITHUB_REF} OR DEFINED ENV{GITHUB_RUN_ID})
            # In CI, add march=native for better performance (works in most CI environments)
            target_compile_options(Crypto PRIVATE -march=native)
            message(STATUS "CI environment detected, AES-NI enabled with march=native for Crypto library")
        else()
            message(STATUS "AES-NI instructions enabled for Crypto library")
        endif()
    endif()
elseif (CMAKE_C_COMPILER_ID MATCHES "MSVC" AND NOT ANDROID)
    # MSVC compiler - enable AVX2 which includes AES-NI support
    target_compile_options(Crypto PRIVATE /arch:AVX2)
    target_compile_definitions(Crypto PRIVATE HAVE_AES_NI)
    message(STATUS "MSVC detected, AES-NI enabled via AVX2 for Crypto library")

else()
    # Fallback for unknown compilers or Android
    target_compile_definitions(Crypto PRIVATE NO_AES)
    if (ANDROID)
        message(STATUS "Android detected, using software AES for Crypto library")
    else()
        message(STATUS "Unknown compiler ${CMAKE_C_COMPILER_ID}, using software AES for Crypto library")
    endif()
endif()

# Platform-specific adjustments handled above
# No additional flags needed for Darwin/Linux

message(STATUS "=== End AES-NI Configuration ===")

add_library(Http STATIC ${Http})
add_library(InProcessNode STATIC ${InProcessNode})
add_library(Logging STATIC ${Logging})
target_include_directories(Logging SYSTEM PUBLIC ${Boost_INCLUDE_DIRS})
target_link_libraries(Logging PUBLIC ${Boost_LIBRARIES})
# ConsoleLogger.cpp calls Common::Console::setTextColor(); declare the dependency
# so libCommon.a is placed AFTER libLogging.a on the link line (static lib order).
target_link_libraries(Logging PUBLIC Common)
add_library(NodeRpcProxy STATIC ${NodeRpcProxy})

# Swap core library: shared by libRpc and the xfg-swapd binary
# Active sources: adaptor-signature atomic swaps (v1)
add_library(SwapDaemonLib STATIC
    SwapDaemon/SwapTypes.cpp
    SwapDaemon/SwapStateMachine.cpp
    SwapDaemon/SwapSecretEncryption.cpp
    SwapDaemon/SwapKeystore.cpp
    SwapDaemon/SwapDatabase.cpp
    SwapDaemon/AdaptorSwap.cpp
    SwapDaemon/SwapDaemon.cpp
    SwapDaemon/SwapTimelock.cpp
    SwapDaemon/SwapEscrowTerms.cpp
    SwapDaemon/SwapTxBuilder.cpp
    SwapDaemon/SwapFunding.cpp
    SwapDaemon/SwapPeerProtocol.cpp
    SwapDaemon/SwapP2P.cpp
    SwapDaemon/FuegoRpcClient.cpp
    SwapDaemon/PriceOracle.cpp
    SwapDaemon/DefiLlamaFeed.cpp
    SwapDaemon/PythFeed.cpp
    SwapDaemon/CoinGeckoFeed.cpp
    SwapDaemon/PriceWorker.cpp
    SwapDaemon/PricePolicy.cpp
    SwapDaemon/AssetCatalog.cpp
    SwapDaemon/OfferManager.cpp
    SwapDaemon/StatusServer.cpp
    SwapDaemon/RpcServer.cpp

    SwapDaemon/ChainRegistry.cpp
    SwapDaemon/Monero/MoneroRpcClient.cpp
    SwapDaemon/Monero/AdaptorSignature.cpp
    SwapDaemon/Monero/MoneroAddress.cpp
    SwapDaemon/Monero/XmrChainClient.cpp
    SwapDaemon/Ethereum/EthRpcClient.cpp
    SwapDaemon/Ethereum/ContractAbi.cpp
    SwapDaemon/Ethereum/EthChainClient.cpp
    SwapDaemon/BitcoinCash/BchRpcClient.cpp
    SwapDaemon/BitcoinCash/HtlcScript.cpp
    SwapDaemon/BitcoinCash/BchChainClient.cpp
    SwapDaemon/Doge/DogeRpcClient.cpp
    SwapDaemon/Doge/DogeHtlcScript.cpp
    SwapDaemon/Doge/DogeChainClient.cpp
    SwapDaemon/Dash/DashRpcClient.cpp
    SwapDaemon/Dash/DashHtlcScript.cpp
    SwapDaemon/Dash/DashChainClient.cpp
    SwapDaemon/Zec/ZecRpcClient.cpp
    SwapDaemon/Zec/ZecHtlcScript.cpp
    SwapDaemon/Zec/ZecChainClient.cpp
    SwapDaemon/Zano/ZanoRpcClient.cpp
    SwapDaemon/Zano/ZanoAddress.cpp
    SwapDaemon/Zano/ZanoChainClient.cpp
    SwapDaemon/Solana/SolRpcClient.cpp
    SwapDaemon/Solana/SolChainClient.cpp
    SwapDaemon/Solana/SolPointClaim.cpp
    SwapDaemon/Crypto/Secp256k1Signer.cpp
    SwapDaemon/Crypto/Secp256k1Ops.cpp
    SwapDaemon/Crypto/CrossCurveDleq.cpp
    SwapDaemon/Crypto/Bip340Adaptor.cpp
    SwapDaemon/Crypto/BchSchnorrAdaptor.cpp
    SwapDaemon/Crypto/ripemd160.cpp
    SwapDaemon/Crypto/RlpEncoder.cpp
    SwapDaemon/Crypto/Bip143Sighash.cpp
    SwapDaemon/Crypto/LegacySighash.cpp
    SwapDaemon/Crypto/Base58Std.cpp
    SwapDaemon/Crypto/Ed25519Verify.cpp
    SwapDaemon/ChainClientConfig.cpp
    SwapDaemon/SwapHashLock.cpp
    SwapDaemon/SwapPtlcLock.cpp
    SwapDaemon/Bitcoin/BtcPtlcScript.cpp
    SwapDaemon/Bitcoin/BtcTaprootPtlc.cpp
    SwapDaemon/Spv/SpvMerkle.cpp
    SwapDaemon/Spv/SpvHeader.cpp
    SwapDaemon/Spv/SpvHeaderStore.cpp
    SwapDaemon/Spv/SpvChainRules.cpp
    SwapDaemon/Spv/ElectrumConnection.cpp
    SwapDaemon/Spv/ElectrumSpvClient.cpp
    SwapDaemon/Bitcoin/BtcHtlcScript.cpp
    SwapDaemon/Bitcoin/BtcChainClient.cpp
    SwapDaemon/Litecoin/LtcHtlcScript.cpp
    SwapDaemon/Litecoin/LtcChainClient.cpp
    SwapDaemon/Komodo/KmdHtlcScript.cpp
    SwapDaemon/Komodo/KmdChainClient.cpp
    SwapDaemon/Bitcoin/BtcRpcClient.cpp
    SwapDaemon/Utxo/UtxoFullNode.cpp
    SwapDaemon/Utxo/UtxoHtlc.cpp
    SwapDaemon/Utxo/UtxoPointLock.cpp
    SwapDaemon/Utxo/UtxoPointLockSwap.cpp
    SwapDaemon/Utxo/UtxoPointLockFullNode.cpp
    SwapDaemon/Utxo/BchPointLock.cpp
    SwapDaemon/Utxo/BchPointLockSwap.cpp
    SwapDaemon/Utxo/UtxoBchPointLockFullNode.cpp
    SwapDaemon/Utxo/UtxoHtlcFullNode.cpp
    SwapDaemon/Utxo/UtxoHtlcSwap.cpp
    SwapDaemon/Utxo/UtxoHtlcSpv.cpp
    SwapDaemon/Litecoin/LtcRpcClient.cpp
    SwapDaemon/Komodo/KmdRpcClient.cpp
    SwapDaemon/Decred/DcrRpcClient.cpp
    SwapDaemon/Decred/DcrChainClient.cpp
    SwapDaemon/Decred/DcrHtlcScript.cpp
    SwapDaemon/Ton/TonRpcClient.cpp
    SwapDaemon/Ton/TonChainClient.cpp
    SwapDaemon/Ton/TonCell.cpp
    SwapDaemon/Sia/SiaRpcClient.cpp
    SwapDaemon/Sia/SiaHtlcScript.cpp
    SwapDaemon/Sia/SiaChainClient.cpp
    SwapDaemon/Spv/Neutrino/NeutrinoSpvClient.cpp
    # Phase 7: Sia renterd storage infrastructure (DIGM upload pipe, not full product flow)
    Storage/Sia/SiaConfig.cpp
    Storage/Sia/SiaStorageClient.cpp
    Storage/Sia/SiaRenterSetup.cpp
)
target_include_directories(SwapDaemonLib PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src/SwapDaemon
    ${CMAKE_SOURCE_DIR}/src/Storage
)
target_link_libraries(SwapDaemonLib PUBLIC Common Crypto Serialization CryptoNoteCore OpenSSL::SSL OpenSSL::Crypto secp256k1)

# CROSS_CURVE_PLAN X1: sigma_fun's secp256k1/ed25519 discrete-log equality
# proof, a Rust static library built by cargo from its committed Cargo.lock.
find_program(CARGO_EXECUTABLE cargo REQUIRED)
set(CROSS_CURVE_DLEQ_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/SwapDaemon/Crypto/cross_curve_dleq)
set(CROSS_CURVE_DLEQ_BUILD_DIR ${CMAKE_BINARY_DIR}/cross_curve_dleq)
if(MSVC)
  set(CROSS_CURVE_DLEQ_LIBRARY ${CROSS_CURVE_DLEQ_BUILD_DIR}/release/fuego_cross_curve_dleq.lib)
else()
  set(CROSS_CURVE_DLEQ_LIBRARY ${CROSS_CURVE_DLEQ_BUILD_DIR}/release/libfuego_cross_curve_dleq.a)
endif()
add_custom_command(
    OUTPUT ${CROSS_CURVE_DLEQ_LIBRARY}
    COMMAND ${CARGO_EXECUTABLE} build --release --locked --lib
            --manifest-path ${CROSS_CURVE_DLEQ_SOURCE_DIR}/Cargo.toml
            --target-dir ${CROSS_CURVE_DLEQ_BUILD_DIR}
    DEPENDS ${CROSS_CURVE_DLEQ_SOURCE_DIR}/Cargo.toml
            ${CROSS_CURVE_DLEQ_SOURCE_DIR}/Cargo.lock
            ${CROSS_CURVE_DLEQ_SOURCE_DIR}/src/lib.rs
    COMMENT "Building the cross-curve proof library with cargo"
    VERBATIM)
add_custom_target(cross_curve_dleq_build DEPENDS ${CROSS_CURVE_DLEQ_LIBRARY})
add_library(cross_curve_dleq STATIC IMPORTED GLOBAL)
set_target_properties(cross_curve_dleq PROPERTIES IMPORTED_LOCATION ${CROSS_CURVE_DLEQ_LIBRARY})
add_dependencies(cross_curve_dleq cross_curve_dleq_build)
add_dependencies(SwapDaemonLib cross_curve_dleq_build)
target_link_libraries(SwapDaemonLib PUBLIC cross_curve_dleq)
if(WIN32)
  target_link_libraries(SwapDaemonLib PUBLIC ws2_32 userenv bcrypt ntdll advapi32 synchronization)
elseif(NOT APPLE)
  target_link_libraries(SwapDaemonLib PUBLIC pthread dl m)
endif()
target_include_directories(SwapDaemonLib SYSTEM PUBLIC ${JSONCPP_INCLUDE_DIRS})

# Full-node UTXO HTLC engine: script layout, signed claim/refund bytes checked
# against independently computed BIP143 digests, spend discovery with reorgs.
add_executable(test_utxo_htlc
    SwapDaemon/tests/test_utxo_htlc.cpp)
target_link_libraries(test_utxo_htlc PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto secp256k1)

# Bob-only SPV swap path for BTC, LTC and BCH (remediation plan 2.5).
add_executable(test_utxo_htlc_spv
    SwapDaemon/tests/test_utxo_htlc_spv.cpp)
target_link_libraries(test_utxo_htlc_spv PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto secp256k1)

# CTR_LOCKED notice and ADAPTOR_EXCHANGE claim key: signed, bounded, round-trip.
add_executable(test_ctr_lock_notice
    SwapDaemon/tests/test_ctr_lock_notice.cpp)
target_link_libraries(test_ctr_lock_notice PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)

# HashedTimelock registry runtime-code pin (remediation R3).
add_executable(test_htlc_registry_pin
    SwapDaemon/tests/test_htlc_registry_pin.cpp)
target_link_libraries(test_htlc_registry_pin PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)
target_compile_definitions(test_htlc_registry_pin PRIVATE
    FUEGO_EVM_ARTIFACT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/SwapDaemon/Ethereum")

# Encrypted keystore for daemon secrets (remediation R7).
add_executable(test_swap_keystore
    SwapDaemon/tests/test_swap_keystore.cpp)
target_link_libraries(test_swap_keystore PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)

# UTXO transport gate against a live regtest node (remediation plan 1.9). Not a
# CTest test: it needs bitcoind/litecoind/BCHN, which CI's regtest job starts.
add_executable(test_utxo_regtest
    SwapDaemon/tests/test_utxo_regtest.cpp)
target_link_libraries(test_utxo_regtest PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)
set_target_properties(test_utxo_regtest PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/src/test_daemons")
target_compile_options(test_utxo_regtest PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)

# SPV per-chain header rules against reference vectors (remediation 2.2).
add_executable(test_spv_chain_rules
    SwapDaemon/tests/test_spv_chain_rules.cpp)
target_link_libraries(test_spv_chain_rules PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)

# Swap security audit regressions (AUDIT 1.2/3.2 adaptor binding, 6.1 timeout floor)
add_executable(test_swap_audit_regressions
    SwapDaemon/tests/test_swap_audit_regressions.cpp)
target_link_libraries(test_swap_audit_regressions PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)

# XFG refund window at the fast block bound; accept-path counterparty window
add_executable(test_swap_timelock_windows
    SwapDaemon/tests/test_swap_timelock_windows.cpp)
target_link_libraries(test_swap_timelock_windows PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)

# Relay order book refuses pairs without an executable chain path
add_executable(test_swap_offer_relay_pairs
    SwapDaemon/tests/test_swap_offer_relay_pairs.cpp)
target_link_libraries(test_swap_offer_relay_pairs PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: adaptor_aggregate ↔ extract_secret roundtrip
add_executable(test_adaptor_roundtrip
    SwapDaemon/tests/test_adaptor_roundtrip.cpp)
target_link_libraries(test_adaptor_roundtrip PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: v11 escrow consensus primitives (C2 claim/refund)
add_executable(test_swap_escrow_claim
    SwapDaemon/tests/test_swap_escrow_claim.cpp)
target_link_libraries(test_swap_escrow_claim PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: v11 XMR share-exchange primitives (C6)
add_executable(test_xmr_share_reveal
    SwapDaemon/tests/test_xmr_share_reveal.cpp)
target_link_libraries(test_xmr_share_reveal PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: PriceOracle ARB/BASE pricing and units
add_executable(test_price_oracle_arb
    SwapDaemon/tests/test_price_oracle_arb.cpp)
target_link_libraries(test_price_oracle_arb PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: DeFiLlama/Pyth feed policy, rate guard, asset catalog
add_executable(test_price_policy
    SwapDaemon/tests/test_price_policy.cpp)
target_link_libraries(test_price_policy PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# Single-source pair catalog, generic EVM metadata, and endpoint parsing.
add_executable(test_swap_pair_catalog
    SwapDaemon/tests/test_swap_pair_catalog.cpp)
target_link_libraries(test_swap_pair_catalog PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: HTLC hashlock derivation (keccak256/sha256 of secret)
add_executable(test_swap_hashlock
    SwapDaemon/tests/test_swap_hashlock.cpp)
target_link_libraries(test_swap_hashlock PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: Solana HTLC PDA account reference
add_executable(test_sol_htlc_address
    SwapDaemon/tests/test_sol_htlc_address.cpp)
target_link_libraries(test_sol_htlc_address PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon MANUAL on-chain e2e (not run in CI; needs a live validator)
add_executable(test_sol_e2e
    SwapDaemon/tests/test_sol_e2e.cpp)
target_link_libraries(test_sol_e2e PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: Monero address encoding + shared spend pub (A+B)
add_executable(test_monero_address
    SwapDaemon/tests/test_monero_address.cpp)
target_link_libraries(test_monero_address PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: XMR shared-key ops (A+B, 2-term full key)
add_executable(test_xmr_keys
    SwapDaemon/tests/test_xmr_keys.cpp)
target_link_libraries(test_xmr_keys PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: XMR verifyLock unlocked-only + sweep sync sequence
add_executable(test_xmr_sweep_sequence
    SwapDaemon/tests/test_xmr_sweep_sequence.cpp)
target_link_libraries(test_xmr_sweep_sequence PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: SPV Merkle proof verification
add_executable(test_spv_merkle
    SwapDaemon/tests/test_spv_merkle.cpp)
target_link_libraries(test_spv_merkle PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: SPV header parsing, PoW, chain store
add_executable(test_spv_headers
    SwapDaemon/tests/test_spv_headers.cpp)
target_link_libraries(test_spv_headers PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: Electrum protocol + SPV client (headers, merkle, spend)
add_executable(test_spv_electrum
    SwapDaemon/tests/test_spv_electrum.cpp)
target_link_libraries(test_spv_electrum PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SPV quorum, reorg, fee and trust policy (remediation plan 2.6).
add_executable(test_spv_quorum
    SwapDaemon/tests/test_spv_quorum.cpp)
target_link_libraries(test_spv_quorum PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: SPV config parsing and wiring
add_executable(test_spv_config_wiring
    SwapDaemon/tests/test_spv_config_wiring.cpp)
target_link_libraries(test_spv_config_wiring PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: RIPEMD-160 reference vectors
add_executable(test_ripemd160
    SwapDaemon/tests/test_ripemd160.cpp
    SwapDaemon/Crypto/ripemd160.cpp)
target_link_libraries(test_ripemd160 PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# Regenerates the Rust SDK's owner-bound commitment cross-check vectors.
# The SDK compares every value byte-for-byte, so this is the guard against the
# two implementations drifting apart on the key that decides who can spend a
# commitment output. See src/tools/ownerbound_vectors.cpp.
# Ungated like the other test_* targets here, so CI's wire-format job can build it
# against the pinned submodule without reconfiguring the whole tree.
add_executable(ownerbound_vectors
    tools/ownerbound_vectors.cpp)
target_link_libraries(ownerbound_vectors PRIVATE
    CryptoNoteCore Crypto Common Serialization)

# SwapDaemon unit test: SwapStateMachine SPV state transitions
add_executable(test_swap_state_machine_spv
    SwapDaemon/tests/test_swap_state_machine_spv.cpp)
target_link_libraries(test_swap_state_machine_spv PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# EVM transport gate against anvil (remediation plan R9); run by CI's
# evm-anvil-gate job, not by ctest.
add_executable(test_evm_anvil_gate
    SwapDaemon/tests/test_evm_anvil_gate.cpp)
target_link_libraries(test_evm_anvil_gate PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)
set_target_properties(test_evm_anvil_gate PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/src/test_daemons")
target_compile_options(test_evm_anvil_gate PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG> $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)

# EVM claims are refused once the lock leaves less than the claim runway.
add_executable(test_evm_claim_deadline
    SwapDaemon/tests/test_evm_claim_deadline.cpp)
target_link_libraries(test_evm_claim_deadline PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# R12a X6: Taproot point lock scripts, sighash and transactions.
add_executable(test_utxo_point_lock
    SwapDaemon/tests/test_utxo_point_lock.cpp)
target_link_libraries(test_utxo_point_lock PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto secp256k1)

# R12a X5: BIP340 adaptor signatures for Taproot point locks.
add_executable(test_bip340_adaptor
    SwapDaemon/tests/test_bip340_adaptor.cpp)
target_link_libraries(test_bip340_adaptor PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto secp256k1)

# R12a X4: SOL point-lock gate against solana-test-validator (run by CI).
add_executable(test_sol_validator_gate
    SwapDaemon/tests/test_sol_validator_gate.cpp)
target_link_libraries(test_sol_validator_gate PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto ${Boost_LIBRARIES})
set_target_properties(test_sol_validator_gate PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/src/test_daemons")

# R12a X4: SOL point claim proof for the xfg_htlc program's claim_ptlc.
add_executable(test_sol_point_claim
    SwapDaemon/tests/test_sol_point_claim.cpp)
target_link_libraries(test_sol_point_claim PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# Bob-side lock verification of the Sol, TON and SIA clients fails closed.
add_executable(test_lock_verifiers_fail_closed
    SwapDaemon/tests/test_lock_verifiers_fail_closed.cpp)
target_link_libraries(test_lock_verifiers_fail_closed PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# R12a X7: BCH P2SH point lock script, spends and state.
add_executable(test_bch_point_lock
    SwapDaemon/tests/test_bch_point_lock.cpp)
target_link_libraries(test_bch_point_lock PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto secp256k1)

# R12a X7: BCH Schnorr adaptor signatures for BCH point locks.
add_executable(test_bch_schnorr_adaptor
    SwapDaemon/tests/test_bch_schnorr_adaptor.cpp)
target_link_libraries(test_bch_schnorr_adaptor PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto secp256k1)

# R12a: cross-curve DLEQ (ed25519 <-> secp256k1) for point locks.
add_executable(test_cross_dleq
    SwapDaemon/tests/test_cross_dleq.cpp)
target_link_libraries(test_cross_dleq PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# Reference only: the in-house proof X1 first shipped. Nothing in SwapDaemonLib uses it.
add_executable(test_cross_dleq_inhouse
    SwapDaemon/tests/test_cross_dleq_inhouse.cpp)
target_link_libraries(test_cross_dleq_inhouse PRIVATE
    Crypto Common OpenSSL::SSL OpenSSL::Crypto)

# F32: AFK fill results are signed by the offer's maker and carry the claim key.
add_executable(test_afk_fill_result
    SwapDaemon/tests/test_afk_fill_result.cpp)
target_link_libraries(test_afk_fill_result PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: BCH HTLC helpers (parseClaimPreimage, redeemScriptToP2sh)
add_executable(test_bch_htlc
    SwapDaemon/BitcoinCash/tests/test_bch_htlc.cpp)
target_link_libraries(test_bch_htlc PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: BCH chain client SPV mode
add_executable(test_bch_chain_client
    SwapDaemon/BitcoinCash/tests/test_bch_chain_client.cpp)
target_link_libraries(test_bch_chain_client PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: BTC HTLC (P2WSH) + chain client
add_executable(test_btc_htlc
    SwapDaemon/Bitcoin/tests/test_btc_htlc.cpp)
target_link_libraries(test_btc_htlc PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: LTC HTLC (P2WSH) + chain client
add_executable(test_ltc_htlc
    SwapDaemon/Litecoin/tests/test_ltc_htlc.cpp)
target_link_libraries(test_ltc_htlc PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: KMD HTLC (P2SH) + chain client
add_executable(test_kmd_htlc
    SwapDaemon/Komodo/tests/test_kmd_htlc.cpp)
target_link_libraries(test_kmd_htlc PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: Neutrino SPV (BIP-157-158 compact block filters)
add_executable(test_neutrino
    SwapDaemon/Spv/Neutrino/tests/test_neutrino.cpp)
target_link_libraries(test_neutrino PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: BSC chain client (EVM clone)
add_executable(test_bsc_chain_client
    SwapDaemon/BSC/tests/test_bsc_chain_client.cpp)
target_link_libraries(test_bsc_chain_client PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: Polygon chain client (EVM clone)
add_executable(test_polygon_chain_client
    SwapDaemon/Polygon/tests/test_polygon_chain_client.cpp)
target_link_libraries(test_polygon_chain_client PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: DCR chain client
add_executable(test_dcr_chain_client
    SwapDaemon/Decred/tests/test_dcr_chain_client.cpp)
target_link_libraries(test_dcr_chain_client PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# Production gate checklist (timelock, offer sig, soft-order, secret crash-restart)
add_executable(test_production_gates
    SwapDaemon/tests/test_production_gates.cpp)
target_link_libraries(test_production_gates PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# ETH protocol offline (hashlock, contractId packing, ABI, RLP 0xc0)
add_executable(test_eth_protocol
    SwapDaemon/tests/test_eth_protocol.cpp)
target_link_libraries(test_eth_protocol PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# Collaborative ring: Alice+Bob produce sig that check_ring_signature accepts
add_executable(test_ring_collab
    SwapDaemon/tests/test_ring_collab.cpp)
target_link_libraries(test_ring_collab PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)

# BCH Alice-locks secret reveal offline (H(t)=SHA256, claim parse recovers t)
add_executable(test_bch_secret_reveal
    SwapDaemon/tests/test_bch_secret_reveal.cpp)
target_link_libraries(test_bch_secret_reveal PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# XFG spend path state machine (SECRET_REVEALED / SPV → XFG_SPENT)
add_executable(test_xfg_spend_states
    SwapDaemon/tests/test_xfg_spend_states.cpp)
target_link_libraries(test_xfg_spend_states PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# Dual-party protocol: keys + adaptor extract + collab ring spend (offline)
add_executable(test_xfg_dual_protocol
    SwapDaemon/tests/test_xfg_dual_protocol.cpp)
target_link_libraries(test_xfg_dual_protocol PRIVATE
    SwapDaemonLib Common Crypto CryptoNoteCore Serialization OpenSSL::SSL OpenSSL::Crypto)

# Pre-sig round wiring: ESCROW_FUNDED codec, Musig2 persistence, session determinism
add_executable(test_presig_round
    SwapDaemon/tests/test_presig_round.cpp)
target_link_libraries(test_presig_round PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon MANUAL live XMR e2e (not CI; needs a funded testnet monerod+wallet)
add_executable(test_xmr_live_e2e
    SwapDaemon/tests/test_xmr_live_e2e.cpp)
target_link_libraries(test_xmr_live_e2e PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# XMR claim/refund adaptor tests (spend-key combine behaviour)
# Note: Path is relative from src/ directory
add_executable(XmrClaimAdaptorTests
    ../tests/SwapDaemon/XmrClaimAdaptorTests.cpp)
target_link_libraries(XmrClaimAdaptorTests PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# Call-auction matcher unit tests (v11 orderbook)
add_executable(test_orderbook_auction
    ../tests/CoreTests/OrderbookAuctionTest.cpp)
target_link_libraries(test_orderbook_auction PRIVATE
    CryptoNoteCore Common Crypto OpenSSL::SSL OpenSSL::Crypto)
target_include_directories(test_orderbook_auction PRIVATE
    ${CMAKE_SOURCE_DIR}/src)

# Treasury/core consensus unit tests (F0-F3 invariants)
add_executable(core_tests
    ../tests/CoreTests/TreasuryCoreTests.cpp)
target_link_libraries(core_tests PRIVATE
    SwapDaemonLib CryptoNoteCore Common Crypto OpenSSL::SSL OpenSSL::Crypto)
target_include_directories(core_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(core_tests PRIVATE FUEGO_REPO_DIR="${CMAKE_SOURCE_DIR}")

# /addswapfee retired: an authenticated call leaves consensus state alone
add_executable(add_swap_fee_retired_tests
    ../tests/UnitTests/AddSwapFeeRetiredTest.cpp)
target_link_libraries(add_swap_fee_retired_tests PRIVATE
    CryptoNoteCore P2P Rpc CryptoNoteCore Crypto Common Logging System Http InProcessNode
    upnpc-static BlockchainExplorer FuegoI2P ${Boost_LIBRARIES} Serialization ${JSONCPP_LIBRARIES})
target_include_directories(add_swap_fee_retired_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src)
if (${CMAKE_SYSTEM_NAME} STREQUAL "Linux" OR APPLE)
  target_link_libraries(add_swap_fee_retired_tests PRIVATE -lresolv)
endif ()

# Orderbook unit tests (Phase 1: matching engine + data structures)
add_executable(test_orderbook
    ../tests/CoreTests/OrderbookTest.cpp)
target_link_libraries(test_orderbook PRIVATE
    CryptoNoteCore Common Crypto OpenSSL::SSL OpenSSL::Crypto)
target_include_directories(test_orderbook PRIVATE
    ${CMAKE_SOURCE_DIR}/src)

# Orderbook Phase 3 tests (HEARTH band + rebalance + market orders)
add_executable(test_orderbook_phase3
    ../tests/CoreTests/Phase3_OrderbookTest.cpp)
target_link_libraries(test_orderbook_phase3 PRIVATE
    CryptoNoteCore Common Crypto OpenSSL::SSL OpenSSL::Crypto)
target_include_directories(test_orderbook_phase3 PRIVATE
    ${CMAKE_SOURCE_DIR}/src)

# Orderbook Phase 5 adversarial tests
add_executable(test_orderbook_phase5
    ../tests/CoreTests/Phase5_AdversarialTests.cpp)
target_link_libraries(test_orderbook_phase5 PRIVATE
    CryptoNoteCore Common Crypto OpenSSL::SSL OpenSSL::Crypto)
target_include_directories(test_orderbook_phase5 PRIVATE
    ${CMAKE_SOURCE_DIR}/src)

# Hearth AMM reserve math + LP share accounting (apply/undo round-trip)
add_executable(test_hearth_amm
    ../tests/CoreTests/HearthAmmTests.cpp)
target_link_libraries(test_hearth_amm PRIVATE
    CryptoNoteCore Common Crypto OpenSSL::SSL OpenSSL::Crypto)
target_include_directories(test_hearth_amm PRIVATE
    ${CMAKE_SOURCE_DIR}/src)

# P2P orderbook data structures + matching tests (Phase 7)
add_executable(test_p2p_orderbook
    ../tests/CoreTests/SwapOrderbookTests.cpp)
target_link_libraries(test_p2p_orderbook PRIVATE
    CryptoNoteCore Common Crypto OpenSSL::SSL OpenSSL::Crypto)
target_include_directories(test_p2p_orderbook PRIVATE
    ${CMAKE_SOURCE_DIR}/src)

add_library(Rpc STATIC ${RPC_SOURCES})
target_include_directories(Rpc PRIVATE ${CMAKE_SOURCE_DIR}/external/httplib)
target_link_libraries(Rpc PUBLIC SwapDaemonLib)
add_library(P2P STATIC ${CryptoNoteProtocol} ${P2p} ${Net})
# Check if target exists to prevent duplicate definition
if(NOT TARGET CryptoNoteCore)
  add_library(CryptoNoteCore STATIC ${CryptoNoteCore})
endif()

# Link jsoncpp to CryptoNoteCore that includes JSON headers
target_include_directories(CryptoNoteCore SYSTEM PUBLIC ${JSONCPP_INCLUDE_DIRS})
target_link_libraries(CryptoNoteCore PUBLIC ${JSONCPP_LIBRARIES})

if(TARGET upnpc-static)
    add_dependencies(P2P upnpc-static)
    target_link_libraries(P2P PUBLIC upnpc-static)
    target_include_directories(P2P PUBLIC
        ${CMAKE_SOURCE_DIR}/external
        ${CMAKE_BINARY_DIR}/external/miniupnpc
    )
else()
    message(FATAL_ERROR "upnpc-static target not found. MiniUPnPc static library is required for UPnP support.")
endif()
add_library(Serialization STATIC ${Serialization})
target_link_libraries(Serialization PUBLIC Common)
# Link jsoncpp for any potential JSON serialization
target_link_libraries(Serialization PUBLIC ${JSONCPP_LIBRARIES})

# Fix ucontext compilation issues on macOS
if (CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    # Define _XOPEN_SOURCE for ucontext functions on macOS
    target_compile_definitions(System PRIVATE _XOPEN_SOURCE=700)
    target_compile_definitions(System PRIVATE __MAC_OS_X_VERSION_MIN_REQUIRED=101200)
    message(STATUS "macOS detected, added ucontext compatibility definitions for System library")
endif()
add_library(Transfers STATIC ${Transfers})
add_library(Wallet STATIC ${Wallet} ${WalletLegacy})
add_library(PaymentGate STATIC ${PaymentGate})
add_library(JsonRpcServer STATIC ${JsonRpcServer})
# Link jsoncpp for JSON-RPC server functionality
target_include_directories(JsonRpcServer SYSTEM PUBLIC ${JSONCPP_INCLUDE_DIRS})
target_link_libraries(JsonRpcServer PUBLIC ${JSONCPP_LIBRARIES})
add_library(SimpleWalletLib STATIC ${SimpleWallet})
target_link_libraries(SimpleWalletLib PUBLIC
    Wallet
    NodeRpcProxy
    Transfers
    Rpc
    Http
    CryptoNoteCore
    System
    Logging
    Common
    Crypto
    ${Boost_LIBRARIES}
    Serialization
    ${JSONCPP_LIBRARIES}
)

add_executable(Daemon ${Daemon})
add_executable(TestnetDaemon Daemon/DaemonCommandsHandler.cpp Daemon/DaemonCommandsHandler.h TestnetDaemon/TestnetDaemon.cpp)
# SimpleWallet executable uses library + adds back main.cpp
add_executable(SimpleWallet ${SimpleWallet} SimpleWallet/main.cpp)
add_executable(PaymentGateService ${PaymentGateService})
add_executable(Optimizer ${OPTIMIZER_SOURCES})

# Swap Daemon executable (xfg-swapd) — active v1 atomic swap sources only
add_executable(SwapDaemon
    SwapDaemon/main.cpp
    SwapDaemon/AdaptorSwap.cpp
    SwapDaemon/FuegoRpcClient.cpp
    SwapDaemon/PriceOracle.cpp
    SwapDaemon/DefiLlamaFeed.cpp
    SwapDaemon/PythFeed.cpp
    SwapDaemon/CoinGeckoFeed.cpp
    SwapDaemon/PriceWorker.cpp
    SwapDaemon/PricePolicy.cpp
    SwapDaemon/AssetCatalog.cpp
    SwapDaemon/OfferManager.cpp
    SwapDaemon/SwapDaemon.cpp
    SwapDaemon/SwapP2P.cpp
    SwapDaemon/SwapSecretEncryption.cpp
    SwapDaemon/SwapKeystore.cpp
    SwapDaemon/StatusServer.cpp
    SwapDaemon/RpcServer.cpp
    SwapDaemon/ChainRegistry.cpp
    SwapDaemon/Monero/MoneroRpcClient.cpp
    SwapDaemon/Monero/AdaptorSignature.cpp
    SwapDaemon/Monero/MoneroAddress.cpp
    SwapDaemon/Monero/XmrChainClient.cpp
    SwapDaemon/Ethereum/EthRpcClient.cpp
    SwapDaemon/Ethereum/ContractAbi.cpp
    SwapDaemon/Ethereum/EthChainClient.cpp
    SwapDaemon/BitcoinCash/BchRpcClient.cpp
    SwapDaemon/BitcoinCash/HtlcScript.cpp
    SwapDaemon/BitcoinCash/BchChainClient.cpp
    SwapDaemon/Doge/DogeRpcClient.cpp
    SwapDaemon/Doge/DogeHtlcScript.cpp
    SwapDaemon/Doge/DogeChainClient.cpp
    SwapDaemon/Dash/DashRpcClient.cpp
    SwapDaemon/Dash/DashHtlcScript.cpp
    SwapDaemon/Dash/DashChainClient.cpp
    SwapDaemon/Zec/ZecRpcClient.cpp
    SwapDaemon/Zec/ZecHtlcScript.cpp
    SwapDaemon/Zec/ZecChainClient.cpp
    SwapDaemon/Zano/ZanoRpcClient.cpp
    SwapDaemon/Zano/ZanoAddress.cpp
    SwapDaemon/Zano/ZanoChainClient.cpp
    SwapDaemon/Solana/SolRpcClient.cpp
    SwapDaemon/Solana/SolChainClient.cpp
    SwapDaemon/Crypto/Secp256k1Signer.cpp
    SwapDaemon/Crypto/ripemd160.cpp
    SwapDaemon/Crypto/RlpEncoder.cpp
    SwapDaemon/Crypto/Bip143Sighash.cpp
    SwapDaemon/Crypto/LegacySighash.cpp
    SwapDaemon/Crypto/Base58Std.cpp
    SwapDaemon/Crypto/Ed25519Verify.cpp
    SwapDaemon/ChainClientConfig.cpp
    SwapDaemon/SwapHashLock.cpp
    SwapDaemon/SwapPtlcLock.cpp
    SwapDaemon/Bitcoin/BtcPtlcScript.cpp
    SwapDaemon/Bitcoin/BtcTaprootPtlc.cpp
    SwapDaemon/Spv/SpvMerkle.cpp
    SwapDaemon/Spv/SpvHeader.cpp
    SwapDaemon/Spv/SpvHeaderStore.cpp
    SwapDaemon/Spv/SpvChainRules.cpp
    SwapDaemon/Spv/ElectrumConnection.cpp
    SwapDaemon/Spv/ElectrumSpvClient.cpp
    SwapDaemon/Bitcoin/BtcHtlcScript.cpp
    SwapDaemon/Bitcoin/BtcChainClient.cpp
    SwapDaemon/Litecoin/LtcHtlcScript.cpp
    SwapDaemon/Litecoin/LtcChainClient.cpp
    SwapDaemon/Komodo/KmdHtlcScript.cpp
    SwapDaemon/Komodo/KmdChainClient.cpp
    SwapDaemon/Bitcoin/BtcRpcClient.cpp
    SwapDaemon/Utxo/UtxoFullNode.cpp
    SwapDaemon/Utxo/UtxoHtlc.cpp
    SwapDaemon/Utxo/UtxoHtlcFullNode.cpp
    SwapDaemon/Utxo/UtxoHtlcSwap.cpp
    SwapDaemon/Utxo/UtxoHtlcSpv.cpp
    SwapDaemon/Litecoin/LtcRpcClient.cpp
    SwapDaemon/Komodo/KmdRpcClient.cpp
    SwapDaemon/Decred/DcrRpcClient.cpp
    SwapDaemon/Decred/DcrChainClient.cpp
    SwapDaemon/Decred/DcrHtlcScript.cpp
    SwapDaemon/Ton/TonRpcClient.cpp
    SwapDaemon/Ton/TonChainClient.cpp
    SwapDaemon/Ton/TonCell.cpp
    SwapDaemon/Sia/SiaRpcClient.cpp
    SwapDaemon/Sia/SiaHtlcScript.cpp
    SwapDaemon/Sia/SiaChainClient.cpp
    SwapDaemon/Spv/Neutrino/NeutrinoSpvClient.cpp
    Storage/Sia/SiaConfig.cpp
    Storage/Sia/SiaStorageClient.cpp
    Storage/Sia/SiaRenterSetup.cpp
)

# Add TestnetWallet executable (extends simple_wallet with testnet-specific commands)
add_executable(testnet-wallet-cli
    TestnetWallet/main.cpp
    TestnetWallet/TestnetWallet.cpp
    SimpleWallet/PasswordContainer.cpp
    SimpleWallet/ClientHelper.cpp
    SimpleWallet/TransferCmd.cpp
)

# Set proper linker flags to find FuegoTor library (only if enabled)
if(ENABLE_FUEGOTOR)
  # Add link directory to ensure FuegoTor and FuegoI2P can be found for all relevant targets
  set(FUEGOTOR_LIB_PATH ${CMAKE_CURRENT_BINARY_DIR}/src/FuegoTor)
  set(FUEGOI2P_LIB_PATH ${CMAKE_CURRENT_BINARY_DIR}/src/FuegoI2P)
  target_link_directories(PaymentGateService PRIVATE ${FUEGOTOR_LIB_PATH} ${FUEGOI2P_LIB_PATH})
  target_link_directories(SimpleWallet PRIVATE ${FUEGOTOR_LIB_PATH} ${FUEGOI2P_LIB_PATH})
  target_link_directories(Daemon PRIVATE ${FUEGOTOR_LIB_PATH} ${FUEGOI2P_LIB_PATH})
  target_link_directories(TestnetDaemon PRIVATE ${FUEGOTOR_LIB_PATH} ${FUEGOI2P_LIB_PATH})
  target_link_directories(testnet-wallet-cli PRIVATE ${FUEGOTOR_LIB_PATH} ${FUEGOI2P_LIB_PATH})
  target_link_directories(SwapDaemon PRIVATE ${FUEGOTOR_LIB_PATH} ${FUEGOI2P_LIB_PATH})
endif()

target_link_libraries(testnet-wallet-cli PRIVATE
    Wallet
    NodeRpcProxy
    Transfers
    Rpc
    Http
    CryptoNoteCore
    Crypto
    P2P
    System
    Logging
    Common
    upnpc-static
    BlockchainExplorer
    SimpleWalletLib
    ${Boost_LIBRARIES}
    Serialization
    ${JSONCPP_LIBRARIES}
)

# SwapDaemon unit test: Pyth on-chain getPriceUnsafe decoder (recorded payloads)
add_executable(test_pyth_feed
    SwapDaemon/tests/test_pyth_feed.cpp)
target_link_libraries(test_pyth_feed PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: CoinGecko /simple/price parser (canned bodies)
add_executable(test_coingecko_feed
    SwapDaemon/tests/test_coingecko_feed.cpp)
target_link_libraries(test_coingecko_feed PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: bounded poll worker (stub feeds, no network)
add_executable(test_price_worker
    SwapDaemon/tests/test_price_worker.cpp)
target_link_libraries(test_price_worker PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon test: price status snapshot (parses the JSON, hits the live feeds)
add_executable(test_price_status
    SwapDaemon/tests/test_price_status.cpp)
target_link_libraries(test_price_status PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon test: escrow funding gate (fail-closed balance parsing and arithmetic)
add_executable(test_funding_gates
    SwapDaemon/tests/test_funding_gates.cpp)
target_link_libraries(test_funding_gates PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon test: every RPC name FuegoRpcClient sends exists in the server tables
add_executable(test_rpc_method_names
    SwapDaemon/tests/test_rpc_method_names.cpp)
target_compile_definitions(test_rpc_method_names PRIVATE FUEGO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_rpc_method_names PRIVATE Common)

# SwapDaemon test: escrow funding input selection and spendability rules
add_executable(test_swap_funding
    SwapDaemon/tests/test_swap_funding.cpp)
target_compile_definitions(test_swap_funding PRIVATE FUEGO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_swap_funding PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon test: Alice checks the on-chain escrow terms before she locks
add_executable(test_swap_escrow_terms
    SwapDaemon/tests/test_swap_escrow_terms.cpp)
target_compile_definitions(test_swap_escrow_terms PRIVATE FUEGO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(test_swap_escrow_terms PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon test: minimum swap amount enforced at every daemon entry point
add_executable(test_swap_min_amount
    SwapDaemon/tests/test_swap_min_amount.cpp)
target_link_libraries(test_swap_min_amount PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

add_executable(test_swap_amount_dust
    SwapDaemon/tests/test_swap_amount_dust.cpp)
target_link_libraries(test_swap_amount_dust PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# swapSideFee is bit-identical to the 128-bit reference on edge and random amounts
add_executable(test_swap_side_fee
    SwapDaemon/tests/test_swap_side_fee.cpp)
target_link_libraries(test_swap_side_fee PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# get_epoch_history window selection (1-based epoch numbers, newest closed epoch first)
add_executable(test_epoch_history_window
    SwapDaemon/tests/test_epoch_history_window.cpp)

# Wallet console prompts end at end of input
add_executable(test_console_prompts
    SwapDaemon/tests/test_console_prompts.cpp)

# SwapDaemon test: FuegoRpcClient HTTP reply limits and token scoping against scripted servers
add_executable(test_http_post
    SwapDaemon/tests/test_http_post.cpp)
target_link_libraries(test_http_post PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# Live driver for scripts/testnet-escrow-funding.sh (needs a running node and wallet RPC)
add_executable(fund_escrow_live
    SwapDaemon/tests/fund_escrow_live.cpp)
target_link_libraries(fund_escrow_live PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: DeFiLlama /prices/current parser (canned bodies)
add_executable(test_defillama_feed
    SwapDaemon/tests/test_defillama_feed.cpp)
target_link_libraries(test_defillama_feed PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

# SwapDaemon unit test: PriceOracle regressions (seed asset, divisor, TWAP, band)
add_executable(test_price_oracle_defects
    SwapDaemon/tests/test_price_oracle_defects.cpp)
target_link_libraries(test_price_oracle_defects PRIVATE
    SwapDaemonLib Common Crypto OpenSSL::SSL OpenSSL::Crypto)

set_target_properties(testnet-wallet-cli PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/src")

if (MSVC)
  target_link_libraries(System PRIVATE ws2_32)
endif ()

target_link_libraries(Daemon PRIVATE
    CryptoNoteCore
    P2P
    Rpc
    CryptoNoteCore
    Crypto
    Common
    Logging
    System
    Http
    InProcessNode
    upnpc-static
    BlockchainExplorer
    FuegoI2P
    ${Boost_LIBRARIES}
    Serialization
    ${JSONCPP_LIBRARIES}
)

target_link_libraries(TestnetDaemon PRIVATE
    CryptoNoteCore
    P2P
    Rpc
    CryptoNoteCore
    Crypto
    Common
    Logging
    System
    Http
    upnpc-static
    BlockchainExplorer
    ${Boost_LIBRARIES}
    Serialization
    ${JSONCPP_LIBRARIES}
)

target_link_libraries(SimpleWallet PRIVATE
    Wallet
    NodeRpcProxy
    Transfers
    Rpc
    Http
    CryptoNoteCore
    System
    Logging
    Common
    Crypto
    ${Boost_LIBRARIES}
    Serialization
    ${JSONCPP_LIBRARIES}
)

target_link_libraries(PaymentGateService PRIVATE
    PaymentGate
    JsonRpcServer
    Wallet
    NodeRpcProxy
    Transfers
    CryptoNoteCore
    Crypto
    P2P
    Rpc
    CryptoNoteCore
    Common
    Logging
    Http
    System
    InProcessNode
    upnpc-static
    BlockchainExplorer
    SwapDaemonLib
    OpenSSL::SSL
    OpenSSL::Crypto
    secp256k1
    ${Boost_LIBRARIES}
    Serialization
  )

target_link_libraries(Optimizer PRIVATE
    PaymentGate
    Rpc
    Http
    CryptoNoteCore
    Logging
    Common
    Crypto
    System
    ${Boost_LIBRARIES}
    Serialization
    ${JSONCPP_LIBRARIES}
)

find_package(OpenSSL REQUIRED)
target_link_libraries(Wallet PUBLIC OpenSSL::SSL OpenSSL::Crypto)
target_link_libraries(Http PUBLIC OpenSSL::SSL OpenSSL::Crypto)
target_link_libraries(SwapDaemon PRIVATE
    SwapDaemonLib
    CryptoNoteCore
    Crypto Common Logging Crypto Common
    ${Boost_LIBRARIES}
    OpenSSL::SSL
    OpenSSL::Crypto
    secp256k1
    ${JSONCPP_LIBRARIES}
)
target_include_directories(SwapDaemon PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)

target_link_libraries(SimpleWallet PRIVATE
    SimpleWalletLib
)

# Suppress deprecation warnings for Rpc target
if(APPLE)
  target_compile_options(Rpc PRIVATE -Wno-deprecated-declarations -Wno-deprecated -Wno-deprecated-builtins -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Wno-deprecated-copy -Wno-deprecated-copy-dtor -Wno-system-headers -w)
  target_include_directories(Rpc SYSTEM PRIVATE /opt/homebrew/include)
  target_include_directories(Rpc SYSTEM PRIVATE /usr/local/include)
  target_include_directories(Rpc SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/external/parallel_hashmap)

  # Ensure proper C++ standard library linking
  target_link_libraries(Rpc PRIVATE -stdlib=libc++)
endif()

# Ensure all targets use proper C++ standard library on macOS
if(APPLE)
  target_link_libraries(BlockchainExplorer PRIVATE -stdlib=libc++)
  target_link_libraries(Common PRIVATE -stdlib=libc++)
  target_link_libraries(Crypto PRIVATE -stdlib=libc++)
  target_link_libraries(CryptoNoteCore PRIVATE -stdlib=libc++)
  target_link_libraries(Http PRIVATE -stdlib=libc++)
  target_link_libraries(InProcessNode PRIVATE -stdlib=libc++)
  target_link_libraries(Logging PRIVATE -stdlib=libc++)
  target_link_libraries(NodeRpcProxy PRIVATE -stdlib=libc++)
  target_link_libraries(Rpc PRIVATE -stdlib=libc++)
  target_link_libraries(SwapDaemonLib PRIVATE -stdlib=libc++)
  target_link_libraries(P2P PRIVATE -stdlib=libc++)
  target_link_libraries(Serialization PRIVATE -stdlib=libc++)
  target_link_libraries(System PRIVATE -stdlib=libc++)
  target_link_libraries(Transfers PRIVATE -stdlib=libc++)
  target_link_libraries(Wallet PRIVATE -stdlib=libc++)
  target_link_libraries(PaymentGate PRIVATE -stdlib=libc++)
  target_link_libraries(JsonRpcServer PRIVATE -stdlib=libc++)
  target_link_libraries(SimpleWalletLib PRIVATE -stdlib=libc++)
  target_link_libraries(SwapDaemon PRIVATE -stdlib=libc++)
endif()

# --------------------------
# ICU linking is handled in root CMakeLists.txt
# --------------------------

# --------------------------
# Additional Linux linking
# --------------------------
if (${CMAKE_SYSTEM_NAME} STREQUAL "Linux" OR APPLE AND NOT ANDROID)
  target_link_libraries(SimpleWallet PRIVATE -lresolv)
  target_link_libraries(testnet-wallet-cli PRIVATE -lresolv)
  target_link_libraries(Daemon PRIVATE -lresolv)
  target_link_libraries(TestnetDaemon PRIVATE -lresolv)
  target_link_libraries(PaymentGateService PRIVATE -lresolv)
  target_link_libraries(Optimizer PRIVATE -lresolv)
  target_link_libraries(SwapDaemon PRIVATE -lresolv)
  target_link_libraries(test_swap_state_machine_spv PRIVATE -lresolv)
  target_link_libraries(test_afk_fill_result PRIVATE -lresolv)
  target_link_libraries(test_swap_offer_relay_pairs PRIVATE -lresolv)
  # core_tests builds a real Blockchain (rebuildCache regression), which links
  # the DNS checkpoint lookup.
  target_link_libraries(core_tests PRIVATE -lresolv)
  # public_audit_tests does the same for its source-to-field mapping assertions.
  if (TARGET public_audit_tests)
    target_link_libraries(public_audit_tests PRIVATE -lresolv)
  endif ()
endif ()

# --------------------------
# Dependencies
# --------------------------
add_dependencies(Rpc version)
add_dependencies(Daemon version)
add_dependencies(TestnetDaemon version)
add_dependencies(SimpleWallet version)
add_dependencies(testnet-wallet-cli version)
add_dependencies(PaymentGateService version)
add_dependencies(Optimizer version)
add_dependencies(P2P version)

# --------------------------
# Output names
# --------------------------
set_property(TARGET SimpleWallet PROPERTY OUTPUT_NAME "fire_wallet")
set_property(TARGET testnet-wallet-cli PROPERTY OUTPUT_NAME "test_wallet")
set_property(TARGET PaymentGateService PROPERTY OUTPUT_NAME "unified")
set_property(TARGET Daemon PROPERTY OUTPUT_NAME "fuegod")

# F1: walks a node's chain and reports subaddress extras the current rules
# refuse, every 0x06 / 0x09 field and every commitment output.
add_library(ChainScanFindings STATIC ChainScan/ChainScanFindings.cpp ChainScan/ChainScanner.cpp)
target_link_libraries(ChainScanFindings PUBLIC CryptoNoteCore Serialization Common Crypto)
add_executable(ChainScan ChainScan/main.cpp)
target_link_libraries(ChainScan PRIVATE
    ChainScanFindings
    Rpc
    Http
    CryptoNoteCore
    Serialization
    Common
    Crypto
    Logging
    System
    ${Boost_LIBRARIES}
    OpenSSL::SSL
    OpenSSL::Crypto)
set_property(TARGET ChainScan PROPERTY OUTPUT_NAME "fuego-chainscan")
set_property(TARGET TestnetDaemon PROPERTY OUTPUT_NAME "testnetd")
set_property(TARGET Optimizer PROPERTY OUTPUT_NAME "optimizer")
set_property(TARGET SwapDaemon PROPERTY OUTPUT_NAME "xfg-swapd")

# --------------------------
# Test daemons → build/test_daemons/ (kept out of production src/)
# --------------------------
set(_TEST_DAEMON_TARGETS
    test_swap_pair_catalog
    test_utxo_htlc
    test_utxo_htlc_spv
    test_ctr_lock_notice
    test_htlc_registry_pin
    test_swap_keystore
    test_spv_chain_rules
    test_adaptor_roundtrip
    test_price_oracle_arb
    test_price_policy
    test_price_oracle_defects
    test_defillama_feed
    test_coingecko_feed
    test_price_worker
    test_price_status
    test_funding_gates
    test_rpc_method_names
    test_swap_funding
    test_swap_min_amount
    test_swap_amount_dust
    test_swap_side_fee
    test_epoch_history_window
    test_console_prompts
    test_swap_escrow_terms
    test_http_post
    fund_escrow_live
    test_pyth_feed
    test_swap_hashlock
    test_sol_htlc_address
    test_sol_e2e
    test_monero_address
    test_xmr_keys
    test_xmr_sweep_sequence
    test_spv_merkle
    test_spv_headers
    test_spv_electrum
    test_spv_quorum
    test_spv_config_wiring
    test_swap_state_machine_spv
    test_afk_fill_result
    test_evm_claim_deadline
    test_cross_dleq
    test_cross_dleq_inhouse
    test_bip340_adaptor
    test_bch_schnorr_adaptor
    test_bch_point_lock
    test_sol_point_claim
    test_lock_verifiers_fail_closed
    test_utxo_point_lock
    test_bch_htlc
    test_bch_chain_client
    test_btc_htlc
    test_ltc_htlc
    test_kmd_htlc
    test_neutrino
    test_bsc_chain_client
    test_polygon_chain_client
    test_dcr_chain_client
    test_production_gates
    test_eth_protocol
    test_ring_collab
    test_bch_secret_reveal
    test_xfg_spend_states
    test_xfg_dual_protocol
    test_presig_round
    test_xmr_live_e2e
    XmrClaimAdaptorTests
    test_orderbook
    test_orderbook_auction
    core_tests
    test_orderbook_phase3
    test_orderbook_phase5
    test_p2p_orderbook
)
foreach(_tgt IN LISTS _TEST_DAEMON_TARGETS)
  set_target_properties(${_tgt} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/src/test_daemons")
  # Release adds -DNDEBUG, which would compile every assert() in these tests
  # away and let them pass without checking anything.
  target_compile_options(${_tgt} PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
endforeach()

# Register these with ctest. The loop above only redirected the binaries; without
# add_test() the whole test_daemons suite was built and runnable by hand but invisible
# to ctest and therefore to CI. Guarded on TARGET + EXECUTABLE because the list also
# carries helper targets that produce no runnable test. Targets that need live
# chains or operator credentials carry the "manual" label; CI runs `ctest -LE manual`.
set(_MANUAL_TEST_DAEMON_TARGETS
    test_price_status
    test_sol_e2e
    test_xmr_live_e2e
    fund_escrow_live
)
foreach(_tgt IN LISTS _TEST_DAEMON_TARGETS)
  if(TARGET ${_tgt})
    get_target_property(_tgt_type ${_tgt} TYPE)
    if(_tgt_type STREQUAL "EXECUTABLE")
      add_test(NAME ${_tgt} COMMAND ${_tgt})
      if(_tgt IN_LIST _MANUAL_TEST_DAEMON_TARGETS)
        set_tests_properties(${_tgt} PROPERTIES LABELS manual)
      endif()
    endif()
  endif()
endforeach()
include(GNUInstallDirs)

install(TARGETS Daemon RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS SimpleWallet RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS PaymentGateService RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS TestnetDaemon RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS testnet-wallet-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS Optimizer RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS SwapDaemon RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS FuegoI2P RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
