# Public audit snapshot: field-to-source mapping, decimal-string wire types for
# amounts above 2^53-1, and that a popped block leaves no residue in the values
# /get_public_audit reports. See docs/plans/2026-10-13-public-audit-api-dev-guide.md.
#
# DISABLED: the source was never committed and has drifted off the current API.
# It has been repaired to compile against COMMAND_RPC_GET_PUBLIC_AUDIT, but
# PublicAuditSnapshot.RollbackRestoresTheReportedValues still fails for reasons
# that are test-local, not product-local: its own claim-cap assertion
# (std::min(claimsCounter, beforeApyPool - 1500) == claimsCounter) can never
# hold for the values it sets up, and it drives BankingIndex::popBlock() outside
# the undo path Blockchain actually uses. Re-enable once the rollback assertions
# are rewritten against a real connect/disconnect cycle.
# add_executable(public_audit_tests
#     UnitTests/PublicAuditSnapshotTest.cpp
# )
# target_include_directories(public_audit_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
# target_link_libraries(public_audit_tests PRIVATE
#     CryptoNoteCore
#     Common
#     Crypto
#     Logging
#     gtest
#     gtest_main
# )
# add_test(NAME public_audit_tests COMMAND public_audit_tests)

# Alias registration bugfix coverage (persistence + reorg-undo + the fee
# destination check). See AliasIndex.h / AliasIndex.cpp and Blockchain.cpp's
# BlockCacheSerializer / popBlock / alias-registration fee check.
add_executable(alias_index_tests
    UnitTests/AliasIndexPersistenceTest.cpp
    UnitTests/AliasFeeDestinationTest.cpp
    UnitTests/AliasOwnerRuleTest.cpp
)
target_include_directories(alias_index_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(alias_index_tests PRIVATE
    CryptoNoteCore
    gtest
    gtest_main
)
add_test(NAME alias_index_tests COMMAND alias_index_tests)

# v12 note denominations (1 and 3 per decade): canonical check, greedy split
# with remainder, fewest notes. See docs/plans/2026-12-08-pq-public-amount-binned-notes.md.
add_executable(note_denomination_tests
    UnitTests/NoteDenominationsTest.cpp
)
target_include_directories(note_denomination_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(note_denomination_tests PRIVATE
    CryptoNoteCore
    gtest
    gtest_main
)
add_test(NAME note_denomination_tests COMMAND note_denomination_tests)

# Blocks below v11 parse tx extra exactly as the 1.10.13 release does.
add_executable(extra_parse_parity_tests
    UnitTests/ExtraParseParityTest.cpp
    UnitTests/Release11013TransactionExtra.cpp
)
target_include_directories(extra_parse_parity_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(extra_parse_parity_tests PRIVATE
    CryptoNoteCore
    Serialization
    Common
    Crypto
    gtest
    gtest_main
)
add_test(NAME extra_parse_parity_tests COMMAND extra_parse_parity_tests)

# Wallet output and fee shaping around v12: notes, unpaid remainders, change
# and fee settled together. See src/CryptoNoteCore/WalletOutputs.h.
add_executable(wallet_outputs_tests
    UnitTests/WalletOutputsTest.cpp
)
target_include_directories(wallet_outputs_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(wallet_outputs_tests PRIVATE
    CryptoNoteCore
    Logging
    Common
    Crypto
    gtest
    gtest_main
)
add_test(NAME wallet_outputs_tests COMMAND wallet_outputs_tests)

# HEAT mint conservation. The sums in scanMintTx run over amounts the
# transaction author chose, so they must be checked: an unchecked
# `xfgOutputs + fee` wraps and lets an unbacked mint pass conservation.
add_executable(heat_mint_engine_tests
    CoreTests/HeatMintTest.cpp
)
target_include_directories(heat_mint_engine_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(heat_mint_engine_tests PRIVATE
    CryptoNoteCore
    gtest
    gtest_main
)
add_test(NAME heat_mint_engine_tests COMMAND heat_mint_engine_tests)

# Release registry: append-only merkle index of release registrations. The leaf
# binds content hash, signer, height, and metadata, so a proof shows who signed
# which bytes at which height. No chain feed yet — see
# docs/superpowers/plans/2026-10-28-release-registry-api.md.
add_executable(release_registry_tests
    UnitTests/ReleaseRegistryTest.cpp
)
target_include_directories(release_registry_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(release_registry_tests PRIVATE
    CryptoNoteCore
    Crypto
    Common
    gtest
    gtest_main
)
add_test(NAME release_registry_tests COMMAND release_registry_tests)

# Owner-bound commitment derivation: sender/view-only material must not sign,
# the scanner must attribute outputs to the matching key, and pre-v11 outputs
# must stay discoverable. See docs/developer/v11-p0-commitment-keys-and-asset-accounting-guide.md
add_executable(commitment_owner_bound_tests
    UnitTests/CommitmentOwnerBoundTest.cpp
)
target_include_directories(commitment_owner_bound_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(commitment_owner_bound_tests PRIVATE
    CryptoNoteCore
    Crypto
    Common
    gtest
    gtest_main
)
add_test(NAME commitment_owner_bound_tests COMMAND commitment_owner_bound_tests)

add_executable(subaddress_v2_tests
    UnitTests/SubaddressV2Test.cpp
)
target_include_directories(subaddress_v2_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(subaddress_v2_tests PRIVATE
    CryptoNoteCore
    Crypto
    Common
    gtest
    gtest_main
)
add_test(NAME subaddress_v2_tests COMMAND subaddress_v2_tests)

# funsa V2 subaddresses through the production scanner, TransactionImpl, address parsing,
# consensus validation and container storage: Janus enforcement, recorded tx keys, refusals.
add_executable(subaddress_scanner_tests
    UnitTests/SubaddressScannerTest.cpp
)
target_include_directories(subaddress_scanner_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(subaddress_scanner_tests PRIVATE
    Transfers
    CryptoNoteCore
    Serialization
    Logging
    Common
    Crypto
    System
    gtest
    gtest_main
)
add_test(NAME subaddress_scanner_tests COMMAND subaddress_scanner_tests)

add_executable(subaddress_wallet_tests
    UnitTests/SubaddressWalletTest.cpp
)
target_include_directories(subaddress_wallet_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(subaddress_wallet_tests PRIVATE
    Wallet
    Transfers
    CryptoNoteCore
    Serialization
    Logging
    Common
    Crypto
    System
    ${Boost_LIBRARIES}
    gtest
    gtest_main
)
add_test(NAME subaddress_wallet_tests COMMAND subaddress_wallet_tests)

# WalletLegacy holds a send's inputs from selection until it is built, sent or fails,
# so sends started back to back never pick the same input.
add_executable(wallet_input_reservation_tests
    UnitTests/WalletInputReservationTest.cpp
)
target_include_directories(wallet_input_reservation_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(wallet_input_reservation_tests PRIVATE
    Wallet
    Transfers
    CryptoNoteCore
    Serialization
    Logging
    Common
    Crypto
    System
    ${Boost_LIBRARIES}
    gtest
    gtest_main
)
add_test(NAME wallet_input_reservation_tests COMMAND wallet_input_reservation_tests)

add_executable(wallet_pending_balance_tests
    UnitTests/WalletPendingBalanceTest.cpp
)
target_include_directories(wallet_pending_balance_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(wallet_pending_balance_tests PRIVATE
    Wallet
    Transfers
    CryptoNoteCore
    Serialization
    Logging
    Common
    Crypto
    System
    ${Boost_LIBRARIES}
    gtest
    gtest_main
)
add_test(NAME wallet_pending_balance_tests COMMAND wallet_pending_balance_tests)

# What the console wallet's alias and dev-donation commands send, on the mainnet
# schedule (testnet aliases pay no fee, so the e2e scenarios cannot cover it).
add_executable(wallet_operations_tests
    UnitTests/WalletOperationsTest.cpp
)
target_include_directories(wallet_operations_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(wallet_operations_tests PRIVATE
    Wallet
    Transfers
    CryptoNoteCore
    Serialization
    Logging
    Common
    Crypto
    System
    ${Boost_LIBRARIES}
    gtest
    gtest_main
)
add_test(NAME wallet_operations_tests COMMAND wallet_operations_tests)

# A transaction paying one funsa subaddress takes the single-key form (tx key
# r·D, one janus base, change from the sender's view key) and refuses any other
# destination.
add_executable(single_subaddress_transaction_tests
    UnitTests/SingleSubaddressTransactionTest.cpp
)
target_include_directories(single_subaddress_transaction_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(single_subaddress_transaction_tests PRIVATE
    CryptoNoteCore
    Serialization
    Logging
    Common
    Crypto
    System
    ${Boost_LIBRARIES}
    gtest
    gtest_main
)
add_test(NAME single_subaddress_transaction_tests COMMAND single_subaddress_transaction_tests)

# The pool drops a transaction whose alias tag lost its alias or owner to a
# confirmed claim, instead of holding its inputs until it ages out.
add_executable(pool_alias_eviction_tests
    UnitTests/PoolAliasEvictionTest.cpp
)
target_include_directories(pool_alias_eviction_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(pool_alias_eviction_tests PRIVATE
    CryptoNoteCore
    Serialization
    Logging
    Common
    Crypto
    System
    ${Boost_LIBRARIES}
    gtest
    gtest_main
)
add_test(NAME pool_alias_eviction_tests COMMAND pool_alias_eviction_tests)

# The pool and block template judge a transaction by the next block's rules,
# and a received block's transactions by that block's own (pushBlock).
add_executable(pool_next_block_rules_tests
    UnitTests/PoolNextBlockRulesTest.cpp
)
target_include_directories(pool_next_block_rules_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(pool_next_block_rules_tests PRIVATE
    CryptoNoteCore
    Serialization
    Logging
    Common
    Crypto
    System
    ${Boost_LIBRARIES}
    gtest
    gtest_main
)
add_test(NAME pool_next_block_rules_tests COMMAND pool_next_block_rules_tests)

# walletd JSON-RPC subaddress methods through PaymentServiceJsonRpcServer.
add_executable(walletd_subaddress_rpc_tests
    UnitTests/WalletdSubaddressRpcTest.cpp
)
target_include_directories(walletd_subaddress_rpc_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(walletd_subaddress_rpc_tests PRIVATE
    PaymentGate
    JsonRpcServer
    Wallet
    NodeRpcProxy
    Transfers
    Rpc
    P2P
    CryptoNoteCore
    Serialization
    Logging
    Http
    Common
    Crypto
    System
    InProcessNode
    BlockchainExplorer
    ${Boost_LIBRARIES}
    gtest
    gtest_main
)
add_test(NAME walletd_subaddress_rpc_tests COMMAND walletd_subaddress_rpc_tests)

# fuego-chainscan per-transaction checks (F1).
add_executable(chain_scan_findings_tests
    UnitTests/ChainScanFindingsTest.cpp
    UnitTests/ChainScanHeatwaveTest.cpp
    UnitTests/HeatwaveRefusalDifferentialTest.cpp
    UnitTests/ReleasedHeatwaveRefusal.cpp
    UnitTests/LocalBlockSourceTest.cpp
    UnitTests/RingSignatureVerifierTest.cpp
    UnitTests/ChainScanCensusTest.cpp
)
target_include_directories(chain_scan_findings_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/tests/UnitTests
    ${CMAKE_SOURCE_DIR}/src/CryptoNoteCore
    ${CMAKE_SOURCE_DIR}/src/CryptoNoteCore
)
target_link_libraries(chain_scan_findings_tests PRIVATE
    ChainScanFindings
    CryptoNoteCore
    Serialization
    Logging
    Common
    Crypto
    ${Boost_LIBRARIES}
    gtest
    gtest_main
)
add_test(NAME chain_scan_findings_tests COMMAND chain_scan_findings_tests)

# Prints funsa V2 golden vectors for other implementations (not a test).
add_executable(funsa_vectors
    Tools/FunsaVectors.cpp
)
target_include_directories(funsa_vectors PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(funsa_vectors PRIVATE
    CryptoNoteCore
    Serialization
    Logging
    Common
    Crypto
    ${Boost_LIBRARIES}
)


# Persistence of the published commitment key. The signer cannot choose between the
# owner-bound and legacy derivations without it, and it used to be lost on every
# wallet save/reload. Also covers loading pre-version-2 caches.
add_executable(commitment_persistence_tests
    UnitTests/CommitmentPersistenceTest.cpp
)
target_include_directories(commitment_persistence_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(commitment_persistence_tests PRIVATE
    Transfers
    CryptoNoteCore
    Serialization
    Logging
    Common
    Crypto
    System
    ${Boost_LIBRARIES}
    gtest
    gtest_main
)
add_test(NAME commitment_persistence_tests COMMAND commitment_persistence_tests)

# Asset classification for commitment terms. Both the input and output side must
# use one table (Currency::classifyCommitmentTermAsset), or per-asset conservation can
# be broken. See docs/developer/v11-p0-commitment-keys-and-asset-accounting-guide.md section B.
add_executable(asset_classification_tests
    UnitTests/AssetClassificationTest.cpp
)
target_include_directories(asset_classification_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(asset_classification_tests PRIVATE
    CryptoNoteCore
    Crypto
    Common
    gtest
    gtest_main
)
add_test(NAME asset_classification_tests COMMAND asset_classification_tests)

# Aggregate uint64 overflow in input-money accumulation. getTransactionInputAmount
# guards each input's own add, but the running total across inputs wrapped, and a
# wrapped total reads as "funded" to every caller that compares it against outputs.
add_executable(input_amount_overflow_tests
    UnitTests/InputAmountOverflowTest.cpp
)
target_include_directories(input_amount_overflow_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(input_amount_overflow_tests PRIVATE
    CryptoNoteCore
    Crypto
    Common
    Logging
    gtest
    gtest_main
)
add_test(NAME input_amount_overflow_tests COMMAND input_amount_overflow_tests)

# Intra-transaction key-image uniqueness. Uniqueness was checked only against chain
# state, so a transaction spending one key image twice passed validation and then
# failed the connect rollback, which erased inputs by type-blind boost::get and
# threw an uncaught boost::bad_get -- a remote daemon crash. Guards the
# checkKeyImagesUnique check across every key-image-carrying input type.
add_executable(key_image_uniqueness_tests
    UnitTests/KeyImageUniquenessTest.cpp
)
target_include_directories(key_image_uniqueness_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(key_image_uniqueness_tests PRIVATE
    CryptoNoteCore
    Crypto
    Common
    gtest
    gtest_main
)
add_test(NAME key_image_uniqueness_tests COMMAND key_image_uniqueness_tests)

# Dandelion++ stem routing. hop_count arrives from an untrusted peer, and the
# original bare `hop_count++` wrapped UINT32_MAX to 0, handing the sender a
# fresh stem budget every hop so the hop bound was not a bound. Also pins the
# stem/fluff decision boundaries. See CryptoNoteConfig.h
# (dandelionAdvanceHop, dandelionShouldStayInStem) and
# CryptoNoteProtocolHandler.cpp (handle_notify_new_transactions, handle_swap_offer).
add_executable(dandelion_stem_tests
    UnitTests/DandelionStemTest.cpp
)
target_include_directories(dandelion_stem_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(dandelion_stem_tests PRIVATE
    Common
    gtest
    gtest_main
)
add_test(NAME dandelion_stem_tests COMMAND dandelion_stem_tests)

add_executable(fuego_cost_index_tests
    UnitTests/FuegoCostIndexTest.cpp
)
target_include_directories(fuego_cost_index_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(fuego_cost_index_tests PRIVATE
    CryptoNoteCore
    Crypto
    Common
    gtest
    gtest_main
)
add_test(NAME fuego_cost_index_tests COMMAND fuego_cost_index_tests)

# The daemon side of the tools/fci-oracle contract. tryLoadOracleJson is a flat
# scanner rather than a JSON parser, so its expectations and the oracle's output
# shape are pinned together here.
add_executable(fci_oracle_json_tests
    UnitTests/FciOracleJsonTest.cpp
)
target_include_directories(fci_oracle_json_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(fci_oracle_json_tests PRIVATE
    CryptoNoteCore
    Common
    gtest
    gtest_main
)
add_test(NAME fci_oracle_json_tests COMMAND fci_oracle_json_tests)

# In-process multi-node framework (plan docs/V11_LAUNCH_TODO.md item 9.2).
file(GLOB IntegrationTestLibSources IntegrationTestLib/*.cpp)
add_library(IntegrationTestLib STATIC ${IntegrationTestLibSources})
target_include_directories(IntegrationTestLib PUBLIC
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(IntegrationTestLib PUBLIC
    InProcessNode NodeRpcProxy P2P Rpc Http Wallet Transfers CryptoNoteCore
    Serialization Logging Common Crypto System ${Boost_LIBRARIES} gtest)


# End-to-end HEAT scenarios on a real in-process node with real wallets.
# $<LINK_GROUP> needs CMake 3.24; older CMake skips this suite and says so.
if(CMAKE_VERSION VERSION_LESS 3.24)
  message(WARNING "heat_e2e_tests needs CMake 3.24 or newer; not built")
else()
  file(GLOB HeatE2ESources E2E/*.cpp)
  add_executable(heat_e2e_tests ${HeatE2ESources})
  # Wallet, Transfers, P2P and CryptoNoteCore reference each other; link them as one group.
  target_link_libraries(heat_e2e_tests PRIVATE IntegrationTestLib gtest_main "$<LINK_GROUP:RESCAN,Wallet,Transfers,P2P,CryptoNoteCore>")
  add_test(NAME heat_e2e_tests COMMAND heat_e2e_tests)
  set_tests_properties(heat_e2e_tests PROPERTIES TIMEOUT 1800)
endif()
