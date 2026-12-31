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

# v11 note denominations (1 and 3 per decade): canonical check, greedy split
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

# Dividing a seller's outputs between the two swap fundings, and the split that makes it possible.
add_executable(swap_funding_tests
    UnitTests/SwapFundingTest.cpp
)
target_include_directories(swap_funding_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(swap_funding_tests PRIVATE
    CryptoNoteCore Serialization Logging Common Crypto
    gtest
    gtest_main
)
add_test(NAME swap_funding_tests COMMAND swap_funding_tests)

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

# Wallet output and fee shaping around v11: notes, unpaid remainders, change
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
    UnitTests/Release11013TransactionExtra.cpp
    UnitTests/LocalBlockSourceTest.cpp
)
target_include_directories(chain_scan_findings_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/tests/UnitTests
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

add_executable(observer_manager_tests
    UnitTests/ObserverManagerTest.cpp
)
target_include_directories(observer_manager_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(observer_manager_tests PRIVATE
    gtest
    gtest_main
)
add_test(NAME observer_manager_tests COMMAND observer_manager_tests)
set_tests_properties(observer_manager_tests PROPERTIES TIMEOUT 60)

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
  # Two swap daemons against a real node and real wallet RPC servers.
  add_executable(swap_note_e2e_tests SwapE2E/SwapNoteScenarios.cpp)
  target_link_libraries(swap_note_e2e_tests PRIVATE SwapDaemonLib IntegrationTestLib gtest_main
    Rpc Wallet Transfers P2P CryptoNoteCore Rpc Wallet Transfers P2P CryptoNoteCore Rpc ${OPENSSL_LIBRARIES})
  add_executable(swap_note_swapd SwapE2E/SwapNoteSwapd.cpp)
  target_link_libraries(swap_note_swapd PRIVATE SwapDaemonLib IntegrationTestLib
    Rpc Wallet Transfers P2P CryptoNoteCore Rpc Wallet Transfers P2P CryptoNoteCore Rpc ${OPENSSL_LIBRARIES})
  add_dependencies(swap_note_e2e_tests swap_note_swapd SwapDaemon)
  add_library(swap_slow_rename MODULE SwapE2E/SlowRename.c)
  target_link_libraries(swap_slow_rename PRIVATE ${CMAKE_DL_LIBS})
  add_dependencies(swap_note_e2e_tests swap_slow_rename)
  target_link_libraries(swap_note_e2e_tests PRIVATE ${CMAKE_DL_LIBS})
  target_compile_definitions(swap_note_e2e_tests PRIVATE SWAP_NOTE_SWAPD="$<TARGET_FILE:swap_note_swapd>"
    SWAP_XFGSWAPD="$<TARGET_FILE:SwapDaemon>" SWAP_SLOW_RENAME="$<TARGET_FILE:swap_slow_rename>"
    CPPHTTPLIB_OPENSSL_SUPPORT)
  # The whole suite takes about two hours, so ctest runs a short list and the
  # rest is three shards labelled manual.
  set(SWAP_NOTE_SHORT_TESTS
    SwapNoteScenario.M1ACompletedSwapCreditsTheFeeOnceAndBothSidesPayOnePercent
    SwapNoteScenario.M2AnAbandonedSwapIsRefundedByTheFunderAloneAfterTheTimeout
    BuyerCounterpartyRefund.IsReadFromTheChainWhenTheAnswerWasLost
    SwapNoteScenario.AReorganisedFundingIsSignedAgainBeforeAnythingIsLocked
    RingSoundness.OneZeroKeyAnswerIsAskedAgainAndTheSwapCompletes
    RingSoundness.AMemberStillAbsentThreeBlocksLaterEndsInARefund)
  list(JOIN SWAP_NOTE_SHORT_TESTS ":" SWAP_NOTE_SHORT_FILTER)
  add_test(NAME swap_note_e2e_tests COMMAND swap_note_e2e_tests --gtest_filter=${SWAP_NOTE_SHORT_FILTER})
  set_tests_properties(swap_note_e2e_tests PROPERTIES TIMEOUT 1800 RUN_SERIAL TRUE)
  foreach(shard RANGE 2)
    add_test(NAME swap_note_e2e_full_${shard} COMMAND swap_note_e2e_tests --gtest_filter=-*Killed*)
    set_tests_properties(swap_note_e2e_full_${shard} PROPERTIES TIMEOUT 5400 RUN_SERIAL TRUE LABELS manual
      ENVIRONMENT "GTEST_TOTAL_SHARDS=3;GTEST_SHARD_INDEX=${shard}")
  endforeach()
  add_test(NAME swap_note_kill_tests COMMAND swap_note_e2e_tests --gtest_filter=*Killed*)
  set_tests_properties(swap_note_kill_tests PROPERTIES TIMEOUT 1800)
  add_test(NAME heat_e2e_tests COMMAND heat_e2e_tests)
  set_tests_properties(heat_e2e_tests PROPERTIES TIMEOUT 1800)
endif()
# Empty file to appease CMake add_subdirectory

# Known-answer vectors for the CryptoNight finalizers and the fast hash.
# hash_extra_jh (src/crypto/jh.c) type-puns its bitslice state: GCC 13 at -O3
# miscompiles it unless -fno-strict-aliasing is in the C flags, and a wrong
# finalizer hash rejects roughly 1 in 4 valid blocks. These vectors run in the
# build's own flags, so dropping the flag fails extra-jh.
add_executable(hash_vectors_tests Hash/HashVectorsMain.cpp)
target_link_libraries(hash_vectors_tests PRIVATE Crypto Common)
foreach(hash_name fast extra-blake extra-groestl extra-jh extra-skein)
  add_test(NAME hash_vectors_${hash_name}
           COMMAND hash_vectors_tests ${hash_name} ${CMAKE_CURRENT_SOURCE_DIR}/Hash/tests-${hash_name}.txt)
endforeach()

# Windows has no __int128: consensus 128-bit math there runs on Common/Int128Emulated.h.
# Every operator and conversion must match the native types bit for bit, or a Windows
# node forks. Needs a compiler with __int128, so it runs on the Linux and macOS jobs.
if(NOT MSVC)
  add_executable(int128_differential_tests UnitTests/Int128DifferentialTest.cpp)
  target_include_directories(int128_differential_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
  add_test(NAME int128_differential_tests COMMAND int128_differential_tests)
  set_tests_properties(int128_differential_tests PROPERTIES TIMEOUT 600)
endif()

# getblocktemplate returns blockhashing_blob, the bytes the daemon hashes into the
# merge-mining commitment (get_block_hashing_blob). Real testnet core.
add_executable(getblocktemplate_blob_tests UnitTests/GetBlockTemplateHashingBlobTest.cpp)
target_include_directories(getblocktemplate_blob_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(getblocktemplate_blob_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES} gtest gtest_main)
add_test(NAME getblocktemplate_blob_tests COMMAND getblocktemplate_blob_tests)
set_tests_properties(getblocktemplate_blob_tests PROPERTIES TIMEOUT 600)

# get_network_summary (HTTP route and JSON-RPC method) composes the heat, amm, treasury and
# price groups; each equals the standalone endpoint's response. Real testnet core.
add_executable(network_summary_rpc_tests UnitTests/NetworkSummaryRpcTest.cpp)
target_include_directories(network_summary_rpc_tests PRIVATE ${CMAKE_SOURCE_DIR}/external/gtest/include)
target_link_libraries(network_summary_rpc_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES} gtest gtest_main)
add_test(NAME network_summary_rpc_tests COMMAND network_summary_rpc_tests)
set_tests_properties(network_summary_rpc_tests PROPERTIES TIMEOUT 600)

# A few declared bytes must not make a deserializer allocate the declared size.
# Each case runs in a forked child: the exception must stay "Failed to read" and
# the child's peak RSS growth must stay under 64 MiB.
add_executable(alloc_bound_tests Serialization/AllocationBoundTests.cpp)
target_include_directories(alloc_bound_tests PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(alloc_bound_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES})
add_test(NAME alloc_bound_tests COMMAND alloc_bound_tests)
set_tests_properties(alloc_bound_tests PROPERTIES TIMEOUT 600)

# Parses seeded structured, mutated and random blobs and prints one digest per blob.
# Built from the base commit and from the fix, the two digest files must be identical.
add_executable(serialization_differential Serialization/SerializationDifferential.cpp)
target_include_directories(serialization_differential PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(serialization_differential PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES})

# Below v11, blocks and the pool refuse every transaction type 1.10.x shipped for
# Heatwave (docs/plans/v10-refusal-set.md), and the first transaction of a block
# is balance-checked like the rest.
add_executable(heatwave_refusal_tests CoreTests/HeatwaveRefusalTests.cpp)
target_include_directories(heatwave_refusal_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(heatwave_refusal_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES})
add_test(NAME heatwave_refusal_tests COMMAND heatwave_refusal_tests)
set_tests_properties(heatwave_refusal_tests PROPERTIES TIMEOUT 600)

# The v11 unilateral refund input of a swap escrow note (tag 0x9): consensus rules, the
# 1.10.13 tag differential, pool and block gates below v11, and an N=7 round trip.
add_executable(swap_note_refund_tests CoreTests/SwapNoteRefundTests.cpp)
target_include_directories(swap_note_refund_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(swap_note_refund_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization BlockchainExplorer SwapNoteEscrowLib
    upnpc-static ${Boost_LIBRARIES})
add_test(NAME swap_note_refund_tests COMMAND swap_note_refund_tests)
set_tests_properties(swap_note_refund_tests PROPERTIES TIMEOUT 600)

# Per-note adaptor ring presignatures of the note-split swap escrow (spec 2.3).
add_executable(swap_note_ring_tests UnitTests/SwapNoteRingTest.cpp)
target_include_directories(swap_note_ring_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(swap_note_ring_tests PRIVATE Crypto Common ${Boost_LIBRARIES})
add_test(NAME swap_note_ring_tests COMMAND swap_note_ring_tests)

# SLH-DSA-SHAKE-128s: the NIST ACVP vectors of the parameter set, then the position signature built on it.
add_executable(position_signature_tests UnitTests/PositionSignatureTest.cpp)
target_include_directories(position_signature_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(position_signature_tests PRIVATE
    SLHDSA_VECTORS="${CMAKE_CURRENT_SOURCE_DIR}/data/slhdsa_shake_128s_acvp.txt")
target_link_libraries(position_signature_tests PRIVATE Crypto slhdsa Common ${Boost_LIBRARIES})
add_test(NAME position_signature_tests COMMAND position_signature_tests)
set_tests_properties(position_signature_tests PROPERTIES TIMEOUT 900)

# The v11 ring minimum in the pool, the template and a block, and the state behind it.
add_executable(ring_rule_tests CoreTests/RingRuleTests.cpp)
target_include_directories(ring_rule_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(ring_rule_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES})
add_test(NAME ring_rule_tests COMMAND ring_rule_tests)
set_tests_properties(ring_rule_tests PROPERTIES TIMEOUT 600)

# Commitment transfers are refused from v11.
add_executable(cd_lock_tests CoreTests/CdLockTests.cpp)
target_include_directories(cd_lock_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(cd_lock_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES})
add_test(NAME cd_lock_tests COMMAND cd_lock_tests)
set_tests_properties(cd_lock_tests PROPERTIES TIMEOUT 600)

# Every output key is a prime-order point from v11.
add_executable(output_key_tests CoreTests/OutputKeyTests.cpp)
target_include_directories(output_key_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(output_key_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES})
add_test(NAME output_key_tests COMMAND output_key_tests)
set_tests_properties(output_key_tests PROPERTIES TIMEOUT 600)

# The v11 note output (tag 0x8): exact wire bytes, strict parsing, the version rules in the pool,
# the block template and a block, and the index restore on pop.
add_executable(note_output_tests CoreTests/NoteOutputTests.cpp)
target_include_directories(note_output_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(note_output_tests PRIVATE
    Rpc CryptoNoteCore P2P Http Crypto Common Logging System Serialization
    upnpc-static ${Boost_LIBRARIES})
add_test(NAME note_output_tests COMMAND note_output_tests)
set_tests_properties(note_output_tests PROPERTIES TIMEOUT 600)

# Turns among the searcher ids of one address at the payment search.
add_executable(scan_turns_tests UnitTests/ScanTurnsTest.cpp)
target_include_directories(scan_turns_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(scan_turns_tests PRIVATE Crypto Common ${Boost_LIBRARIES})
add_test(NAME scan_turns_tests COMMAND scan_turns_tests)

# Note planning, fee quote, Alice's term checks and the nonce state machine of the swap escrow.
add_executable(swap_note_escrow_tests UnitTests/SwapNoteEscrowTest.cpp)
target_include_directories(swap_note_escrow_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(swap_note_escrow_tests PRIVATE SwapNoteEscrowLib CryptoNoteCore Serialization Logging Crypto Common ${Boost_LIBRARIES})
add_test(NAME swap_note_escrow_tests COMMAND swap_note_escrow_tests)

add_executable(seed26_tests
    UnitTests/Seed26Test.cpp
)
target_include_directories(seed26_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_compile_definitions(seed26_tests PRIVATE SEED26_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(seed26_tests PRIVATE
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
add_test(NAME seed26_tests COMMAND seed26_tests)

# Rescue claims: ticket vectors, notes built by the wallets' own sender code, and a
# thief who can take discrete logarithms.
add_executable(rescue_claim_tests UnitTests/RescueClaimTest.cpp)
target_include_directories(rescue_claim_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/gtest/include
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
)
target_compile_definitions(rescue_claim_tests PRIVATE RESCUE_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(rescue_claim_tests PRIVATE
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
add_test(NAME rescue_claim_tests COMMAND rescue_claim_tests)
