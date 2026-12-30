#!/usr/bin/env bash
# usage: testnet-note-swap.sh [build-dir]   (default: build)
# Three note swaps on a private testnet of two loopback nodes, with a seller and a buyer wallet
# and one swap_note_swapd process per party:
#   claim   both parties stay; the buyer claims the notes
#   refund  the buyer is killed once the seller has funded; the seller refunds at the refund height
#   crash   the seller is killed (SIGKILL) inside its funding call and started again
# Must hold: one escrow funding and one fee funding per swap in the seller's wallet; every swap note
# claimed by its own transaction, all fee notes spent by one; both nodes hold every funding, claim,
# refund and fee transaction; the buyer owns the swap amount less the network fees of its claims;
# both nodes count the 2% protocol fee once for each completed swap and nothing for the refunded one.
# The counterparty chain is a file per swap (tests/SwapE2E/ScriptedChain.h).
# Needs jq and curl. Env: PORT_BASE (default 22000, below the ephemeral ports), SETTLE_HEIGHT (120), MINING_THREADS (4),
# KILL_AFTER_MS (20), SWAP_SECONDS (3600), KEEP_WORK=1.
set -uo pipefail

BUILD=$(cd "${1:-build}" && pwd) || exit 1
NODE="$BUILD/src/fuegod"
WALLET="$BUILD/src/fire_wallet"
PARTY=$(find "$BUILD" -type f -name swap_note_swapd -perm -u+x | head -n 1)
PORT_BASE=${PORT_BASE:-22000}
SETTLE_HEIGHT=${SETTLE_HEIGHT:-120}
MINING_THREADS=${MINING_THREADS:-4}
KILL_AFTER_MS=${KILL_AFTER_MS:-20}
SWAP_SECONDS=${SWAP_SECONDS:-3600}
WORK=$(mktemp -d "${TMPDIR:-/tmp}/testnet-note-swap.XXXXXX") || exit 1
[ -n "$WORK" ] && [ -d "$WORK" ] || { echo "FAIL: no work directory" >&2; exit 1; }
P2P=("" $((PORT_BASE + 808)) $((PORT_BASE + 809)))
RPC=("" $((PORT_BASE + 280)) $((PORT_BASE + 281)))
declare -A WALLET_PORT=([seller]=$((PORT_BASE + 382)) [buyer]=$((PORT_BASE + 383)))
SWAP_AMOUNT=43000000
PROTOCOL_FEE=$((SWAP_AMOUNT / 50))
CLAIM_FEE_CEILING=100000
SPARE_FOR_FEES=3000000
# Every note size a 4.3 XFG swap and its fee use. Each needs a full ring of decoys on chain before
# the seller will fund, and coinbases alone pay too few of some sizes.
NOTE_SIZES=(30000000 10000000 3000000 1000000 300000 100000 30000 10000)
RING_DECOYS=8
STATE_CLAIMED=15
STATE_REFUNDED=16
WALLET_FILE_PASSWORD=pw
RPC_USER=noteswap
RPC_PASSWORD=$(head -c 16 /dev/urandom | od -An -tx1 | tr -d " \n")
NO_HASH=$(printf '0%.0s' $(seq 64))

declare -A SWAP_ID=([claim]=$(printf '1%.0s' $(seq 64)) [refund]=$(printf '2%.0s' $(seq 64)) [crash]=$(printf '3%.0s' $(seq 64)))
declare -A SWAP_INDEX=([claim]=0 [refund]=1 [crash]=2)
declare -A PIDS=()

log() { echo "[note-swap $(date +%T) +${SECONDS}s] $*"; }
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
  [ -n "${WORK:-}" ] || exit "$status"
  if [ "$status" -ne 0 ]; then
    echo "--- failed (exit ${status}); log tails from ${WORK}/logs" >&2
    for f in "$WORK"/logs/*.out; do [ -f "$f" ] && { echo "=== $f" >&2; tail -n 15 "$f" >&2; }; done
  fi
  if [ -z "${KEEP_WORK:-}" ]; then rm -rf "$WORK"; else echo "work dir kept: $WORK"; fi
  log "run time ${SECONDS}s"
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

last_line() { grep -v '^[[:space:]]*$' "$1" | tail -n 1; }

# Waits for a process just started to answer, and gives up at once if it ends.
wait_for_start() {
  local name=$1 log=$WORK/logs/$1.out deadline=$((SECONDS + 60))
  shift
  until "$@" >/dev/null 2>&1; do
    kill -0 "${PIDS[$name]}" 2>/dev/null || fail "$name ended: $(last_line "$log")"
    [ "$SECONDS" -lt "$deadline" ] || fail "$name does not answer: $(last_line "$log")"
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
paid_out_by() {
  node_post 1 json_rpc "{\"jsonrpc\":\"2.0\",\"id\":\"1\",\"method\":\"f_transaction_json\",\"params\":{\"hash\":\"$1\"}}" |
    jq -er '.result.txDetails.amount_out'
}

wallet_rpc() {
  curl -sf -m 30 -u "$RPC_USER:$RPC_PASSWORD" "http://127.0.0.1:${WALLET_PORT[$1]}/json_rpc" \
    -d "{\"jsonrpc\":\"2.0\",\"id\":\"1\",\"method\":\"$2\",\"params\":${3:-"{}"}}"
}
wallet_balance() { wallet_rpc "$1" getbalance | jq -r '.result.available_balance // 0'; }
wallet_has_balance() { [ "$(wallet_balance "$1")" -ge "$2" ]; }
outgoing_transactions() {
  wallet_rpc "$1" get_transfers | jq -r '[.result.transfers[] | select(.output == true) | .transactionHash] | unique | .[]'
}
wallet_lists_sent() { outgoing_transactions "$1" | grep -q "^$2$"; }
wallet_sent_something_new() { [ -n "$(comm -13 <(echo "$1") <(outgoing_transactions seller | sort))" ]; }

start_node() {
  local n=$1 peer=$2
  mkdir -p "$WORK/data/n$n"
  "$NODE" --testnet --data-dir "$WORK/data/n$n" --p2p-bind-port "${P2P[$n]}" --rpc-bind-port "${RPC[$n]}" \
    --add-exclusive-node "127.0.0.1:$peer" --allow-local-ip --hide-my-port --no-console \
    --log-file "$WORK/logs/n$n.log" >"$WORK/logs/n$n.out" 2>&1 &
  PIDS[n$n]=$!
  wait_for_start "n$n" node_height "$n"
}

create_wallet() {
  ( sleep 6; echo exit ) | timeout 60 "$WALLET" --testnet --generate-new-wallet "$WORK/$1" \
    --password "$WALLET_FILE_PASSWORD" --daemon-port "${RPC[1]}" 2>&1 | sed -n 's/^Wallet Address: //p' | head -n 1
}

start_wallet() {
  "$WALLET" --testnet --wallet-file "$WORK/$1" --password "$WALLET_FILE_PASSWORD" --daemon-port "${RPC[1]}" \
    --rpc-bind-port "${WALLET_PORT[$1]}" --rpc-user "$RPC_USER" --rpc-password "$RPC_PASSWORD" \
    >"$WORK/logs/wallet-$1.out" 2>&1 &
  PIDS[wallet-$1]=$!
  wait_for_start "wallet-$1" wallet_rpc "$1" get_address
}

buyer_port() { echo $((PORT_BASE + 500 + SWAP_INDEX[$1] * 2)); }
seller_port() { echo $((PORT_BASE + 501 + SWAP_INDEX[$1] * 2)); }

create_swap() {
  local swap=$1 refund_height=$2 counter_seconds=$3
  mkdir -p "$WORK/$swap-alice" "$WORK/$swap-bob"
  "$PARTY" create "${SWAP_ID[$swap]}" "$SWAP_AMOUNT" "$refund_height" "$counter_seconds" \
    "$WORK/$swap-alice" "$(buyer_port "$swap")" "$WORK/$swap-bob" "$(seller_port "$swap")" ||
    fail "$swap: the records are not written"
}

start_party() {
  local swap=$1 role=$2 wallet=seller own secret public
  own=$(seller_port "$swap")
  if [ "$role" = alice ]; then
    wallet=buyer
    own=$(buyer_port "$swap")
  fi
  read -r secret public <"$WORK/$swap-$role/maker.keys"
  "$PARTY" "${RPC[1]}" "$WORK/$swap-$role" "${WALLET_PORT[$wallet]}" "$own" "$RPC_USER" "$RPC_PASSWORD" \
    "$secret" "$public" "$WORK/$swap-chain" >>"$WORK/logs/$swap-$role.out" 2>&1 &
  PIDS[$swap-$role]=$!
  sleep 0.2
  kill -0 "${PIDS[$swap-$role]}" 2>/dev/null || fail "$swap: $role ended: $(last_line "$WORK/logs/$swap-$role.out")"
}

kill_party() {
  kill -KILL "${PIDS[$1-$2]}" || fail "$1: $2 had already ended"
  wait "${PIDS[$1-$2]}" 2>/dev/null
  unset "PIDS[$1-$2]"
}

record() {
  local file="$WORK/$1-$2/swaps/${SWAP_ID[$1]}.json"
  [ -f "$file" ] || file="$WORK/$1-$2/archive/${SWAP_ID[$1]}.json"
  jq -er "$3" "$file" 2>/dev/null
}
in_state() { [ "$(record "$1" "$2" .state)" = "$3" ]; }
is_tx_hash() { [[ $1 =~ ^[0-9a-f]{64}$ ]] && [ "$1" != "$NO_HASH" ]; }
has_funded_both() {
  is_tx_hash "$(record "$1" bob .escrowTxHash)" && is_tx_hash "$(record "$1" bob .noteEscrow.feeFundingTxHash)"
}

finishes_in() {
  local swap=$1 role=$2 state=$3
  local deadline=$((SECONDS + SWAP_SECONDS))
  until in_state "$swap" "$role" "$state"; do
    kill -0 "${PIDS[$swap-$role]}" 2>/dev/null || fail "$swap: $role stopped in state $(record "$swap" "$role" .state): $(last_line "$WORK/logs/$swap-$role.out")"
    [ "$SECONDS" -lt "$deadline" ] ||
      fail "$swap: $role is in state $(record "$swap" "$role" .state), not $state, at height $(node_height 1)"
    sleep 2
  done
  log "$swap: $role ends in state $state at height $(node_height 1)"
}

expect_funded() {
  local swap=$1 refusal deadline=$((SECONDS + 600))
  until has_funded_both "$swap"; do
    refusal=$(grep -o 'not funding: .*' "$WORK/logs/$swap-bob.out" | tail -n 1)
    [[ $refusal != *"not enough time"* && $refusal != *"too few blocks"* ]] && [ "$SECONDS" -lt "$deadline" ] ||
      fail "$swap: the seller has not funded; ${refusal:-it logged no refusal}"
    sleep 1
  done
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

expect_on_both_nodes() {
  local n
  for n in 1 2; do wait_for "node $n to hold $1 $2" 60 node_has_tx "$n" "$2"; done
}

spend_ids() { record "$1" "$2" ".noteEscrow.notes[] | select(.fee == $3) | .spendTxId" | grep -v '^$' | sort -u; }

# Every swap note of a completed swap is claimed by its own transaction and all fee notes by one
# other, which both parties hold; both nodes hold each of them.
expect_claims() {
  local swap=$1 ids claims fees id spent received=0 paid count
  claims=$(spend_ids "$swap" alice 0) || fail "$swap: the buyer has no claims"
  fees=$(spend_ids "$swap" alice 1) || fail "$swap: the buyer has no fee transaction"
  [ "$(spend_ids "$swap" bob 1)" = "$fees" ] || fail "$swap: the parties hold different fee transactions"
  count=$(record "$swap" alice '[.noteEscrow.notes[] | select(.fee == 0)] | length')
  [ "$(echo "$claims" | wc -l)" -eq "$count" ] || fail "$swap: $count swap notes have $(echo "$claims" | wc -l) claim transactions"
  [ "$(echo "$fees" | wc -l)" -eq 1 ] || fail "$swap: the fee notes are spent by $(echo "$fees" | wc -l) transactions"
  ! grep -qxF "$fees" <<<"$claims" || fail "$swap: the fee transaction also claims a swap note"
  for id in $claims $fees; do expect_on_both_nodes "$swap claim" "$id"; done
  spent=$(record "$swap" alice '[.noteEscrow.notes[] | select(.fee == 0) | .amount | tonumber] | add')
  for id in $claims; do
    paid=$(paid_out_by "$id") || fail "$swap: node 1 does not describe $id"
    received=$((received + paid))
  done
  [ "$count" -gt 1 ] || fail "$swap: the swap amount is one note"
  [ "$spent" -eq "$SWAP_AMOUNT" ] || fail "$swap: the claims spend $spent of $SWAP_AMOUNT"
  [ "$received" -lt "$SWAP_AMOUNT" ] && [ "$received" -ge $((SWAP_AMOUNT - count * CLAIM_FEE_CEILING)) ] ||
    fail "$swap: the buyer receives $received, which is not $SWAP_AMOUNT less the claim fees"
  CLAIMED_TOTAL=$((CLAIMED_TOTAL + received))
  log "$swap: $count swap notes in $count claims and one fee transaction; the buyer receives $received"
}

# Every epoch's collected AuntPoL fees as this node counted them, the running one included.
# The closed epochs are read from the node log: get_epoch_history keeps only the last ten.
# Mining must have stopped, so no epoch closes between the two reads.
node_auntpol_fees() {
  local closed running
  closed=$(sed -n 's/.*=== Epoch \([0-9]*\) Report ===.* swapFees=\([0-9]*\) .*/\1 \2/p' "$WORK/logs/n$1.log" |
    awk '{ fees[$1] = $2 } END { for (epoch in fees) sum += fees[epoch]; printf "%d\n", sum }') || return 1
  running=$(node_post "$1" get_fee_pool_info | jq -er '.current_epoch_auntpol_fees') || return 1
  echo $((closed + running))
}

main() {
  mkdir -p "$WORK/logs"
  log "work dir $WORK"
  local tool
  for tool in "$NODE" "$WALLET" "$PARTY"; do [ -x "$tool" ] || fail "missing $tool"; done
  start_node 1 "${P2P[2]}"
  start_node 2 "${P2P[1]}"
  local seller buyer
  seller=$(create_wallet seller)
  buyer=$(create_wallet buyer)
  [ -n "$seller" ] && [ -n "$buyer" ] || fail "no wallet addresses"

  log "mine to the seller to height $SETTLE_HEIGHT"
  node_post 1 start_mining "{\"miner_address\":\"$seller\",\"threads_count\":$MINING_THREADS}" >/dev/null || fail "mining does not start"
  wait_for "height $SETTLE_HEIGHT" 1800 node_has_height 1 "$SETTLE_HEIGHT"
  start_wallet seller
  start_wallet buyer
  wait_for "the seller's coins" 600 wallet_has_balance seller $((SWAP_AMOUNT * 3 + SPARE_FOR_FEES))

  make_missing_decoys "$seller"
  local sent_before height
  sent_before=$(outgoing_transactions seller | sort)
  height=$(node_height 1)
  log "swaps start at height $height"
  create_swap crash $((height + 260)) 30000

  start_party crash alice
  start_party crash bob
  local intent="$WORK/crash-bob/swaps/${SWAP_ID[crash]}.json" deadline=$((SECONDS + 600))
  until grep -Eq '"fundingIntentHeight": ?[1-9]' "$intent" 2>/dev/null; do
    [ "$SECONDS" -lt "$deadline" ] || fail "crash: the seller never set out to fund"
  done
  sleep "$(printf '0.%03d' "$KILL_AFTER_MS")"
  kill_party crash bob
  [ "$(record crash bob .escrowTxHash)" = "$NO_HASH" ] ||
    fail "crash: the seller already knew its funding transaction; lower KILL_AFTER_MS"
  wait_for "the seller wallet to send the interrupted funding (raise KILL_AFTER_MS)" 120 \
    wallet_sent_something_new "$sent_before"
  log "crash: the seller died with its intent on disk and no transaction id; start it again"
  start_party crash bob

  # Created only now: the crash phase mines on, and a seller refuses to fund a short window.
  height=$(node_height 1)
  create_swap claim $((height + 260)) 30000
  create_swap refund $((height + 260)) 30000

  local swap role
  for swap in claim refund; do
    for role in alice bob; do start_party "$swap" "$role"; done
  done
  expect_funded refund
  kill_party refund alice
  log "refund: the buyer is gone"

  for swap in claim crash; do
    for role in alice bob; do finishes_in "$swap" "$role" "$STATE_CLAIMED"; done
  done
  finishes_in refund bob "$STATE_REFUNDED"

  CLAIMED_TOTAL=0
  expect_claims claim
  expect_claims crash
  expect_on_both_nodes "refund" "$(record refund bob .escrowRefundTxId)"
  wait_for "the buyer to own both claims" 600 wallet_has_balance buyer "$CLAIMED_TOTAL"
  node_post 1 stop_mining >/dev/null || fail "mining does not stop"
  wait_for "node 2 to stop at node 1's height" 120 nodes_agree

  local n counted
  for n in 1 2; do
    counted=$(node_auntpol_fees "$n") || fail "node $n does not report its AuntPoL fees"
    [ "$counted" -eq $((PROTOCOL_FEE * 2)) ] ||
      fail "node $n counted $counted AuntPoL fees; two completed swaps pay $((PROTOCOL_FEE * 2))"
  done
  log "both nodes counted $((PROTOCOL_FEE * 2)) AuntPoL fees: 2% of each completed swap, nothing for the refund"

  local funding
  local -a fundings=()
  for swap in claim refund crash; do
    for funding in "$(record "$swap" bob .escrowTxHash)" "$(record "$swap" bob .noteEscrow.feeFundingTxHash)"; do
      expect_on_both_nodes "$swap funding" "$funding"
      fundings+=("$funding")
    done
  done
  [ "$(printf '%s\n' "${fundings[@]}" | sort)" = "$(comm -13 <(echo "$sent_before") <(outgoing_transactions seller | sort))" ] ||
    fail "the seller wallet sent something other than one escrow and one fee funding per swap"
  [ "$(wallet_balance buyer)" -eq "$CLAIMED_TOTAL" ] || fail "the buyer owns something other than what the claims paid"
  log "PASS: claim, refund and crash"
}

main "$@"
