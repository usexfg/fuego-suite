#!/usr/bin/env bash
# Two fuego testnet daemons, one wallet RPC per party, mining until swaps are active.
#   scripts/swap-e2e/xfg-net.sh <bindir> <workdir> up
# Writes <workdir>/xfg.env with ports and addresses for the swap drivers.
set -euo pipefail

bindir="$1"; workdir="$2"; action="$3"
mkdir -p "$workdir"
workdir="$(cd "$workdir" && pwd)"
bindir="$(cd "$bindir" && pwd)"

ALICE_NODE_RPC=28281; ALICE_NODE_P2P=29810
BOB_NODE_RPC=28282;   BOB_NODE_P2P=29811
ALICE_WALLET_RPC=18071; BOB_WALLET_RPC=18072
PASSWORD=swap-e2e
MIN_HEIGHT="${MIN_HEIGHT:-60}"

node_rpc() {  # <port> <method> [params-json]
  curl -fsS -m 10 -X POST "http://127.0.0.1:$1/json_rpc" -H 'Content-Type: application/json' \
    -d "{\"jsonrpc\":\"2.0\",\"id\":\"0\",\"method\":\"$2\",\"params\":${3:-{\}}}"
}
wallet_rpc() {
  curl -fsS -m 30 -X POST "http://127.0.0.1:$1/json_rpc" -H 'Content-Type: application/json' \
    -d "{\"jsonrpc\":\"2.0\",\"id\":\"0\",\"method\":\"$2\",\"params\":${3:-{\}}}"
}
node_height() { node_rpc "$1" getblockcount | sed -E 's/.*"count": *([0-9]+).*/\1/'; }

height_at_least() { [ "$(node_height "$1")" -ge "$2" ]; }

wait_for() {  # <what> <tries> <command...>
  local what="$1" tries="$2"; shift 2
  for _ in $(seq 1 "$tries"); do "$@" >/dev/null 2>&1 && return 0; sleep 1; done
  echo "timed out waiting for $what" >&2; return 1
}

make_wallet() {  # <name> <node-rpc-port>
  local name="$1" port="$2"
  "$bindir/fire_wallet" --testnet --generate-new-wallet "$workdir/$name" --password "$PASSWORD" \
    --daemon-port "$port" --command exit >"$workdir/$name-create.log" 2>&1 || true
  test -s "$workdir/$name.address" || { cat "$workdir/$name-create.log" >&2; return 1; }
}

start_node() {  # <name> <rpc> <p2p> <peer-p2p> <mine-address|''>
  local name="$1" rpc="$2" p2p="$3" peer="$4" mine="$5"
  mkdir -p "$workdir/$name-data"
  local args=(--data-dir "$workdir/$name-data" --rpc-bind-ip 127.0.0.1 --rpc-bind-port "$rpc"
              --p2p-bind-ip 127.0.0.1 --p2p-bind-port "$p2p" --allow-local-ip --hide-my-port
              --log-file "$workdir/$name-node.log" --log-level 2 --no-console)
  [ -n "$peer" ] && args+=(--add-exclusive-node "127.0.0.1:$peer")
  [ -n "$mine" ] && args+=(--start-mining "$mine" --mining-threads 2)
  "$bindir/testnetd" "${args[@]}" >"$workdir/$name-node.stdout" 2>&1 &
  echo $! >"$workdir/$name-node.pid"
  wait_for "$name node RPC" 60 node_rpc "$rpc" getblockcount
}

start_wallet_rpc() {  # <name> <wallet-rpc-port> <node-rpc-port>
  local name="$1" wport="$2" nport="$3"
  "$bindir/fire_wallet" --testnet --wallet-file "$workdir/$name" --password "$PASSWORD" \
    --daemon-address "127.0.0.1:$nport" --rpc-bind-port "$wport" \
    >"$workdir/$name-wallet.log" 2>&1 &
  echo $! >"$workdir/$name-wallet.pid"
  wait_for "$name wallet RPC" 60 wallet_rpc "$wport" getbalance
}

up() {
  make_wallet alice "$ALICE_NODE_RPC"
  make_wallet bob "$BOB_NODE_RPC"
  local alice_addr bob_addr
  alice_addr="$(tr -d '[:space:]' <"$workdir/alice.address")"
  bob_addr="$(tr -d '[:space:]' <"$workdir/bob.address")"
  start_node alice "$ALICE_NODE_RPC" "$ALICE_NODE_P2P" "" "$alice_addr"
  start_node bob "$BOB_NODE_RPC" "$BOB_NODE_P2P" "$ALICE_NODE_P2P" "$bob_addr"
  wait_for "height >= $MIN_HEIGHT" 900 height_at_least "$ALICE_NODE_RPC" "$MIN_HEIGHT"
  start_wallet_rpc alice "$ALICE_WALLET_RPC" "$ALICE_NODE_RPC"
  start_wallet_rpc bob "$BOB_WALLET_RPC" "$BOB_NODE_RPC"
  cat >"$workdir/xfg.env" <<ENV
ALICE_NODE_RPC=$ALICE_NODE_RPC
BOB_NODE_RPC=$BOB_NODE_RPC
ALICE_WALLET_RPC=$ALICE_WALLET_RPC
BOB_WALLET_RPC=$BOB_WALLET_RPC
ALICE_ADDRESS=$alice_addr
BOB_ADDRESS=$bob_addr
ENV
}

case "$action" in
  up) up ;;
  *) echo "usage: $0 <bindir> <workdir> up" >&2; exit 2 ;;
esac
