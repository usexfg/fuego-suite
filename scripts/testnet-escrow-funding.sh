#!/usr/bin/env bash
# usage: testnet-escrow-funding.sh [bin-dir]   (default: build/src)
# Two loopback testnet nodes, one fire_wallet RPC, and the SwapDaemon funding path
# (SwapDaemon::fundEscrow) driven by fund_escrow_live. The wallet's mined coinbase outputs are
# spent together into a v11 swap escrow, the funding tx is mined (surplus = the funder's 1% side fee
# plus the network fee), the escrow is claimed (the claimer gets x minus the 1% side fee, the node
# only accepts that when it indexed the escrow output). The claim pays the funding wallet as stealth
# outputs, and the driver waits until the wallet lists the tx and owns its outputs. A second escrow
# with a short timeout is then funded, the chain is waited past the timeout, and the daemon refunds
# it; the refund must reach the wallet the same way. Both nodes must show all four txs. The protocol
# credit the node reports (epoch history plus pending) must equal the two funding side fees plus
# the claim side fee less the 8000-atom miner fee; the refund adds nothing.
# The counterparty chain is not exercised. Env: PORT_BASE (default 33000), KEEP_WORK=1.
set -uo pipefail

BIN=${1:-build/src}
BIN=$(cd "$BIN" && pwd)
LIVE_DRIVER="$BIN/test_daemons/fund_escrow_live"
PORT_BASE=${PORT_BASE:-33000}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/testnet-escrow.XXXXXX")
P2P=("" $((PORT_BASE + 808)) $((PORT_BASE + 809)))
RPC=("" $((PORT_BASE + 280)) $((PORT_BASE + 281)))
WALLET_RPC=$((PORT_BASE + 382))
PASSWORD=pw
RPC_USER=escrowfund
RPC_PASSWORD=$(head -c 16 /dev/urandom | od -An -tx1 | tr -d " \n")

declare -A PIDS=()

log() { echo "[escrow-funding $(date +%T)] $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

stop_pid() {
  local pid=$1
  kill "$pid" 2>/dev/null || return 0
  for _ in $(seq 1 100); do
    kill -0 "$pid" 2>/dev/null || return 0
    sleep 0.1
  done
  kill -KILL "$pid" 2>/dev/null || true
}

cleanup() {
  local status=$?
  trap - EXIT INT TERM
  local pid
  for pid in "${PIDS[@]}"; do stop_pid "$pid"; done
  if [ "$status" -ne 0 ]; then
    echo "--- failed (exit ${status}); log tails from ${WORK}/logs" >&2
    for f in "$WORK"/logs/*.log "$WORK"/logs/*.out; do
      [ -f "$f" ] && { echo "=== $f" >&2; tail -n 15 "$f" >&2; }
    done
  fi
  if [ -z "${KEEP_WORK:-}" ]; then rm -rf "$WORK"; else echo "work dir kept: $WORK"; fi
  exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

mkdir -p "$WORK/logs" "$WORK/data"

wait_for() {
  local what=$1 seconds=$2
  shift 2
  local deadline=$((SECONDS + seconds))
  until "$@" >/dev/null 2>&1; do
    [ "$SECONDS" -lt "$deadline" ] || fail "timed out after ${seconds}s waiting for ${what}"
    sleep 1
  done
}

start_node() {
  local n=$1 peer=$2
  mkdir -p "$WORK/data/n$n"
  "$BIN/fuegod" --testnet --data-dir "$WORK/data/n$n" --p2p-bind-port "${P2P[$n]}" \
    --rpc-bind-port "${RPC[$n]}" --add-exclusive-node "127.0.0.1:$peer" --allow-local-ip --hide-my-port \
    --no-console --log-file "$WORK/logs/n$n.log" >"$WORK/logs/n$n.out" 2>&1 &
  PIDS[n$n]=$!
  wait_for "node $n RPC" 60 curl -sf -m 3 "http://127.0.0.1:${RPC[$n]}/getheight"
}

node_height() { curl -s -m 5 "http://127.0.0.1:${RPC[$1]}/getheight" | jq -r '.height // empty'; }
node_get() { curl -s -m 10 "http://127.0.0.1:${RPC[$1]}/$2" -d "${3:-{\}}"; }

start_mining() { node_get 1 start_mining "{\"miner_address\":\"$1\",\"threads_count\":2}" >/dev/null; }
stop_mining() { node_get 1 stop_mining >/dev/null; }

mine_to() {
  local target=$1 address=$2
  start_mining "$address"
  wait_for "node 1 to reach height $target" 600 \
    bash -c "[ \"\$(curl -s -m 5 http://127.0.0.1:${RPC[1]}/getheight | jq -r '.height // 0')\" -ge $target ]"
  stop_mining
  [ "$(node_height 1)" -lt 900 ] || fail "height reached 900; v12 activates at 1000"
}

wallet_rpc() {
  curl -s -m 30 -u "$RPC_USER:$RPC_PASSWORD" "http://127.0.0.1:$WALLET_RPC/json_rpc" \
    -d "{\"jsonrpc\":\"2.0\",\"id\":\"1\",\"method\":\"$1\",\"params\":${2:-"{}"}}"
}

tx_on_node() {
  curl -s -m 10 "http://127.0.0.1:${RPC[$1]}/gettransactions" -d "{\"txs_hashes\":[\"$2\"]}" |
    jq -e '(.txs_as_hex | length) == 1 and (.missed_tx | length) == 0'
}

main() {
  log "work dir $WORK"
  [ -x "$LIVE_DRIVER" ] || fail "missing $LIVE_DRIVER (ninja fund_escrow_live)"
  start_node 1 "${P2P[2]}"
  start_node 2 "${P2P[1]}"

  log "generate the maker wallet and read its keys"
  local session
  session=$( ( sleep 8; echo export_keys; sleep 3; echo exit ) |
    timeout 60 "$BIN/fire_wallet" --testnet --generate-new-wallet "$WORK/maker" --password "$PASSWORD" \
      --daemon-port "${RPC[1]}" 2>&1 )
  local address spend view
  address=$(echo "$session" | sed -n 's/^Wallet Address: //p' | head -n 1)
  spend=$(echo "$session" | sed -n 's/^Private spend key: //p' | head -n 1)
  view=$(echo "$session" | sed -n 's/^Private view key: //p' | head -n 1)
  [ -n "$address" ] && [ -n "$spend" ] && [ -n "$view" ] || fail "wallet address or keys not found"
  [ -f "$WORK/maker.wallet" ] || [ -f "$WORK/maker" ] || log "note: wallet file name differs from the argument"

  log "mine 70 blocks to the maker (v11 from height 30, coinbase maturity)"
  mine_to 70 "$address"

  "$BIN/fire_wallet" --testnet --wallet-file "$WORK/maker" --password "$PASSWORD" \
    --daemon-port "${RPC[1]}" --rpc-bind-port "$WALLET_RPC" --rpc-user "$RPC_USER" --rpc-password "$RPC_PASSWORD" >"$WORK/logs/wallet.out" 2>&1 &
  PIDS[wallet]=$!
  wait_for "wallet RPC" 60 bash -c "curl -sf -m 3 -u $RPC_USER:$RPC_PASSWORD http://127.0.0.1:$WALLET_RPC/json_rpc -d '{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"get_address\"}' | jq -e .result.address"
  wait_for "wallet to see spendable coins" 180 bash -c "curl -s -m 5 -u $RPC_USER:$RPC_PASSWORD http://127.0.0.1:$WALLET_RPC/json_rpc -d '{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"getbalance\"}' | jq -e '.result.available_balance > 0'"
  log "wallet balance: $(wallet_rpc getbalance | jq -c .result)"

  log "keep mining so the funding and claim txs confirm"
  start_mining "$address"
  "$LIVE_DRIVER" "${RPC[1]}" "$WALLET_RPC" "$spend" "$view" "$RPC_USER" "$RPC_PASSWORD" | tee "$WORK/logs/driver.out"
  local driver_status=${PIPESTATUS[0]}
  stop_mining
  [ "$driver_status" -eq 0 ] || fail "fund_escrow_live exited $driver_status"
  grep -q '^LIVE OK' "$WORK/logs/driver.out" || fail "driver did not report LIVE OK"

  local expected_credit reported_credit
  expected_credit=$(sed -n 's/^expected protocol credit //p' "$WORK/logs/driver.out" | head -n 1)
  [ -n "$expected_credit" ] || fail "driver did not report the expected protocol credit"
  reported_credit=$(( $(node_get 1 get_public_audit | jq -r '.swap_fee_xfg_pending // 0') +
    $(node_get 1 get_epoch_history '{"count":1000}' | jq -r '[.epochs[].swap_fees_collected] | add // 0') ))
  [ "$reported_credit" -eq "$expected_credit" ] ||
    fail "protocol credit on node 1 is $reported_credit, expected $expected_credit"
  log "protocol credit $reported_credit atoms = both funding side fees + claim side fee - 8000"

  local funding claim refund_funding refund
  funding=$(sed -n 's/^funding tx //p' "$WORK/logs/driver.out" | head -n 1)
  claim=$(sed -n 's/^claim tx \([0-9a-f]*\) accepted.*/\1/p' "$WORK/logs/driver.out" | head -n 1)
  refund_funding=$(sed -n 's/^refund escrow funding tx \([0-9a-f]*\),.*/\1/p' "$WORK/logs/driver.out" | head -n 1)
  refund=$(sed -n 's/^refund tx \([0-9a-f]*\) accepted.*/\1/p' "$WORK/logs/driver.out" | head -n 1)
  [ -n "$funding" ] && [ -n "$claim" ] && [ -n "$refund_funding" ] && [ -n "$refund" ] || fail "tx hashes not reported"
  grep -q "^claim reached the wallet: .* of tx $claim" "$WORK/logs/driver.out" || fail "the claim did not reach the wallet"
  grep -q "^refund reached the wallet: .* of tx $refund" "$WORK/logs/driver.out" || fail "the refund did not reach the wallet"
  wait_for "node 2 to match node 1" 120 bash -c "[ \"\$(curl -s -m 5 http://127.0.0.1:${RPC[2]}/getheight | jq -r .height)\" = \"\$(curl -s -m 5 http://127.0.0.1:${RPC[1]}/getheight | jq -r .height)\" ]"
  tx_on_node 1 "$funding" >/dev/null || fail "node 1 lacks the funding tx"
  tx_on_node 2 "$funding" >/dev/null || fail "node 2 lacks the funding tx"
  tx_on_node 2 "$claim" >/dev/null || fail "node 2 lacks the claim tx"
  tx_on_node 1 "$refund_funding" >/dev/null || fail "node 1 lacks the refund escrow funding tx"
  tx_on_node 2 "$refund" >/dev/null || fail "node 2 lacks the refund tx"
  log "funding $funding and claim $claim present on both nodes, claim outputs owned by the wallet"
  log "refund escrow $refund_funding and refund $refund present on both nodes, refund outputs owned by the wallet"
  log "PASS"
}

main "$@"
