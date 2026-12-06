#!/bin/sh
# Golden-output tests: every corpus file through every writer.
# usage: sh test/golden.sh path/to/extract       (UPDATE=1 to regenerate)
set -u
EXE=$1
DIR=$(cd "$(dirname "$0")" && pwd)
TMP=${TMPDIR:-/tmp}/extract-golden.$$
mkdir -p "$TMP" "$DIR/golden"
trap 'rm -rf "$TMP"' EXIT
fail=0
count=0
for src in "$DIR"/corpus/*; do
  name=$(basename "$src")
  for fmt in md json text html; do
    case $fmt in text) ext=txt ;; *) ext=$fmt ;; esac
    want="$DIR/golden/$name.$ext"
    got="$TMP/$name.$ext"
    if ! "$EXE" --to "$fmt" --output-file "$got" "$src"; then
      echo "FAIL $name --to $fmt: extract exited non-zero"
      fail=$((fail + 1))
      continue
    fi
    count=$((count + 1))
    if [ "${UPDATE:-0}" = 1 ]; then
      cp "$got" "$want"
    elif ! cmp -s "$got" "$want"; then
      echo "FAIL $name --to $fmt"
      diff -u "$want" "$got" | head -40
      fail=$((fail + 1))
    fi
  done
done
if [ "$fail" -ne 0 ]; then
  echo "golden: $fail failure(s)"
  exit 1
fi
echo "golden: $count outputs match"
