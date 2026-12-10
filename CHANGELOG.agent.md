## Release 1.10.13 hotfix on 1.10.11: JH miscompile guard, blockhashing_blob, /addswapfee removal

**Started**: 2026-12-10
**Agent**: Claude Code (Sonnet subagent)
**Status**: DONE (branch claude/release-1.10.13-hotfix on tag 1.10.11; not tagged, not pushed)
**Scope**: `CMakeLists.txt`, `src/Daemon/Daemon.cpp`, `src/NodeRpcProxy/NodeRpcProxy.cpp`, `src/Rpc/`, `src/CryptoNoteCore/{Blockchain,Core}.{h,cpp}`, `src/SwapDaemon/{FuegoRpcClient,SwapDaemon}.{h,cpp}`, `src/version.h.in`, `tests/`, `README.md`, `AGENTS.md`, `docs/SECURITY_REVIEW_PLAN.md`, `docs/releasenotes/RELEASE_NOTES_V1.10.13.md`

Owner decision: no consensus changes versus 1.10.11. 1.10.11 was built without `-fno-strict-aliasing`, so GCC 13 at `-O3` miscompiles `src/crypto/jh.c` (315 of 321 JH vectors wrong) and about one block in four gets a wrong proof-of-work hash. A branch built on master was judged unsafe; this one starts at the 1.10.11 tag.

| # | Task | Owner | Date | Status |
|---|------|-------|------|--------|
| 1 | `-fno-strict-aliasing` in the base C/C++ flags (22e7e264); the same commit's `Daemon.cpp` hunk (embedded swapd dials `rpcConfig.bindIp`) applies unchanged and is not consensus, so it is included | Claude Code (Sonnet subagent) | 2026-12-10 | DONE |
| 2 | Explicit `jsonCommand` instantiation for `COMMAND_RPC_GET_LIMIT_ORDERS` (8d1de1f8): `fire_wallet` failed to link on 1.10.11 without it | Claude Code (Sonnet subagent) | 2026-12-10 | DONE |
| 3 | `tests/Hash/HashVectorsMain.cpp` and `hash_vectors_*` ctest cases (1.10.11's `tests/CMakeLists.txt` was an empty stub). Mutation: flag removed in a scratch build, `extra-jh` reports 315 of 321 mismatched; restored, 5 of 5 pass | Claude Code (Sonnet subagent) | 2026-12-10 | DONE |
| 4 | `getblocktemplate` returns `blockhashing_blob` (`get_block_hashing_blob`; at v11 in 1.10.11 it adds no Hearth bytes, so the field equals it at every height). Test `getblocktemplate_blob_tests`; `BUILD_TESTS` sets `DO_TESTS` for gtest. Mutation: field truncated by one byte fails both tests | Claude Code (Sonnet subagent) | 2026-12-10 | DONE |
| 5 | Remove `/addswapfee` (unauthenticated in 1.10.11) with `on_add_swap_fee`, `COMMAND_RPC_ADD_SWAP_FEE`, `core::addSwapFee`, `Blockchain::addSwapFee`, `FuegoRpcClient::addSwapFee` and the swapd call; counter and serialized fields kept, inert at 0; `CURRENT_BLOCKCACHE_STORAGE_ARCHIVE_VER` 10 to 11. Test `epoch_swap_fee_tests` (rebuild, cache reload, version-10 replay, pop, pre-v11 and v11 boundary). Mutations: injected fees fail 8 checks, reverted version bump fails 6 | Claude Code (Sonnet subagent) | 2026-12-10 | DONE |
| 6 | `src/version.h.in`: 1.11.00 to 1.10.13, build 1175 to 1176, release name Heatwave kept | Claude Code (Sonnet subagent) | 2026-12-10 | DONE |
| 7 | `docs/releasenotes/RELEASE_NOTES_V1.10.13.md` | Claude Code (Sonnet subagent) | 2026-12-10 | DONE |
| 8 | Guardian review (`guardian/hotfix-1.10.13-review.md`): `/addswapfee` was a remote fork vector on v10 mainnet (counter -> treasury share -> Eternal Flame burn -> exact coinbase check), not node-local only. Notes corrected: security section, recovery by upgrade, RPC firewall advice, `blockhashing_blob` limits (unmodified template only; not the PoW input), do not run past 1,111,111, version-number regression. No code change | Claude Code | 2026-12-10 | DONE |
| 9 | Pre-tag: start 1.10.13 on a copy of a synced 1.10.11 mainnet data dir and accept new tip blocks; one fresh mainnet sync from genesis | owner/operator | - | TODO |

| Gate | Status | Signed |
|------|--------|--------|
| Build compiles | `cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=ON -DUSE_VENDORED_SECP256K1=OFF ..`, `ninja -j4`: 0 failures | Claude Code (Sonnet subagent) 2026-12-10 |
| Tests pass | `ctest -j4 --output-on-failure`: 7 of 7 passed (5 `hash_vectors_*`, `getblocktemplate_blob_tests`, `epoch_swap_fee_tests` 59 of 59). 1.10.11 registers no other ctest cases | Claude Code (Sonnet subagent) 2026-12-10 |
| Consensus diff | `git diff 1.10.11 HEAD -- src/CryptoNoteCore src/CryptoNoteConfig.h src/crypto`: 6 hunks, the cache version and five `addSwapFee` deletions; nothing in `CryptoNoteConfig.h` or `src/crypto` | Claude Code (Sonnet subagent) 2026-12-10 |
| All tasks done | Rows 1-8 DONE; row 9 TODO before tagging | Claude Code (Sonnet subagent) 2026-12-10 |
| OKOC gates | Applied; GATE-1: no push, tag or delete, the cache version bump and route removal were requested by the owner | Claude Code (Sonnet subagent) 2026-12-10 |
