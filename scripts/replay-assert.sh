#!/usr/bin/env bash
# usage: replay-assert.sh <fuegod-log> <start-height> <end-height>
set -u
log=$1
start_height=$2
end_height=$3
failure_patterns=("Block verification failed" "from main chain, rejected" "Cache rebuild replay" "PANIC!!!" "failed to remove block on chain switching")

status=0
if [ ! -s "$log" ]; then
  echo "FAIL: log ${log} is missing or empty"
  exit 1
fi

for pattern in "${failure_patterns[@]}"; do
  matches=$(grep -c -F -- "$pattern" "$log" || true)
  if [ "$matches" -gt 0 ]; then
    echo "FAIL: ${matches} log line(s) contain '${pattern}'; first three:"
    grep -F -- "$pattern" "$log" | head -n 3
    status=1
  fi
done

if [ "$end_height" -le "$start_height" ]; then
  echo "FAIL: height did not increase (start ${start_height}, end ${end_height})"
  status=1
fi

echo "reached height ${end_height} (started at ${start_height})"
[ "$status" -eq 0 ] && echo "PASS"
exit "$status"
