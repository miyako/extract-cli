#!/bin/sh
# Command-line behaviour: exit codes, output layout, filters, reports.
# usage: sh test/cli.sh path/to/extract
set -u
EXE=$1
DIR=$(cd "$(dirname "$0")" && pwd)
C=$DIR/corpus
T=${TMPDIR:-/tmp}/extract-cli.$$
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
fail=0
pass=0

ok() { pass=$((pass + 1)); }
bad() { echo "FAIL: $1"; fail=$((fail + 1)); }
expect_rc() { # expected_rc description command...
  want=$1; what=$2; shift 2
  "$@" >"$T/out" 2>"$T/err"
  rc=$?
  if [ "$rc" -eq "$want" ]; then ok; else bad "$what: exit $rc, want $want"; cat "$T/err"; fi
}

expect_rc 0 "help" "$EXE" --help
expect_rc 0 "version" "$EXE" --version
grep -q '^extract ' "$T/out" && ok || bad "version text"
expect_rc 0 "formats" "$EXE" formats
grep -q '^  md ' "$T/out" && ok || bad "formats lists md"
grep -q '^  yaml ' "$T/out" && ok || bad "formats lists yaml"
grep -q '^  doctags ' "$T/out" && ok || bad "formats lists doctags"
if [ "${EXTRACT_TEST_NO_GGUF:-0}" = "1" ]; then
  if grep -q '^  chunks ' "$T/out"; then bad "formats must omit chunks"; else ok; fi
else
  grep -q '^  chunks ' "$T/out" && ok || bad "formats lists chunks"
fi
expect_rc 2 "no sources" "$EXE"
expect_rc 2 "unknown option" "$EXE" --bogus "$C/crlf.txt"
expect_rc 2 "unknown --to" "$EXE" --to nope "$C/crlf.txt"
if [ "${EXTRACT_TEST_NO_GGUF:-0}" = "1" ]; then
  expect_rc 2 "chunks unavailable" "$EXE" --to chunks "$C/crlf.txt"
  grep -q 'this build has no GGUF support' "$T/err" && ok || bad "disabled GGUF message"
  expect_rc 2 "tokenizer unavailable" "$EXE" --tokenizer dummy "$C/crlf.txt"
  "$EXE" --help >"$T/out"
  if grep -q -- '--tokenizer' "$T/out"; then bad "help advertises GGUF"; else ok; fi
else
  expect_rc 3 "chunks requires tokenizer" "$EXE" --to chunks "$C/crlf.txt"
  grep -q 'E_TOKENIZER.*requires --tokenizer' "$T/err" && ok || bad "missing chunks tokenizer message"
fi
expect_rc 2 "several formats need --output" "$EXE" --to md --to json "$C/crlf.txt"
expect_rc 2 "--output-file with two sources" "$EXE" --output-file "$T/x" "$C/crlf.txt" "$C/cp1252.txt"
expect_rc 1 "missing file" "$EXE" "$T/does-not-exist.txt"
grep -q 'E_IO' "$T/err" && ok || bad "missing file reports E_IO"

# stdin
printf '# From stdin\n' | "$EXE" --from md - >"$T/out" 2>&1 || bad "stdin rc"
printf '# From stdin\n' | "$EXE" - >"$T/out" 2>&1 && grep -q '^# From stdin$' "$T/out" && ok || bad "stdin as text"

# --opt=value form and docling flags that are ignored
expect_rc 0 "equals form + ignored flags" "$EXE" --to=text --ocr --table-mode accurate "$C/crlf.txt"
grep -q '^Line one$' "$T/out" && ok || bad "text output"

# YAML is the canonical JSON model in safe YAML 1.2 block form; DocTags escapes text.
expect_rc 0 "yaml output" "$EXE" --to yaml "$C/escaping.md"
grep -q '^"schema_name": "DoclingDocument"$' "$T/out" && ok || bad "yaml document schema"
expect_rc 0 "doctags output" "$EXE" --to doctags "$C/escaping.md"
grep -q '^<doctag>$' "$T/out" && grep -q '&amp;' "$T/out" && ok || bad "doctags escaping"

# Minimal GPT-2 GGUF exercises exact ids, decode, semantic/fixed chunks, and errors.
if [ "${EXTRACT_TEST_NO_GGUF:-0}" = "1" ]; then
  : # Disabled builds reject chunks and omit tokenizer options above.
elif [ "${EXTRACT_TEST_LLAMA_CPP:-0}" = "1" ]; then
  : # llama.cpp behavior is covered by the dedicated parity integration test.
elif command -v python3 >/dev/null 2>&1; then
  python3 "$DIR/tools/gen_test_gguf.py" "$T/tokenizer.gguf"
  printf 'Hello world.\n' > "$T/chunk.md"
  expect_rc 2 "pad reserve requires fixed chunks" "$EXE" --to chunks --tokenizer "$T/tokenizer.gguf" --pad-reserve 0 "$T/chunk.md"
  expect_rc 0 "semantic chunks" "$EXE" --to chunks --tokenizer "$T/tokenizer.gguf" --chunks-as-tokens "$T/chunk.md"
  python3 - "$T/out" <<'PY' && ok || bad "semantic chunk ids/count"
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    rows = [json.loads(line) for line in f]
assert len(rows) == 1
assert rows[0]["text"] == "Hello world."
assert rows[0]["token_count"] == 3
assert rows[0]["token_ids"] == [13, 18, 8]
assert rows[0]["provenance"] == [{"page": None, "char_start": 0, "char_length": 12}]
PY
  printf 'Hello world. Hello world.\n' > "$T/sentences.md"
  expect_rc 0 "semantic sentence splitting" "$EXE" --to chunks --tokenizer "$T/tokenizer.gguf" --max-tokens 4 --min-fill 0 "$T/sentences.md"
  python3 - "$T/out" <<'PY' && ok || bad "semantic sentence boundaries and spans"
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    rows = [json.loads(line) for line in f]
assert [row["token_count"] for row in rows] == [4, 3]
assert [row["text"] for row in rows] == ["Hello world. ", "Hello world."]
assert rows[0]["char_start"] == 0 and rows[0]["char_length"] == 13
assert rows[1]["char_start"] == 13 and rows[1]["char_length"] == 12
assert rows[0]["provenance"] == [{"page": None, "char_start": 0, "char_length": 13}]
PY
printf 'Hello.\n\nHello world. Hello world.\n' > "$T/overlap.md"
expect_rc 0 "semantic overlap falls back when it cannot fit" "$EXE" --to chunks --tokenizer "$T/tokenizer.gguf" --max-tokens 8 --overlap 1 --min-fill 0 "$T/overlap.md"
python3 - "$T/out" <<'PY' && ok || bad "semantic overlap fallback respects token budget"
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
  rows = [json.loads(line) for line in f]
assert [row["text"] for row in rows] == ["Hello.", "Hello world. Hello world."]
assert all(row["token_count"] <= 8 for row in rows)
PY
  printf 'Hello world.Hello world.\n' > "$T/chunk2.md"
  expect_rc 0 "fixed chunks" "$EXE" --to chunks --tokenizer "$T/tokenizer.gguf" --chunks-shape fixed --max-tokens 4 --pad-reserve 0 --overlap 1 --chunks-as-tokens "$T/chunk2.md"
  python3 - "$T/out" <<'PY' && ok || bad "fixed chunk token windows"
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    rows = [json.loads(line) for line in f]
assert [row["token_count"] for row in rows] == [4, 3]
assert rows[1]["text"] == "Hello world."
PY
  expect_rc 0 "fixed padding" "$EXE" --to chunks --tokenizer "$T/tokenizer.gguf" --chunks-shape fixed --max-tokens 5 --pad-reserve 0 --pad --chunks-as-tokens "$T/chunk2.md"
  python3 - "$T/out" <<'PY' && ok || bad "fixed chunk pad ids"
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    rows = [json.loads(line) for line in f]
assert [len(row["token_ids"]) for row in rows] == [5, 5]
assert rows[1]["token_ids"][-1] == 19
assert rows[1]["token_count"] == 1
PY
  printf 'Hello world.Hello\n' > "$T/short-tail.md"
  expect_rc 0 "fixed underfilled tail default" "$EXE" --to chunks --tokenizer "$T/tokenizer.gguf" --chunks-shape fixed --max-tokens 3 --pad-reserve 0 "$T/short-tail.md"
  python3 - "$T/out" <<'PY' && ok || bad "fixed chunks retain tail unless requested"
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    rows = [json.loads(line) for line in f]
assert [row["token_count"] for row in rows] == [3, 1]
PY
  expect_rc 0 "fixed underfilled tail explicit" "$EXE" --to chunks --tokenizer "$T/tokenizer.gguf" --chunks-shape fixed --max-tokens 3 --pad-reserve 0 --min-fill 0.5 "$T/short-tail.md"
  python3 - "$T/out" <<'PY' && ok || bad "fixed chunks drop explicitly underfilled tail"
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    rows = [json.loads(line) for line in f]
assert [row["token_count"] for row in rows] == [3]
PY
python3 "$DIR/tools/gen_test_gguf.py" "$T/unsupported.gguf" llama gpt2
expect_rc 3 "unsupported GGUF tokenizer family" "$EXE" --to chunks --tokenizer "$T/unsupported.gguf" "$T/chunk.md"
grep -q 'unsupported GGUF tokenizer family' "$T/err" && ok || bad "unsupported GGUF family is explicit"
head -c 24 "$T/tokenizer.gguf" > "$T/malformed.gguf"
expect_rc 3 "malformed GGUF metadata" "$EXE" --to chunks --tokenizer "$T/malformed.gguf" "$T/chunk.md"
grep -q 'E_TOKENIZER' "$T/err" && ok || bad "malformed GGUF is explicit"
  expect_rc 3 "unsupported non-ASCII tokenizer input" "$EXE" --to chunks --tokenizer "$T/tokenizer.gguf" "$C/japanese.md"
  grep -q 'ASCII text only' "$T/err" && ok || bad "unsupported input is explicit"
else
  bad "python3 required for GGUF test fixture"
fi

# output directory layout and collisions
mkdir -p "$T/a" "$T/b"
cp "$C/crlf.txt" "$T/a/same.txt"
cp "$C/cp1252.txt" "$T/b/same.txt"
expect_rc 0 "output dir" "$EXE" --to md --to json -o "$T/o" "$T/a/same.txt" "$T/b/same.txt"
for f in same.md same.json same-1.md same-1.json; do
  [ -f "$T/o/$f" ] && ok || bad "missing $f"
done
expect_rc 0 "nested output dir" "$EXE" -o "$T/nested/child" "$C/crlf.txt"
[ -f "$T/nested/child/crlf.md" ] && ok || bad "nested output file"
expect_rc 0 "existing output dir" "$EXE" -o "$T/nested/child" "$C/crlf.txt"
printf 'not a directory\n' > "$T/not-a-dir"
expect_rc 4 "output path is a file" "$EXE" -o "$T/not-a-dir" "$C/crlf.txt"
blocked_child="$T/not-a-dir/child"
if command -v cygpath >/dev/null 2>&1; then
  blocked_child="$(cygpath -w "$T/not-a-dir")\\child"
  win_output=$(cygpath -w "$T/win/nested")
  expect_rc 0 "Windows absolute output dir" "$EXE" -o "$win_output" "$C/crlf.txt"
  [ -f "$T/win/nested/crlf.md" ] && ok || bad "Windows absolute output file"
fi
expect_rc 4 "output parent is a file" "$EXE" -o "$blocked_child" "$C/crlf.txt"

# directory walking, --from filter, recursion
mkdir -p "$T/tree/sub"
cp "$C/structure.html" "$T/tree/page.html"
cp "$C/lists.md" "$T/tree/sub/notes.md"
cp "$C/crlf.txt" "$T/tree/.hidden.txt"
expect_rc 0 "dir non-recursive" "$EXE" -o "$T/d1" "$T/tree"
[ -f "$T/d1/page.md" ] && [ ! -f "$T/d1/notes.md" ] && [ ! -f "$T/d1/.hidden.md" ] && ok || bad "non-recursive walk"
expect_rc 0 "dir recursive" "$EXE" -r -o "$T/d2" "$T/tree"
[ -f "$T/d2/page.md" ] && [ -f "$T/d2/notes.md" ] && ok || bad "recursive walk"
expect_rc 0 "--from filter" "$EXE" -r --from md -o "$T/d3" "$T/tree"
[ ! -f "$T/d3/page.md" ] && [ -f "$T/d3/notes.md" ] && ok || bad "--from filter"

# content detection beats the extension: HTML saved as .doc
cp "$C/structure.html" "$T/report.doc"
expect_rc 0 "mislabeled html" "$EXE" "$T/report.doc"
grep -q '^# Main &amp; title$' "$T/out" && ok || bad "mislabeled html content"

# unsupported formats fail with E_FMT and a JSON report line
printf '%%PDF-1.4\n%%%%EOF\n' > "$T/x.pdf"
expect_rc 1 "pdf not in build" "$EXE" --report json "$T/x.pdf"
grep -q '"code":"E_FMT"' "$T/err" && ok || bad "json report E_FMT"
printf '\177ELF\002\001\001\000\000\000\000\000' > "$T/bin"
expect_rc 1 "binary input" "$EXE" "$T/bin"
expect_rc 0 "--fail-on never" "$EXE" --fail-on never "$T/bin"

# --max-bytes cap
expect_rc 1 "--max-bytes" "$EXE" --max-bytes 4 "$C/crlf.txt"
grep -q 'E_CAP' "$T/err" && ok || bad "max-bytes reports E_CAP"

# --abort-on-error stops before later sources
expect_rc 1 "abort on error" "$EXE" --abort-on-error -o "$T/ab" "$T/bin" "$C/crlf.txt"
[ ! -f "$T/ab/crlf.md" ] && ok || bad "abort-on-error continued"

# charset override
expect_rc 0 "--charset" "$EXE" --charset iso-8859-1 --to text "$C/cp1252.txt"
expect_rc 2 "bad --charset" "$EXE" --charset klingon "$C/cp1252.txt"

# inspect
expect_rc 0 "inspect" "$EXE" inspect "$C/utf16le-bom.txt"
grep -q '"charset": "utf-16le"' "$T/out" && ok || bad "inspect charset"

# pathological nesting must not crash (regression: >16 nested HTML lists)
i=0; : > "$T/deep.html"
while [ $i -lt 200 ]; do printf '<ul><li>x' >> "$T/deep.html"; i=$((i + 1)); done
expect_rc 0 "deeply nested html lists" "$EXE" "$T/deep.html"
i=0; : > "$T/deep.md"
while [ $i -lt 200 ]; do printf '%*s- x\n' $((i * 2)) '' >> "$T/deep.md"; i=$((i + 1)); done
expect_rc 0 "deeply nested md lists" "$EXE" --to json "$T/deep.md"

# encrypted PDF (RC4-128, user password "secret", owner "owner-secret")
E=$DIR/data/encrypted.pdf
expect_rc 1 "pdf without password" "$EXE" "$E"
grep -q 'E_PASSWORD' "$T/err" && grep -q 'password required' "$T/err" && ok || bad "pdf password required"
expect_rc 1 "pdf wrong password" "$EXE" --password nope "$E"
grep -q 'wrong password' "$T/err" && ok || bad "pdf wrong password message"
expect_rc 0 "pdf user password" "$EXE" --password secret "$E"
grep -q 'caf' "$T/out" && ok || bad "pdf decrypted text"
expect_rc 0 "pdf owner password" "$EXE" --pdf-password owner-secret "$E"
grep -q 'hyphenated' "$T/out" && ok || bad "pdf owner-decrypted text"
"$EXE" --report json "$E" 2>"$T/err" >/dev/null
grep -q '"code":"E_PASSWORD"' "$T/err" && ok || bad "pdf password json report"

# truncated and damaged PDFs: the xref is rebuilt by scanning
head -c 2000 "$C/report.pdf" > "$T/trunc.pdf"
expect_rc 0 "truncated pdf" "$EXE" "$T/trunc.pdf"
grep -q 'Quarterly Report' "$T/out" && ok || bad "truncated pdf keeps early text"
LC_ALL=C sed 's/startxref/startxreX/' "$C/report.pdf" > "$T/noxref.pdf"
expect_rc 0 "pdf without startxref" "$EXE" "$T/noxref.pdf"
grep -q 'Outlook' "$T/out" && ok || bad "pdf repaired xref"
printf '%%PDF-1.4\n%%%%EOF\n' > "$T/empty.pdf"
expect_rc 1 "pdf without objects" "$EXE" "$T/empty.pdf"

# legacy Office: detection by stream names, encryption, damage
cp "$C/sales.xls" "$T/sheet.bin"
expect_rc 0 "xls detected without extension" "$EXE" "$T/sheet.bin"
grep -q 'Widget' "$T/out" && ok || bad "xls content"
expect_rc 0 "excel 95 codepage" "$EXE" "$C/cyrillic95.xls"
grep -q 'Москва' "$T/out" && ok || bad "biff5 cp1251 text"
for f in doc xls ppt; do
  expect_rc 1 "encrypted $f" "$EXE" "$DIR/data/encrypted.$f"
  grep -q 'E_PASSWORD' "$T/err" && ok || bad "encrypted $f reports E_PASSWORD"
done
head -c 4096 "$C/report.doc" > "$T/trunc.doc"
expect_rc 1 "truncated doc" "$EXE" "$T/trunc.doc"
head -c 3000 "$C/sales.xls" > "$T/trunc.xls"
"$EXE" "$T/trunc.xls" > /dev/null 2>&1; [ $? -le 1 ] && ok || bad "truncated xls does not crash"
printf '\320\317\021\340\241\261\032\341' > "$T/magic.ppt"
expect_rc 1 "cfb magic only" "$EXE" "$T/magic.ppt"

# Outlook messages: headers, recipients, bodies, damage
cp "$C/msg_html.msg" "$T/mail.bin"
expect_rc 0 "msg detected without extension" "$EXE" "$T/mail.bin"
grep -q '^To: Bob Example &lt;bob@example.com&gt;, "Smith, Ann"' "$T/out" && ok || bad "msg recipients"
grep -q 'dave@' "$T/out" && bad "msg shows Bcc" || ok
grep -q 'agenda body' "$T/out" && bad "msg shows attachment data" || ok
expect_rc 0 "msg codepage 932" "$EXE" "$C/msg_cp932.msg"
grep -q '^From: 佐藤 花子 &lt;hanako@example.jp&gt;' "$T/out" && ok || bad "msg transport From"
head -c 2500 "$C/msg_html.msg" > "$T/trunc.msg"
"$EXE" "$T/trunc.msg" > /dev/null 2>&1; [ $? -le 1 ] && ok || bad "truncated msg does not crash"

# e-mail and MHTML: detection, headers, bodies
cp "$C/mail_multipart.eml" "$T/mail1"
expect_rc 0 "eml detected without extension" "$EXE" "$T/mail1"
grep -q '^From: "Müller, Anna" &lt;anna@example.de&gt;' "$T/out" && ok || bad "eml encoded-word From"
grep -q '^Date: 2026-05-21T00:15:00+00:00' "$T/out" && ok || bad "eml date in UTC"
grep -q 'PDF-1.4' "$T/out" && bad "eml shows attachment data" || ok
expect_rc 0 "eml iso-2022-jp" "$EXE" "$C/mail_jis.eml"
grep -q '明日の会議は10時からです。' "$T/out" && ok || bad "eml iso-2022-jp body"
expect_rc 0 "eml format=flowed" "$EXE" "$C/mail_flowed.eml"
grep -q '^This is a long line that was soft wrapped by the client.$' "$T/out" && ok || bad "eml unflowed"
cp "$C/page.mhtml" "$T/page1"
expect_rc 0 "mhtml detected without extension" "$EXE" --to json "$T/page1"
grep -q 'application/x-mimearchive' "$T/out" && ok || bad "mhtml detected as mhtml"
printf 'From: a@b.c\nTo: d@e.f\nSubject: s\nContent-Type: multipart/mixed; boundary=x\n\n--x\n' > "$T/cut.eml"
expect_rc 0 "eml cut after a boundary" "$EXE" "$T/cut.eml"
printf 'MIME-Version: 1.0\nContent-Type: multipart/related; boundary=x\n\n--x\nContent-Type: image/png\n\nzz\n--x--\n' > "$T/nohtml.mhtml"
expect_rc 1 "mhtml without html root" "$EXE" "$T/nohtml.mhtml"

# RTF: detection, codepages, tables, damage; RTF bodies of Outlook messages
cp "$C/rtf_word.rtf" "$T/doc.txt"
expect_rc 0 "rtf detected by content" "$EXE" "$T/doc.txt"
grep -q '^# Project “Atlas” overview$' "$T/out" && ok || bad "rtf title style"
grep -q '^## Background$' "$T/out" && ok || bad "rtf heading style"
grep -q '^| North    | Wide | Wide    |$' "$T/out" && ok || bad "rtf merged cells"
grep -q 'must not appear\|hidden text\|secret' "$T/out" && bad "rtf shows skipped text" || ok
expect_rc 0 "rtf codepage 932" "$EXE" "$C/rtf_cjk.rtf"
grep -q '日本語の文章です。' "$T/out" && ok || bad "rtf double-byte text"
grep -q 'Привет' "$T/out" && ok || bad "rtf font charset"
head -c 900 "$C/rtf_word.rtf" > "$T/cut.rtf"
expect_rc 0 "truncated rtf" "$EXE" "$T/cut.rtf"
awk 'BEGIN { printf "{\\rtf1 "; for (i = 0; i < 5000; i++) printf "{"; printf "deep"; for (i = 0; i < 5000; i++) printf "}"; print "}" }' > "$T/deep.rtf"
expect_rc 0 "deeply nested rtf" "$EXE" "$T/deep.rtf"
grep -q '^deep$' "$T/out" && ok || bad "rtf text below the group cap"
expect_rc 0 "msg with RTF body" "$EXE" "$C/msg_rtf.msg"
grep -q '^A second paragraph with café and \*\*bold\*\* text.$' "$T/out" && ok || bad "msg rtf body"
expect_rc 0 "msg with HTML in RTF" "$EXE" "$C/msg_rtfhtml.msg"
grep -q '^## Status update$' "$T/out" && ok || bad "msg de-encapsulated html"

# empty input is fine
expect_rc 0 "empty input" "$EXE" "$C/empty.txt"

if [ "$fail" -ne 0 ]; then
  echo "cli: $fail failure(s), $pass passed"
  exit 1
fi
echo "cli: $pass checks passed"
