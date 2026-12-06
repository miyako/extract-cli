# extract-cli: developer implementation spec

Handoff document. Read it together with two references:

- Existing code to port from: [miyako/4d-plugin-extract](https://github.com/miyako/4d-plugin-extract) (branch `HEAD`, see `parsers/`, `chunker.h/.cpp`, `4DPlugin-Universal-Document-Parser.cpp`)
- Output-format parity target: [Docling CLI reference](https://docling-project.github.io/docling/blob/main/docs/reference/cli.md)

Goal: a standalone C11 CLI, `extract`, that parses documents into a shared IR and serializes or chunks them, with docling-compatible command grammar and output formats, statically linked on Windows, and dynamically linked only against libSystem/Foundation on macOS. No 4D plugin API code ships in the CLI.

Non-goals for v1: OCR, image/audio/video inputs, ASR, VLM backends, remote conversion, iWork formats.

---

## 1. Repository layout

```text
extract/
  CMakeLists.txt
  include/extract/          # public headers, consumed by tests too
    extract.h               # umbrella header
    doc.h                   # IR types
    parser.h                # parser interface + format registry
    serializer.h
    tokenizer.h
    chunker.h
    diag.h                  # error codes, ux_err, report
    utf.h
  src/
    cli/main.c              # entry, arg parsing, orchestration
    cli/args.c
    cli/walk.c              # file/dir walking, --from filter
    cli/report.c            # JSONL / text diagnostics
    core/detect.c           # magic-byte format detection
    core/registry.c
    core/doc.c              # IR construction, block append, free
    core/limits.c           # size/depth caps
    util/utf.c              # UTF-8/16/32, codepage tables
    util/jsonw.c            # streaming JSON writer with escaping
    util/yamlw.c
    parsers/txt.c
    parsers/md.c
    parsers/html.c
    parsers/pdf.c
    parsers/ooxml.c         # docx/xlsx/pptx
    parsers/cfb.c           # doc/xls/ppt (compound file)
    parsers/mime.c          # eml/msg
    serializers/md.c
    serializers/text.c
    serializers/json.c
    serializers/yaml.c
    serializers/html.c
    serializers/doctags.c
    serializers/chunks.c
    tokenizer/gguf.c        # GGUF container reader
    tokenizer/spm.c         # SentencePiece unigram
    tokenizer/bpe.c         # BPE + byte fallback
    chunker/semantic.c
    chunker/fixed.c
  vendor/                   # vendored third-party, pinned, no network at build
    pdfium/
    cmark-gfm/
    tidy-html5/
    zlib/
  test/
    corpus/                 # real sample files, committed (small ones)
    golden/                 # expected outputs, per --to format
    fuzz/                   # libFuzzer harnesses
    unit/
  docs/USAGE.md
```

## 2. Coding standards

- C11, no compiler extensions outside guarded platform sections. No C++ anywhere in the CLI.
- One allocation strategy for the IR: arena allocator (`util/arena.c`, ~150 lines). A parsed `ux_doc` owns its arena; freeing the arena frees everything. No individual malloc/free inside parsers.
- All text is UTF-8, null-free, length-known (`{ptr, len}` pairs, not C strings, inside the IR). Convert at the edges only.
- Every parse path must be depth-capped and byte-capped. Caps are parameters, not constants sprinkled in code (see `ux_parse_opts`).
- Warnings clean under `-Wall -Wextra -Wpedantic` (clang/gcc) and `/W4` (MSVC). Treat warnings as errors in CI.
- No `assert` in release paths for attacker-reachable conditions; use `ux_err` returns.
- Every parser and serializer must be reentrant: no globals, no statics. Multi-file parallelism happens at the CLI layer (threads), one `ux_doc` per thread.

## 3. Diagnostics model (do this first, everything depends on it)

### 3.1 Error codes (`include/extract/diag.h`)

```c
typedef enum {
    UX_OK                 = 0,
    UX_E_IO               = 1,   /* open/read/write failure            */
    UX_E_FMT              = 2,   /* unrecognized or corrupt format     */
    UX_E_CAP              = 3,   /* size/depth/timeout cap exceeded    */
    UX_E_PASSWORD         = 4,   /* encrypted, wrong or missing pwd    */
    UX_E_CHARSET          = 5,   /* undecodable / unknown encoding     */
    UX_E_TOKENIZER        = 6,   /* GGUF open/parse/encode failure     */
    UX_E_NOMEM            = 7,
    UX_E_ARGS             = 8,   /* CLI usage error                    */
    UX_E_INTERNAL         = 9    /* invariant violated, please file bug */
} ux_code;

typedef struct {
    ux_code   code;
    int       parser_id;      /* UX_P_* or 0 if not parser-specific */
    char      detail[256];    /* human-readable, UTF-8              */
    size_t    offset;         /* byte offset in input, or SIZE_MAX  */
} ux_err;
```

Rules:

- Never swallow an error. If a sub-part of a document fails (one sheet, one MIME part), record a *warning* on the doc (see 3.2) and continue; if the container itself fails, return the error.
- Every `ux_err` must be produced exactly once per failure path. Parsers return `int` (0 = ok) and fill `ux_err*`; helpers below them propagate.
- Messages are lowercase, no trailing period, no newlines. Example: `"olecf: worddocument stream truncated at 0x2a10"`.

### 3.2 Per-document report

`ux_doc` carries a warning list:

```c
typedef struct {
    ux_code code;
    size_t  page;          /* page/slide/sheet index, 0 if n/a */
    char    detail[256];
} ux_warning;
```

The CLI prints warnings to stderr in text mode, and includes them in the JSONL report (section 8.3).

## 4. Document IR (`include/extract/doc.h`)

This replaces the plugin's per-parser `document_to_json` switch. One IR, one serializer set.

```c
typedef enum {
    UX_HEADING,       /* level 1..6 */
    UX_PARAGRAPH,
    UX_TABLE,         /* grid of cells, row-major */
    UX_LIST,          /* flat run of items, item strings in texts[] */
    UX_CODE,          /* fenced code block */
    UX_QUOTE,
    UX_PAGEBREAK      /* page / slide / sheet boundary */
} ux_kind;

typedef struct {
    size_t page;          /* 1-based page/slide/sheet, 0 = unknown */
    size_t char_start;    /* offset into doc text, SIZE_MAX = unknown */
    size_t char_len;
} ux_prov;

typedef struct ux_block {
    ux_kind    kind;
    int        level;            /* heading level; list depth   */
    uint8_t   *text; size_t text_len;   /* paragraph/heading/code/quote */
    uint8_t  **cells;            /* table: rows*cols entries, NULL = empty */
    size_t     rows, cols;
    int        ordered;          /* list: 1 = numbered          */
    ux_prov    prov;
    struct ux_block *next;
} ux_block;

typedef struct {
    char      *format;           /* "txt","md","html","pdf","docx","xlsx",
                                    "pptx","doc","xls","ppt","eml","msg" */
    ux_block  *head, *tail;
    ux_warning *warnings; size_t n_warnings;
    /* arena back-pointer; ux_doc_free frees everything */
} ux_doc;

int  ux_doc_init(ux_doc *d, arena *a, const char *format);
void ux_doc_push(ux_doc *d, ux_block *b);          /* appends */
void ux_doc_free(ux_doc *d);
```

Construction rules for parsers:

- Push blocks in reading order. Use `UX_PAGEBREAK` between pages/slides/sheets instead of nesting; the serializer and chunker interpret them.
- Tables keep real cells. Never flatten with `"  |  "`; that was the plugin's serializer job anyway.
- `char_start/char_len` are best-effort: PDF and MD parsers know them; binary formats may leave `SIZE_MAX`. Do not invent values.
- A document with zero blocks is valid (empty file); do not treat it as an error.

## 5. Parser interface and format registry

```c
typedef struct {
    const char *password;     /* docx/xlsx/pptx/pdf */
    const char *charset;      /* txt/md/html/eml override; NULL = autodetect */
    const char *codepage;     /* doc/ppt/msg numeric override, e.g. "1252" */
    size_t      max_bytes;    /* reject input larger than this   */
    int         max_depth;    /* container nesting cap, default 64 */
    double      timeout_s;    /* soft budget per document, 0 = off */
} ux_parse_opts;

typedef int (*ux_parse_fn)(const uint8_t *data, size_t len,
                           const ux_parse_opts *o,
                           ux_doc *doc, ux_err *err);

typedef struct {
    const char *name;         /* "pdf"                    */
    const char *const *exts;  /* {"pdf", NULL}            */
    const void *magic;        /* magic-byte probe, may be NULL */
    size_t      magic_len;
    ux_parse_fn parse;
} ux_parser_def;

/* iterate registered parsers; detect() tries magic first, exts second */
const ux_parser_def *ux_detect(const uint8_t *data, size_t len,
                               const char *ext_hint);
```

Magic bytes: `%PDF-`, `PK\x03\x04` (then confirm OOXML via `[Content_Types].xml` presence), `D0 CF 11 E0` (CFB), MIME headers (`Message:`/`Received:`/`MIME-Version:`/`Content-Type:`) for eml, `<!DOCTYPE HTML`/`<html` for html. Extension is only a tiebreaker. Unknown format returns `UX_E_FMT` with the detected first bytes in `detail`.

### 5.1 Porting checklist per parser

For each plugin parser, port the *parsing logic*, delete the 4D output layer, and apply the listed fixes:

| Source in plugin | New file | Fixes required while porting |
|---|---|---|
| `parsers/txt-parser.cpp` | `parsers/txt.c` | charset support: BOM sniff (UTF-8/16LE/16BE/32), then optional `charset` opt, then UTF-8 strict with `UX_E_CHARSET` fallback reporting. Output one paragraph per line-run, or a single block if no blank-line separation. |
| `parsers/md-parser.cpp` | `parsers/md.c` | keep cmark-gfm table+tasklist; **split sections on heading exit** (push `UX_HEADING` per heading node, paragraphs under it). Keep cell structure as `UX_TABLE`. |
| `parsers/tidy-parser.cpp` | `parsers/html.c` | keep iterative walk; map h1-h6/p/li/table/pre to IR; charset via BOM, meta charset, then opt. Strip script/style. |
| `parsers/pdfium-parser.cpp` | `parsers/pdf.c` | use the native UTF-16 conversion always, but implemented in `util/utf.c` **with surrogate pairs** and no NUL early-stop. Keep U+FFFE stripping. Password: return `UX_E_PASSWORD` on load failure. Respect `max_bytes` before `FPDF_LoadMemDocument`. |
| `parsers/opc-parser.cpp` | `parsers/ooxml.c` | keep DTD rejection and per-part failure-continues semantics; per-sheet `UX_PAGEBREAK`; rows as `UX_TABLE`; record zip-bomb check: total uncompressed size vs `max_bytes * 8`, depth cap on nesting. |
| `parsers/olecf-parser.cpp` | `parsers/cfb.c` | port CFB reader, Word field-code filtering, RTF decompressor as-is; **make the HTML→text walk iterative** (copy the pattern from `mime-parser.cpp print_text`); codepage conversion via `util/utf.c` table, not CFString/WideChar, so both platforms match. |
| `parsers/mime-parser.cpp` | `parsers/mime.c` | **replace GMime with a hand-written MIME parser**: headers (RFC 2047 decode for display names), multipart recursion with depth cap, quoted-printable and base64 decoders, charset conversion via `util/utf.c`. HTML parts still go through Tidy. `msg` (CFB-based OXOMSG) stays inside `cfb.c`-adjacent code in `mime.c`, reusing the CFB reader. |

Charset support must be centralized in `util/utf.c`: UTF-8/16/32 (with and without BOM), Windows-1250/1251/1252/1253/1254/1257, ISO-8859-1..15, Shift_JIS, EUC-JP, ISO-2022-JP, GBK, Big5, KOI8-R. Use a generated table (script in `tools/gen-cptab.py` runs at dev time, output is a committed C file; no runtime dependency).

## 6. Tokenizer (`include/extract/tokenizer.h`, `src/tokenizer/`)

Replaces llama.cpp entirely. Vocab-only; no ggml, no tensors.

### 6.1 GGUF reading

Parse only the container header and KV metadata. Keys needed:

- `tokenizer.ggml.model` ("gpt2" = BPE, "llama" = SPM unigram)
- `tokenizer.ggml.tokens` (string array), `tokenizer.ggml.scores` (f32 array), `tokenizer.ggml.token_type` (i32 array)
- `tokenizer.ggml.merges` (string array, BPE)
- `tokenizer.ggml.bos_token_id`, `eos_token_id`, `sep_token_id`, `pad_token_id` (u32, optional; fall back to name lookups `tokenizer.ggml.bos_token` etc.)
- `tokenizer.ggml.pre` (string, BPE pre-tokenization selector)
- `tokenizer.ggml.add_bos_token`, `add_eos_token` (bool, optional)

Stop reading at the end of the KV section; do not touch the tensor data. Reject files over 256 MB or with malformed headers via `UX_E_TOKENIZER`.

### 6.2 Encoding API

```c
typedef struct ux_tok ux_tok;
int  ux_tok_open(const char *path, ux_tok **t, ux_err *err);
void ux_tok_close(ux_tok *t);
/* encodes; out capacity check; never adds BOS unless asked */
int  ux_tok_encode(const ux_tok *t, const char *utf8, size_t len,
                   int add_special,
                   int32_t *out, size_t cap, size_t *n_out, ux_err *err);
int  ux_tok_decode(const ux_tok *t, const int32_t *ids, size_t n,
                   char **out_utf8, size_t *out_len);
uint32_t ux_tok_pad_id(const ux_tok *t);
```

Implementation notes:

- SPM unigram: Viterbi over the trie of tokens with scores; bytes-fallback tokens (type `USER_DEFINED`/`UNUSED` handling per llama.cpp conventions) for non-matching bytes.
- BPE: pre-tokenization regex per `tokenizer.ggml.pre` (port the small set llama.cpp uses: `gpt2`, `cl100k`, `llama3`); greedy rank-merge on symbol pairs.
- The CLI's correctness bar: token counts from `extract` must equal the counts the embeddings endpoint computes for the same text with the same model. Add a test comparing against a small set of precomputed (text, ids) pairs committed in `test/unit/token_golden.json`.

## 7. Chunkers (`src/chunker/`)

Both take `(const ux_doc*, const ux_tok*, const ux_chunk_opts*)` and emit a chunk list. Both must produce token counts equal to `ux_tok_encode(chunk_text)` re-encoded (test this invariant).

```c
typedef struct {
    enum { UX_SHAPE_SEMANTIC, UX_SHAPE_FIXED } shape;
    uint32_t max_tokens;      /* default 512 */
    uint32_t overlap;         /* semantic: max blocks; fixed: tokens. default 0 */
    double   min_fill;        /* fixed mode: drop tail below this fill. default 0.20 */
    int      pad;             /* fixed mode: pad last chunk to max_tokens */
    int      add_special;     /* prepend BOS etc. when counting */
} ux_chunk_opts;

typedef struct {
    char     *text;           /* UTF-8 */
    size_t   n_tokens;        /* exact count from ux_tok */
    size_t   seq;             /* 0-based within document */
    size_t  *pages; size_t n_pages;   /* prov pages covered */
    char    *heading_path;    /* "H1 title > H2 title", NULL if none */
    size_t   char_start, char_len;
} ux_chunk;
```

### 7.1 Semantic chunker (default)

Algorithm:

1. Walk IR blocks, maintaining the current heading path (last heading at each level).
2. Pagebreaks may split, but never join across them.
3. Accumulate blocks while `count_tokens(joined) + count_tokens(next) + separator <= max_tokens`.
4. If a single block exceeds `max_tokens`: split it at paragraph-internal boundaries, falling back to sentence boundaries (simple `.`, `!`, `?`, `。` following whitespace or end), falling back to hard token cut with `overlap` tokens carried over.
5. Overlap (`overlap` > 0): repeat the last N whole blocks (if they fit in `max_tokens * 0.25`) at the head of the next chunk; never split a block only for overlap.
6. Merge a final chunk below `max_tokens * min_fill` into the previous one when that does not exceed `max_tokens`; otherwise emit it.

### 7.2 Fixed chunker (compat with the plugin's llama.cpp pipeline)

Port `chunker.cpp` semantics exactly: encode whole text, cut into `max_tokens`-sized buckets, `overlap` raw tokens copied from bucket tail to next head, `pad` pads every chunk to exactly `max_tokens` with `ux_tok_pad_id()`, `min_fill` drops the tail bucket when underfilled. Output text is `ux_tok_decode(content_tokens)` (pre-pad portion). Preserve the plugin's `pad_reserve` headroom behavior: content fills to `max_tokens - max(4, max_tokens/64)` unless `--pad-reserve` overrides.

## 8. Serializers and CLI

### 8.1 Commands and options (final grammar)

```text
extract <COMMAND> [OPTIONS] SOURCE...

COMMANDS
  convert        parse + serialize (default command when SOURCE given)
  chunk          parse + chunk, writes JSONL
  formats        list registered parsers and exit 0

SOURCE             one or more files and/or directories (repeatable);
                   directories are walked with --recursive, filtered by --from

CONVERT OPTIONS
  -t, --to md|json|yaml|html|text|doctags|chunks    repeatable; default md
  -o, --output DIR         one subdirectory per --to value: DIR/<to>/<name>.<ext>
  -f, --from EXT           repeatable include filter (dir sources only)
  -r, --recursive          walk directories
      --tokenizer PATH     GGUF file, required by --to chunks and by
                           --to json --with-tokens
      --max-tokens N       chunk budget (default 512)
      --overlap N          blocks (semantic) or tokens (fixed), default 0
      --chunks-shape semantic|fixed        default semantic
      --min-fill R         default 0.20
      --pad / --no-pad     default no-pad
      --pad-reserve N      fixed-mode headroom, default max(4, N/64)
      --password PWD
      --charset NAME       txt/md/html/eml encoding override
      --codepage N         doc/ppt/msg override
      --max-bytes N        per-file input cap, default 536870912
      --max-depth N        container depth cap, default 64
      --threads N          parallel files, default = cores, PDF pages
                           serialized within a file
      --report json|text   per-file diagnostics on stderr (default text)
      --with-tokens        json output also embeds token counts
  -v, --verbose            warnings per file
  -q, --quiet              suppress warnings
      --version, --help

CHUNK OPTIONS
  same chunking options; writes <name>.chunks.jsonl to --output or stdout
```

Arg parsing: hand-rolled, POSIX-style long options, `--opt=value` and `--opt value` both accepted, `--` terminates options. No getopt_long dependency beyond POSIX (works on MSVC via a tiny args module).

### 8.2 Output destinations

- `--output` given: `DIR/<to>/<stem>.<ext>` with `ext` mapping md/json/yaml/html/txt/doctags/jsonl; collisions resolved by appending `-1`, `-2`.
- No `--output`: `md`, `text` to stdout; `json`, `yaml`, `html`, `doctags` to stdout; `chunks` to stdout as JSONL. Multiple `--to` values without `--output` is a usage error (`UX_E_ARGS`).
- Never write inside the source directory.

### 8.3 JSONL report (stderr)

One line per file:

```json
{"file":"a.docx","status":"ok","format":"docx","blocks":42,"warnings":[]}
{"file":"b.pdf","status":"error","code":2,"parser":"pdf","detail":"trailer missing"}
```

`status` is `ok` | `error` | `empty`. Exit codes: `0` all ok, `1` at least one error, `2` usage (`UX_E_ARGS`), `3` tokenizer/config (`UX_E_TOKENIZER`), `4` I/O environment (no such dir, unwritable).

### 8.4 Serializer specs

| `--to` | Spec |
|---|---|
| `md` | headings `#`x level; paragraphs separated by blank line; tables as GFM pipe tables with a `---` separator row; lists `- ` / `1.` with indentation by depth; code fenced with triple backticks; pagebreak = `\n\n---\n\n` |
| `text` | flattened blocks separated by blank lines; table cells joined with `"  |  "`; pagebreak = `\n\n` |
| `json` | model below |
| `yaml` | same model, YAML 1.2, block style |
| `html` | `<article>` with h1-h6, p, table (thead+tbody), ul/ol, pre/code; escape everything; no external resources |
| `doctags` | docling-style flat tag stream: `<doctag>`, `<section_header_level_1>`, `<text>`, `<table>...</table>` with `<loc>`-free simplified form (no coordinates in v1) |
| `chunks` | JSONL of `ux_chunk` (7.x struct), one line each |

`json` shape (simplified DoclingDocument; keep these key names for compatibility):

```json
{
  "schema_name": "extract.document.v1",
  "version": "1.0.0",
  "format": "docx",
  "num_pages": 12,
  "texts": [
    {"label": "section_header_level_1", "text": "Introduction",
     "prov": [{"page": 1, "char_start": 0, "char_len": 11}]}
  ],
  "tables": [
    {"label": "table", "num_rows": 3, "num_cols": 4,
     "data": [["a","b","c","d"], ["1","2","3","4"]],
     "prov": [{"page": 2, "char_start": null, "char_len": null}]}
  ],
  "pages": [{"index": 1}]
}
```

Label mapping: `UX_HEADING` → `section_header_level_N`, `UX_PARAGRAPH` → `text`, `UX_CODE` → `code`, `UX_LIST` → `list_item` per item, `UX_TABLE` → `tables[]`. Unknown char offsets serialize as JSON `null`, never `0`.

All JSON writing goes through `util/jsonw.c`: streaming writer, correct UTF-8 escaping (`\"`, `\\`, control chars, no invalid surrogates). No JSON library dependency.

## 9. Build and static linking

### 9.1 CMake

- `cmake -DCMAKE_BUILD_TYPE=Release`, presets `mac-arm64`, `mac-x64`, `win-x64`.
- C standard `c11`, `CMAKE_C_STANDARD_REQUIRED ON`.
- Vendor libraries built from pinned source in `vendor/` (submodules or vendored trees; no download at configure time).

### 9.2 Windows

- `/MT` runtime, `/W4 /WX`, `BufferSecurityCheck` on.
- Link: pdfium static, cmark-gfm static, tidy static, zlib static (`ZLIB_WINAPI` off, use `WIN32_LEAN_AND_MEAN`).
- Result: single `extract.exe`, verify with `dumpbin /dependents` showing only system DLLs (`KERNEL32`, `ADVAPI32`, `USER32`, `ucrtbase` if dynamic CRT were used, it must not).

### 9.3 macOS

- Full static against libSystem is not supported; target *zero third-party dylibs*.
- Build arm64 and x86_64 slices, `lipo -create` into a universal binary.
- Verify with `otool -L`: only `/usr/lib/libSystem*` and framework refs you consciously accept (Foundation only if PDFium requires it; prefer none).

### 9.4 CI

GitHub Actions matrix (macos-14, windows-2022): build, run unit tests, run golden corpus, upload binaries. Add a `sanitize` job: ASan+UBSan build running the corpus, zero findings required.

## 10. Testing

1. **Unit**: utf conversions (all codepage tables, surrogate pairs, overlong rejection), jsonw escaping, GGUF parser on a committed minimal GGUF, token golden pairs, arena lifecycle.
2. **Golden corpus**: `test/corpus/` holds one real file per format (small: docx, xlsx, pptx, doc, xls, ppt, pdf with and without password, msg, eml, html, txt in UTF-8/UTF-16/Shift_JIS, md). `test/golden/` holds expected `md`, `json`, `text`, `chunks` outputs. Test harness diffs with normalization (line endings, trailing whitespace).
3. **Invariant tests**: chunker re-encode equality (7.x); tokenizer determinism; detect() on mislabeled extensions.
4. **Limits**: a 10x-zip-nested docx must fail with `UX_E_CAP`, not OOM; a 1000-deep MIME tree must fail cleanly; a truncated CFB must produce `UX_E_FMT` with an offset.
5. **Fuzzing**: libFuzzer harness per parser over `ux_parse` with `max_bytes` capped at 1 MB; targets: cfb, ooxml, mime, pdf. Minimum 24h fuzz before v1 release; any crash or hang is a release blocker.
6. **Cross-platform equality**: same corpus, byte-identical `json` output on macOS and Windows (this is why codepage tables are vendored, not OS calls).

## 11. Delivery phases and acceptance criteria

| Phase | Scope | Acceptance |
|---|---|---|
| P0 | `diag.h`, `doc.h`, arena, utf, jsonw, registry, detect; txt+md+html parsers; md/text/json serializers; CLI skeleton with convert | golden tests for txt/md/html pass; both platforms build; `extract formats` lists 3 parsers |
| P1 | pdf parser, ooxml, cfb, mime; yaml/html/doctags serializers; report + exit codes | full corpus golden tests pass; zip-bomb and depth tests pass; ASan clean |
| P2 | gguf tokenizer, spm/bpe, semantic + fixed chunkers, chunks output | token golden pairs pass; re-encode invariant holds; plugin-equivalence test: fixed chunks match `4d-plugin-extract` output on 10 shared documents |
| P3 | threads, hardening, fuzzing campaign, docs, release binaries | 24h fuzz clean; otool/dumpbin dependency check passes; USAGE.md complete |

## 12. Open decisions (implementer may choose, record in docs/USAGE.md)

- Arena implementation details (bump allocator with free-list optional).
- Whether `doctags` carries per-block pseudo-coordinates in v1 (recommended: no).
- Suffix handling for multiple outputs of one source beyond `-1` increment.
- Whether `--threads` should also parallelize PDF page extraction once PDFium is behind a per-process mutex (recommended: no in v1, single-threaded pages, parallel files only).