#!/usr/bin/env bash
set -u
cd "$(git rev-parse --show-toplevel)"
test_dirs=$(find tests src -type d -name tests -o -type d -path 'tests' | sort -u)
offenders=$(grep -rnE '^[[:space:]]*#[[:space:]]*define[[:space:]]+(private|protected)[[:space:]]+public\b' $test_dirs)
if [ -n "$offenders" ]; then
  echo "$offenders"
  echo "error: tests must not redefine private or protected as public" >&2
  exit 1
fi
