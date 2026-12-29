# Opening an EVM pair

A pair stays GATED until the live gate passes on that chain's own test network.
Changing its support value in `src/SwapDaemon/SwapPairCatalog.h` is a separate,
reviewed change.

Ethereum is in this state: it is closed for new swaps until a live test on
Sepolia passes (decided 2026-12-29).

## What must pass

Every line the gate prints must read `PASS`:

- PointTimelock is at its canonical address, or deploys there through the
  CREATE2 deployer `0x4e59b44847b379578588920ca78fbf26c0b4956c`.
- The node answers the `finalized` block tag, and that block is under an hour old.
- A lock is verified, claimed once it is final, and the claim is read back.
- A refund is refused before the deadline and succeeds after it.
- A claim after the deadline reverts.

A chain without the CREATE2 deployer or without a `finalized` tag cannot be opened.

## Rollups

The gate does not test these, so check both before opening a rollup.

- **Sequencer outages.** An outage longer than the claim runway (two hours)
  that begins after t is out loses the claim: the lock reaches its deadline and
  the sender takes the refund. Read the rollup's outage history as part of the
  opening check.
- **L1 data fee.** The balance check counts gas on the rollup only, not the fee
  for posting the transaction to L1. An account that holds just enough gas
  passes the check and the node then refuses the send. Keep a margin above the
  gas cost on both keys.

## Command

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target test_evm_anvil_gate
export EVM_GATE_ALICE_KEY EVM_GATE_BOB_KEY   # 64 hex digits each, set in the shell, never on the command line
build/src/test_daemons/test_evm_anvil_gate <rpc url> 0x5dfcff64d98e0e3b32960df72be6200856d37f6b
```

Use test network keys only. A run takes as long as the chain needs to finalize
two transactions, plus five minutes for the short deadline.

## Who pays gas

- Alice's key: the deployment (first run on a chain), two locks and the refund.
  Each lock sends 0.0001 of the native coin; the claimed one goes to Bob.
- Bob's key: the claim.

Fund both before the run.

## Against anvil

CI runs the same tool against anvil, which needs no keys:

```sh
anvil --prune-history --slots-in-an-epoch 0
build/src/test_daemons/test_evm_anvil_gate http://127.0.0.1:8545 0x5dfcff64d98e0e3b32960df72be6200856d37f6b
```

On anvil it also moves the block number by a million and moves time past a
deadline in one block, to show that only time matters. With these flags anvil's
`finalized` block is its latest one, so a lagging `finalized` is tested by
`test_evm_claim_deadline` instead.
