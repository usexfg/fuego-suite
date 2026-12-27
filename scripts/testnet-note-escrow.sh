#!/usr/bin/env bash
# usage: testnet-note-escrow.sh [bin-dir]   (default: build/src)
# Three note escrow swaps on a private testnet of two loopback nodes, with a seller and a buyer
# wallet and one note_escrow_live process per party:
#   claim   both parties stay; the buyer claims the notes
#   refund  the buyer is killed once the seller has its key images; the seller refunds
#   crash   the seller is killed (SIGKILL) inside its funding call and started again; the notes
#           are found by their keys, funded once, and claimed by the buyer
# The seller wallet must show exactly one outgoing transaction per swap, both nodes must hold
# every funding and spend, and the buyer must own what its claims paid: the swap amount less
# their network fees. Both nodes must count the 2% protocol fee once for each completed swap and
# nothing for the refunded one.
# The counterparty chain is a shared directory (see note_escrow_live.cpp).
# Env: PORT_BASE (default 33000), KILL_AFTER_MS (default 20), KEEP_WORK=1. Takes about 15 minutes.
set -uo pipefail

BIN=$(cd "${1:-build/src}" && pwd) || exit 1
PARTY="$BIN/test_daemons/note_escrow_live"
PORT_BASE=${PORT_BASE:-33000}
KILL_AFTER_MS=${KILL_AFTER_MS:-20}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/testnet-note-escrow.XXXXXX")
P2P=("" $((PORT_BASE + 808)) $((PORT_BASE + 809)))
RPC=("" $((PORT_BASE + 280)) $((PORT_BASE + 281)))
declare -A WALLET_PORT=([seller]=$((PORT_BASE + 382)) [buyer]=$((PORT_BASE + 383)))
SWAP_AMOUNT=43000000
PROTOCOL_FEE=$((SWAP_AMOUNT / 50))
CLAIM_FEE_CEILING=100000
SPARE_FOR_FEES=3000000
PARTY_SECONDS=2400
# Every note size a 4.3 XFG swap and its fee use. Each needs a full ring of decoys on chain before
# the seller will fund, and coinbases alone pay too few of some sizes.
NOTE_SIZES=(30000000 10000000 3000000 1000000 300000 100000 30000 10000)
RING_DECOYS=8
# The testnet mines a block in seconds where the timelocks count 160 s, so each window gets spare blocks.
SPARE_BLOCKS=120
SHORT_SPARE_BLOCKS=40
WALLET_FILE_PASSWORD=pw
RPC_USER=noteescrow
NOTE_ESCROW_WALLET_PASSWORD=$(head -c 16 /dev/urandom | od -An -tx1 | tr -d " \n")
export NOTE_ESCROW_WALLET_PASSWORD

declare -A PIDS=()

log() { echo "[note-escrow $(date +%T)] $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

stop_pid() {
  kill "$1" 2>/dev/null || return 0
  for _ in $(seq 1 100); do
    kill -0 "$1" 2>/dev/null || return 0
    sleep 0.1
  done
  kill -KILL "$1" 2>/dev/null || true
}

cleanup() {
  local status=$?
  trap - EXIT INT TERM
  local pid
  for pid in "${PIDS[@]}"; do stop_pid "$pid"; done
  if [ "$status" -ne 0 ]; then
    echo "--- failed (exit ${status}); log tails from ${WORK}/logs" >&2
    for f in "$WORK"/logs/*; do [ -f "$f" ] && { echo "=== $f" >&2; tail -n 15 "$f" >&2; }; done
  fi
  if [ -z "${KEEP_WORK:-}" ]; then rm -rf "$WORK"; else echo "work dir kept: $WORK"; fi
  exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

wait_for() {
  local what=$1 seconds=$2
  shift 2
  local deadline=$((SECONDS + seconds))
  until "$@" >/dev/null 2>&1; do
    [ "$SECONDS" -lt "$deadline" ] || fail "timed out after ${seconds}s waiting for ${what}"
    sleep 1
  done
}

node_post() { curl -sf -m 10 "http://127.0.0.1:${RPC[$1]}/$2" -d "${3:-{\}}"; }
node_height() { curl -sf -m 5 "http://127.0.0.1:${RPC[$1]}/getheight" | jq -r '.height // empty'; }
node_has_height() { [ "$(node_height "$1")" -ge "$2" ]; }
nodes_agree() { [ "$(node_height 1)" = "$(node_height 2)" ]; }
node_has_tx() {
  node_post "$1" gettransactions "{\"txs_hashes\":[\"$2\"]}" |
    jq -e '(.txs_as_hex | length) == 1 and (.missed_tx | length) == 0' >/dev/null
}

wallet_rpc() {
  curl -sf -m 30 -u "$RPC_USER:$NOTE_ESCROW_WALLET_PASSWORD" "http://127.0.0.1:${WALLET_PORT[$1]}/json_rpc" \
    -d "{\"jsonrpc\":\"2.0\",\"id\":\"1\",\"method\":\"$2\",\"params\":${3:-"{}"}}"
}
wallet_balance() { wallet_rpc "$1" getbalance | jq -r '.result.available_balance // 0'; }
wallet_has_balance() { [ "$(wallet_balance "$1")" -ge "$2" ]; }
outgoing_transactions() {
  wallet_rpc "$1" get_transfers | jq -r '[.result.transfers[] | select(.output == true) | .transactionHash] | unique | .[]'
}

wallet_lists_sent() { outgoing_transactions "$1" | grep -q "^$2$"; }

start_node() {
  local n=$1 peer=$2
  mkdir -p "$WORK/data/n$n"
  "$BIN/fuegod" --testnet --data-dir "$WORK/data/n$n" --p2p-bind-port "${P2P[$n]}" --rpc-bind-port "${RPC[$n]}" \
    --add-exclusive-node "127.0.0.1:$peer" --allow-local-ip --hide-my-port --no-console \
    --log-file "$WORK/logs/n$n.log" >"$WORK/logs/n$n.out" 2>&1 &
  PIDS[n$n]=$!
  wait_for "node $n RPC" 60 node_height "$n"
}

create_wallet() {
  ( sleep 6; echo exit ) | timeout 60 "$BIN/fire_wallet" --testnet --generate-new-wallet "$WORK/$1" \
    --password "$WALLET_FILE_PASSWORD" --daemon-port "${RPC[1]}" 2>&1 | sed -n 's/^Wallet Address: //p' | head -n 1
}

start_wallet() {
  "$BIN/fire_wallet" --testnet --wallet-file "$WORK/$1" --password "$WALLET_FILE_PASSWORD" --daemon-port "${RPC[1]}" \
    --rpc-bind-port "${WALLET_PORT[$1]}" --rpc-user "$RPC_USER" --rpc-password "$NOTE_ESCROW_WALLET_PASSWORD" \
    >"$WORK/logs/wallet-$1.out" 2>&1 &
  PIDS[wallet-$1]=$!
  wait_for "$1 wallet RPC" 60 wallet_rpc "$1" get_address
}

declare -A SWAP_INDEX=([claim]=0 [refund]=1 [crash]=2)
declare -A START_HEIGHT=()

start_party() {
  local swap=$1 role=$2
  shift 2
  local wallet=seller own=$((PORT_BASE + 500 + SWAP_INDEX[$swap] * 2)) peer=$((PORT_BASE + 501 + SWAP_INDEX[$swap] * 2))
  if [ "$role" = alice ]; then
    wallet=buyer
    local other=$own
    own=$peer
    peer=$other
  fi
  "$PARTY" --role "$role" --swap-id "$swap" --data-dir "$WORK/$swap-$role" --counterparty-dir "$WORK/$swap-chain" \
    --node-port "${RPC[1]}" --wallet-port "${WALLET_PORT[$wallet]}" --wallet-user "$RPC_USER" --listen-port "$own" \
    --peer-port "$peer" --amount "$SWAP_AMOUNT" --start-height "${START_HEIGHT[$swap]}" --seconds "$PARTY_SECONDS" "$@" \
    >>"$WORK/logs/$swap-$role.out" 2>&1 &
  PIDS[$swap-$role]=$!
}

prepare_swap() {
  mkdir -p "$WORK/$1-chain" "$WORK/$1-alice" "$WORK/$1-bob"
  date +%s >"$WORK/$1-chain/started"
  START_HEIGHT[$1]=$(node_height 1)
}

party_reported() { grep -Eq "$3" "$WORK/logs/$1-$2.out"; }
final_field() { sed -n "s/^FINAL .* $3=\([0-9a-f,]*\).*/\1/p" "$WORK/logs/$1-$2.out" | tail -n 1; }

# Every epoch's collected AuntPoL fees as this node counted them, the running one included.
# The closed epochs are read from the node log: get_epoch_history leaves out the newest one and
# keeps only the last ten. Mining must have stopped, so no epoch closes between the two reads.
node_auntpol_fees() {
  local closed running
  closed=$(sed -n 's/.*=== Epoch \([0-9]*\) Report ===.* swapFees=\([0-9]*\) .*/\1 \2/p' "$WORK/logs/n$1.log" |
    awk '{ fees[$1] = $2 } END { for (epoch in fees) sum += fees[epoch]; printf "%d\n", sum }') || return 1
  running=$(node_post "$1" get_fee_pool_info | jq -r '.current_epoch_auntpol_fees') || return 1
  echo $((closed + running))
}

has_ring_decoys() {
  node_post 1 getrandom_outs_json "{\"amount\":$1,\"count\":$RING_DECOYS}" | jq -e ".outs | length >= $RING_DECOYS" >/dev/null
}

every_note_size_has_decoys() {
  local size
  for size in "${NOTE_SIZES[@]}"; do has_ring_decoys "$size" || return 1; done
}

# The seller pays itself the sizes that are still short of a ring.
make_missing_decoys() {
  local seller=$1 size destinations seeded
  local -a missing=()
  for size in "${NOTE_SIZES[@]}"; do has_ring_decoys "$size" || missing+=("$size"); done
  [ "${#missing[@]}" -gt 0 ] || return 0
  log "the seller makes decoys of note sizes ${missing[*]}"
  destinations=$(printf '%s\n' "${missing[@]}" | jq -cs --arg address "$seller" --argjson count "$RING_DECOYS" \
    '[.[] as $amount | range($count) | {address: $address, amount: $amount}]')
  seeded=$(wallet_rpc seller transfer "{\"destinations\":$destinations,\"fee\":0,\"mixin\":8}" | jq -r '.result.tx_hash // empty')
  [ -n "$seeded" ] || fail "the seller wallet does not send the decoys"
  wait_for "a ring of decoys for every note size" 600 every_note_size_has_decoys
  wait_for "the seller wallet to list its decoy transaction" 300 wallet_lists_sent seller "$seeded"
  wait_for "the seller's coins" 300 wallet_has_balance seller $((SWAP_AMOUNT * 3 + SPARE_FOR_FEES))
}

# The claims of a completed swap, the fee transaction both parties report, and the amounts.
expect_spends() {
  local swap=$1 claims fee spent received id count=0
  claims=$(final_field "$swap" alice claims)
  fee=$(final_field "$swap" alice fee)
  spent=$(final_field "$swap" alice spent)
  received=$(final_field "$swap" alice received)
  [ -n "$claims" ] && [ -n "$fee" ] || fail "$swap: the buyer reports no claims or no fee"
  [ "$fee" = "$(final_field "$swap" bob fee)" ] || fail "$swap: the parties report different fee transactions"
  for id in ${claims//,/ } "$fee"; do expect_on_both_nodes "$swap" "$id"; done
  for id in ${claims//,/ }; do count=$((count + 1)); done
  [ "$count" -gt 1 ] || fail "$swap: the notes were claimed in one transaction"
  [ "$spent" -eq "$SWAP_AMOUNT" ] || fail "$swap: the claims spend $spent of $SWAP_AMOUNT"
  [ "$received" -lt "$SWAP_AMOUNT" ] && [ "$received" -ge $((SWAP_AMOUNT - count * CLAIM_FEE_CEILING)) ] ||
    fail "$swap: the buyer receives $received, which is not $SWAP_AMOUNT less the claim fees"
  CLAIMED_TOTAL=$((CLAIMED_TOTAL + received))
}

expect_final() {
  local swap=$1 role=$2 state=$3
  wait "${PIDS[$swap-$role]}" || fail "$swap: $role did not finish"
  unset "PIDS[$swap-$role]"
  party_reported "$swap" "$role" "^FINAL $state " || fail "$swap: $role did not end in $state"
  log "$swap: $role ends in $state"
}

expect_on_both_nodes() {
  local n
  for n in 1 2; do node_has_tx "$n" "$2" || fail "$1: node $n lacks $2"; done
}

main() {
  mkdir -p "$WORK/logs"
  log "work dir $WORK"
  [ -x "$PARTY" ] || fail "missing $PARTY"
  start_node 1 "${P2P[2]}"
  start_node 2 "${P2P[1]}"
  local seller buyer
  seller=$(create_wallet seller)
  buyer=$(create_wallet buyer)
  [ -n "$seller" ] && [ -n "$buyer" ] || fail "no wallet addresses"

  log "mine to the seller past v11 (height 30) until the difficulty has settled"
  node_post 1 start_mining "{\"miner_address\":\"$seller\",\"threads_count\":2}" >/dev/null || fail "mining does not start"
  wait_for "height 180" 900 node_has_height 1 180
  start_wallet seller
  start_wallet buyer
  wait_for "the seller's coins" 180 wallet_has_balance seller $((SWAP_AMOUNT * 3 + SPARE_FOR_FEES))

  make_missing_decoys "$seller"
  local sent_before
  sent_before=$(outgoing_transactions seller | sort)

  local swap
  for swap in claim refund crash; do prepare_swap "$swap"; done
  start_party claim alice --spare-blocks "$SPARE_BLOCKS"
  start_party claim bob --spare-blocks "$SPARE_BLOCKS"
  start_party refund alice --short-window yes --spare-blocks "$SHORT_SPARE_BLOCKS"
  start_party refund bob --short-window yes --spare-blocks "$SHORT_SPARE_BLOCKS"
  start_party crash alice --spare-blocks "$SPARE_BLOCKS"
  start_party crash bob --spare-blocks "$SPARE_BLOCKS" --kill-after-intent-ms "$KILL_AFTER_MS"

  wait_for "the refund seller's funding" 300 party_reported refund bob "attempt=[1-9]"
  kill -KILL "${PIDS[refund-alice]}"
  unset "PIDS[refund-alice]"
  log "refund: the buyer is gone"

  wait "${PIDS[crash-bob]}"
  [ $? -eq 137 ] || fail "crash: the seller was not killed inside its funding call"
  jq -e '.. | .fundingAttemptHeight? // empty | . > 0' "$WORK/crash-bob/swaps/crash.json" >/dev/null || fail "crash: the intent is not on disk"
  jq -e --arg none "$(printf '0%.0s' $(seq 64))" '.escrowTxHash == $none' "$WORK/crash-bob/swaps/crash.json" >/dev/null ||
    fail "crash: the seller already knew its funding transaction; lower KILL_AFTER_MS"
  log "crash: the seller died with its intent on disk and no transaction id; start it again"
  start_party crash bob --spare-blocks "$SPARE_BLOCKS"

  expect_final claim alice ADAPTOR_XFG_SPENT
  expect_final claim bob ADAPTOR_XFG_SPENT
  expect_final crash alice ADAPTOR_XFG_SPENT
  expect_final crash bob ADAPTOR_XFG_SPENT
  expect_final refund bob ADAPTOR_REFUNDED

  wait_for "node 2 to follow node 1" 120 nodes_agree
  local funding
  local -a fundings=()
  for swap in claim refund crash; do
    funding=$(final_field "$swap" bob funding)
    [ -n "$funding" ] || fail "$swap: no funding transaction reported"
    fundings+=("$funding")
    expect_on_both_nodes "$swap" "$funding"
  done
  CLAIMED_TOTAL=0
  expect_spends claim
  expect_spends crash
  expect_on_both_nodes refund "$(final_field refund bob refund)"
  [ "$(printf '%s\n' "${fundings[@]}" | sort)" = "$(comm -13 <(echo "$sent_before") <(outgoing_transactions seller | sort))" ] ||
    fail "the seller wallet sent something other than one funding per swap"
  wait_for "the buyer to own both claims" 180 wallet_has_balance buyer "$CLAIMED_TOTAL"
  [ "$(wallet_balance buyer)" -eq "$CLAIMED_TOTAL" ] || fail "the buyer owns something other than what the claims paid"
  node_post 1 stop_mining >/dev/null || fail "mining does not stop"
  wait_for "node 2 to stop at node 1's height" 120 nodes_agree
  local n counted
  for n in 1 2; do
    counted=$(node_auntpol_fees "$n") || fail "node $n does not report its AuntPoL fees"
    [ "$counted" -eq $((PROTOCOL_FEE * 2)) ] ||
      fail "node $n counted $counted AuntPoL fees; two completed swaps pay $((PROTOCOL_FEE * 2))"
  done
  log "both nodes counted $((PROTOCOL_FEE * 2)) AuntPoL fees: 2% of each completed swap, nothing for the refund"
  log "PASS: claim, refund and crash"
}

main "$@"
