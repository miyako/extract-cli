#!/bin/sh
set -eu
PARITY=$1
PYTHON=$2
GENERATOR=$3
EXE=$4
T=${TMPDIR:-/tmp}/extract-llama-parity.$$
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT

"$PYTHON" "$GENERATOR" "$T/bpe.gguf" gpt2 gpt-2
"$PARITY" "$T/bpe.gguf"
"$PYTHON" "$GENERATOR" "$T/llama-bpe.gguf" gpt2 llama-bpe
"$PARITY" "$T/llama-bpe.gguf"
"$PYTHON" "$GENERATOR" "$T/llama3.gguf" gpt2 llama3
"$PARITY" "$T/llama3.gguf"
"$PYTHON" "$GENERATOR" "$T/spm.gguf" llama llama-spm spm
"$PARITY" "$T/spm.gguf"
"$PYTHON" "$GENERATOR" "$T/ugm.gguf" t5 t5 ugm
"$PARITY" "$T/ugm.gguf"

printf '日本語。🙂 é https://example.com/a?b=c\n' > "$T/input.txt"
"$EXE" --verbose --to chunks --tokenizer "$T/bpe.gguf" --chunks-as-tokens \
  "$T/input.txt" > "$T/semantic.jsonl" 2> "$T/semantic.err"
grep -q 'tokenizer backend: llama.cpp' "$T/semantic.err"
"$EXE" --to chunks --tokenizer "$T/bpe.gguf" --chunks-shape fixed \
  --max-tokens 8 --pad-reserve 0 --chunks-as-tokens "$T/input.txt" \
  > "$T/fixed.jsonl" 2> "$T/fixed.err"
"$PYTHON" - "$T/semantic.jsonl" "$T/fixed.jsonl" <<'PY'
import json
import sys

for path in sys.argv[1:]:
    with open(path, encoding="utf-8") as stream:
        rows = [json.loads(line) for line in stream]
    assert rows
    assert [row["seq"] for row in rows] == list(range(len(rows)))
    assert all(row["token_count"] == len(row["token_ids"]) for row in rows)
    assert all(row["char_start"] >= 0 and row["char_length"] > 0 for row in rows)
    assert all(row["provenance"] for row in rows)
PY
