#!/usr/bin/env bash
# usage: testnet-scenarios.sh [bin-dir]   (default: build/src)
# Three loopback testnet nodes plus two walletd instances and one fire_wallet.
# Env: PORT_BASE (default 32000, uses +208..+381), KEEP_WORK=1 keeps the work dir.
set -uo pipefail

BIN=${1:-build/src}
BIN=$(cd "$BIN" && pwd)
PORT_BASE=${PORT_BASE:-32000}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/testnet-scenarios.XXXXXX")
P2P=("" $((PORT_BASE + 808)) $((PORT_BASE + 809)) $((PORT_BASE + 810)))
RPC=("" $((PORT_BASE + 280)) $((PORT_BASE + 281)) $((PORT_BASE + 282)))
DEAD_P2P=$((PORT_BASE + 899))
WALLETD_C=$((PORT_BASE + 380))
WALLETD_D=$((PORT_BASE + 381))
PASSWORD=pw

declare -A PIDS=()

log() { echo "[scenario $(date +%T)] $*"; }

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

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
  for pid in "${PIDS[@]}"; do
    stop_pid "$pid"
  done
  jobs -p | while read -r pid; do stop_pid "$pid"; done
  if [ "$status" -ne 0 ]; then
    echo "--- scenario failed (exit ${status}); log tails from ${WORK}/logs" >&2
    for f in "$WORK"/logs/*.log; do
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

start_node() {
  local n=$1 peer_ports=("${@:2}") args=()
  local p
  for p in "${peer_ports[@]}"; do args+=(--add-exclusive-node "127.0.0.1:$p"); done
  mkdir -p "$WORK/data/n$n"
  "$BIN/fuegod" --testnet --data-dir "$WORK/data/n$n" --p2p-bind-port "${P2P[$n]}" \
    --rpc-bind-port "${RPC[$n]}" "${args[@]}" --allow-local-ip --hide-my-port --no-console \
    --log-file "$WORK/logs/n$n.log" >"$WORK/logs/n$n.out" 2>&1 &
  PIDS[n$n]=$!
  wait_for "node $n RPC" 60 curl -sf -m 3 "http://127.0.0.1:${RPC[$n]}/getheight"
}

stop_node() {
  stop_pid "${PIDS[n$1]}"
  unset "PIDS[n$1]"
}

wait_for() {
  local what=$1 seconds=$2
  shift 2
  local deadline=$((SECONDS + seconds))
  until "$@" >/dev/null 2>&1; do
    [ "$SECONDS" -lt "$deadline" ] || fail "timed out after ${seconds}s waiting for ${what}"
    sleep 1
  done
}

node_height() {
  curl -s -m 5 "http://127.0.0.1:${RPC[$1]}/getheight" | jq -r '.height // empty'
}

node_get() { curl -s -m 10 "http://127.0.0.1:${RPC[$1]}/$2" -d "${3:-{\}}"; }

mine() {
  local node=$1 blocks=$2 address=$3
  local target=$(($(node_height "$node") + blocks))
  node_get "$node" start_mining "{\"miner_address\":\"$address\",\"threads_count\":2}" >/dev/null
  wait_for "node $node to reach height $target" 600 \
    bash -c "[ \"\$(curl -s -m 5 http://127.0.0.1:${RPC[$node]}/getheight | jq -r '.height // 0')\" -ge $target ]"
  node_get "$node" stop_mining >/dev/null
  [ "$(node_height "$node")" -lt 900 ] || fail "height reached 900; v12 activates at 1000"
}

state_line() {
  local n=$1 header audit metrics pool
  header=$(node_get "$n" json_rpc '{"jsonrpc":"2.0","id":1,"method":"getlastblockheader"}' |
    jq -r '.result.block_header | "\(.height) \(.hash) \(.hearth_state_hash)"')
  audit=$(node_get "$n" get_public_audit | md5sum | cut -c1-12)
  metrics=$(node_get "$n" heat_metrics | jq -S 'del(.height)' | md5sum | cut -c1-12)
  pool=$(node_get "$n" amm_pool_info | md5sum | cut -c1-12)
  echo "$header audit=$audit heat=$metrics pool=$pool"
}

wait_synced() {
  local reference=$1 n
  shift
  for n in "$@"; do
    wait_for "node $n to match node $reference tip" 300 \
      bash -c "[ \"\$(curl -s -m 5 http://127.0.0.1:${RPC[$n]}/getheight | jq -r .height)\" = \"\$(curl -s -m 5 http://127.0.0.1:${RPC[$reference]}/getheight | jq -r .height)\" ]"
  done
}

assert_identical() {
  local label=$1 reference=$2 n expected actual
  shift 2
  sleep 2
  expected=$(state_line "$reference")
  for n in "$@"; do
    actual=$(state_line "$n")
    if [ "$actual" != "$expected" ]; then
      echo "node $reference: $expected" >&2
      echo "node $n: $actual" >&2
      fail "$label: node $n differs from node $reference"
    fi
  done
  log "$label: identical on nodes $reference $* -> $expected"
}

walletd_call() {
  local port=$1 method=$2 params=${3:-\{\}} response
  response=$(curl -s -m 60 "http://127.0.0.1:$port/json_rpc" \
    -d "{\"jsonrpc\":\"2.0\",\"id\":\"1\",\"method\":\"$method\",\"params\":$params}")
  if [ "$(echo "$response" | jq 'has("error")')" != "false" ]; then
    echo "walletd $port $method $params -> $response" >&2
    return 1
  fi
  echo "$response" | jq -c .result
}

start_walletd() {
  local name=$1 port=$2 node=$3
  "$BIN/unified" --testnet --container-file "$WORK/$name.container" --container-password "$PASSWORD" \
    --bind-address 127.0.0.1 --bind-port "$port" --daemon-port "${RPC[$node]}" \
    --log-file "$WORK/logs/walletd$name.log" >"$WORK/logs/walletd$name.out" 2>&1 &
  PIDS[wd$name]=$!
  wait_for "walletd $name" 60 walletd_call "$port" getStatus
}

new_walletd_wallet() {
  local name=$1
  "$BIN/unified" --testnet --generate-container --container-file "$WORK/$name.container" \
    --container-password "$PASSWORD" >"$WORK/logs/gen$name.out" 2>&1 || fail "container $name was not generated"
  "$BIN/unified" --testnet --container-file "$WORK/$name.container" --container-password "$PASSWORD" \
    --address 2>/dev/null | sed -n 's/^Address: //p' | head -n 1
}

balance() { walletd_call "$1" getBalance | jq -r ".$2"; }

wait_balance_delta() {
  local label=$1 port=$2 field=$3 before=$4 expected=$5 now=""
  local deadline=$((SECONDS + 90))
  while [ "$SECONDS" -lt "$deadline" ]; do
    now=$(balance "$port" "$field")
    [ "$((now - before))" = "$expected" ] && { log "$label = $expected"; return 0; }
    sleep 2
  done
  fail "$label: expected $expected, got $((now - before))"
}

expect_equal() {
  [ "$2" = "$3" ] || fail "$1: expected $3, got $2"
  log "$1 = $2"
}

fire_wallet_session() {
  local wallet=$1 node=$2 answer=$3 command=$4
  ( sleep 12; echo "$command"; sleep 3; [ -n "$answer" ] && echo "$answer"; sleep 12; echo exit ) |
    timeout 120 "$BIN/fire_wallet" --testnet --wallet-file "$WORK/$wallet" --password "$PASSWORD" \
      --daemon-port "${RPC[$node]}" >>"$WORK/logs/fire_wallet.log" 2>&1
}

pool_field() { node_get "$1" amm_pool_info | jq -r ".$2"; }

main() {
  log "work dir $WORK"
  start_node 1 "${P2P[2]}"
  start_node 2 "${P2P[1]}"

  local addr_c addr_d
  addr_c=$(new_walletd_wallet C)
  addr_d=$(new_walletd_wallet D)
  [ -n "$addr_c" ] && [ -n "$addr_d" ] || fail "wallet addresses not found"
  start_walletd C "$WALLETD_C" 1
  start_walletd D "$WALLETD_D" 2

  log "mine past v11 (active from height 30) and past coinbase maturity"
  mine 1 70 "$addr_c"
  wait_synced 1 2
  assert_identical "baseline" 1 2

  log "XFG send C -> D"
  local before
  before=$(balance "$WALLETD_D" availableBalance)
  walletd_call "$WALLETD_C" sendTransaction \
    "{\"transfers\":[{\"address\":\"$addr_d\",\"amount\":1000000000}],\"fee\":8000,\"anonymity\":2}" >/dev/null ||
    fail "XFG send was refused"
  mine 1 12 "$addr_c"
  wait_synced 1 2
  wait_balance_delta "D XFG after send" "$WALLETD_D" availableBalance "$before" 1000000000
  assert_identical "after XFG send" 1 2

  log "HEAT mint on C: burn 100000000, expect (burn - 1% premium) * 0.125 * 0.995 HEAT"
  local minted=12313125
  local heat_before heat_after
  heat_before=$(balance "$WALLETD_C" unlockedHeatBalance)
  walletd_call "$WALLETD_C" heat_mint \
    "{\"xfg_burned\":100000000,\"heat_minted\":$minted,\"mixin\":2}" >/dev/null || fail "heat_mint was refused"
  mine 1 12 "$addr_c"
  wait_synced 1 2
  wait_balance_delta "C HEAT after mint" "$WALLETD_C" unlockedHeatBalance "$heat_before" "$minted"
  assert_identical "after HEAT mint" 1 2

  log "Hearth swap C: sell 500000000 XFG at the quoted output"
  local quote
  quote=$(node_get 1 amm_quote '{"input_amount":500000000,"direction":0}' | jq -r '.output_amount // .expected_output // empty')
  [ -n "$quote" ] || fail "amm_quote returned no output amount"
  heat_before=$(balance "$WALLETD_C" unlockedHeatBalance)
  walletd_call "$WALLETD_C" sell_xfg \
    "{\"direction\":0,\"input_amount\":500000000,\"expected_output\":$quote,\"min_output\":1000000,\"mixin\":2}" >/dev/null ||
    fail "sell_xfg was refused"
  mine 1 14 "$addr_c"
  wait_synced 1 2
  wait_balance_delta "C HEAT after sell" "$WALLETD_C" unlockedHeatBalance "$heat_before" "$quote"
  assert_identical "after Hearth swap" 1 2

  log "LP add through fire_wallet (walletd has no LP method)"
  (cd "$WORK" && echo | timeout 60 "$BIN/fire_wallet" --testnet --generate-new-wallet F --password "$PASSWORD" \
    >"$WORK/logs/genF.out" 2>&1)
  local addr_f
  addr_f=$(tr -d '[:space:]' <"$WORK/F.address")
  [ -n "$addr_f" ] || fail "fire_wallet address missing"
  walletd_call "$WALLETD_C" sendTransaction \
    "{\"transfers\":[{\"address\":\"$addr_f\",\"amount\":2000000000}],\"fee\":8000,\"anonymity\":2}" >/dev/null ||
    fail "funding F with XFG was refused"
  walletd_call "$WALLETD_C" send_heat "{\"address\":\"$addr_f\",\"amount\":30000000,\"mixin\":2}" >/dev/null ||
    fail "funding F with HEAT was refused"
  mine 1 14 "$addr_c"
  wait_synced 1 2
  local shares_before shares_after
  shares_before=$(pool_field 1 total_lp_shares)
  fire_wallet_session F 1 yes "add_liq 20"
  mine 1 14 "$addr_c"
  wait_synced 1 2
  shares_after=$(pool_field 1 total_lp_shares)
  [ "$shares_after" -gt "$shares_before" ] || fail "LP shares did not grow ($shares_before -> $shares_after)"
  log "LP shares $shares_before -> $shares_after"
  assert_identical "after LP add" 1 2

  log "limit order place, fill, withdraw through walletd"
  local height order_id placed withdrawn
  height=$(node_height 1)
  walletd_call "$WALLETD_C" place_limit_order \
    "{\"side\":1,\"amount\":200000000,\"target_price\":500000,\"expiration\":$((height + 300)),\"mixin\":2}" >/dev/null ||
    fail "place_limit_order was refused"
  mine 1 3 "$addr_c"
  wait_synced 1 2
  order_id=$(walletd_call "$WALLETD_C" get_limit_orders | jq -r '.orders[0].order_id // empty')
  [ -n "$order_id" ] || fail "walletd lists no limit order"
  local filled=""
  for _ in 1 2 3 4 5 6; do
    mine 1 10 "$addr_c"
    wait_synced 1 2
    filled=$(node_get 1 get_limit_orders | jq -r ".orders[] | select(.order_id == \"$order_id\" and .amount == 0) | .proceeds_heat")
    [ -z "$filled" ] || break
  done
  [ -n "$filled" ] || { node_get 1 get_limit_orders >&2; fail "limit order was not filled after 60 blocks"; }
  log "limit order $order_id filled, proceeds_heat $filled"
  heat_before=$(balance "$WALLETD_C" unlockedHeatBalance)
  walletd_call "$WALLETD_C" cancel_limit_order "{\"order_id\":\"$order_id\",\"stop_only\":false,\"mixin\":2}" >/dev/null ||
    fail "limit order withdraw was refused"
  mine 1 14 "$addr_c"
  wait_synced 1 2
  withdrawn=$(walletd_call "$WALLETD_C" get_limit_orders | jq -r ".orders[] | select(.order_id == \"$order_id\") | .withdrawn")
  expect_equal "order withdrawn" "$withdrawn" true
  heat_after=$heat_before
  for _ in $(seq 1 45); do
    heat_after=$(balance "$WALLETD_C" unlockedHeatBalance)
    [ "$heat_after" -gt "$heat_before" ] && break
    sleep 2
  done
  [ "$heat_after" -gt "$heat_before" ] || fail "withdraw returned no HEAT ($heat_before -> $heat_after)"
  log "withdraw returned $((heat_after - heat_before)) HEAT atoms (proceeds_heat ${filled})"
  assert_identical "after limit order" 1 2

  log "partition: node 1 mines 3 empty blocks alone, node 2 mines 6 blocks carrying a D -> C transfer"
  stop_node 2
  stop_pid "${PIDS[wdD]}"
  mine 1 3 "$addr_c"
  stop_node 1
  stop_pid "${PIDS[wdC]}"
  start_node 2 "$DEAD_P2P"
  start_walletd D "$WALLETD_D" 2
  walletd_call "$WALLETD_D" sendTransaction \
    "{\"transfers\":[{\"address\":\"$addr_c\",\"amount\":10000000}],\"fee\":8000,\"anonymity\":2}" >/dev/null ||
    fail "partition-side transfer was refused"
  mine 2 6 "$addr_c"
  stop_node 2
  start_node 1 "${P2P[2]}"
  start_node 2 "${P2P[1]}"
  wait_for "node 1 reorganisation" 120 grep -q "REORGANIZE SUCCESS" "$WORK/logs/n1.log"
  wait_synced 2 1
  assert_identical "after reorg" 2 1

  log "node 3 syncs from genesis"
  start_node 3 "${P2P[1]}"
  wait_synced 1 3
  assert_identical "node 3 from genesis" 1 2 3

  log "cache delete restart on node 1"
  stop_node 1
  rm -f "$WORK"/data/n1/*blockscache.dat
  start_node 1 "${P2P[2]}"
  wait_for "cache rebuild" 60 grep -q "Rebuilding Cache" "$WORK/logs/n1.log"
  wait_synced 2 1
  assert_identical "after cache rebuild" 2 1 3

  log "mine on after the rebuild"
  mine 2 5 "$addr_c"
  wait_synced 2 1 3
  assert_identical "final" 2 1 3
  log "all scenarios passed"
}

main "$@"
