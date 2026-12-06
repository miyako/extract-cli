# Technical Specification: Static C CLI for Document Extraction & Token-Aware Chunking

**Project working name:** `udoc` (or `extract`)  
**Version:** 0.1 (draft)  
**Date:** 2026-12-05  
**Status:** Implementation-ready specification  

This document instructs a developer how to build a **static, dependency-free C CLI** that reuses the parsers and token-aware chunker from [miyako/4d-plugin-extract](https://github.com/miyako/4d-plugin-extract), while adopting a Docling-like command-line surface and a useful subset of its output formats.

---

## 1. Goals

| Goal | Description |
|------|-------------|
| Language | Written primarily in C (C11+). C++ is permitted only inside the parser/chunker implementation layers if required by existing code. Public API and CLI must be pure C. |
| Linking | Fully static binary. Zero runtime shared-library dependencies. |
| Parsers | Reuse / extract the existing parsers from `4d-plugin-extract` after removing all 4D Plugin API coupling. |
| Chunking | Preserve the GGUF-tokenizer-based overlap chunker (exact token counts). |
| CLI syntax | Closely mirror Docling’s CLI (`--from`, `--to`, `--output`, chunk options). |
| Outputs | Support the practical subset of Docling outputs that the current parsers can meaningfully produce: `text`, `md`, `json` (simplified), `chunks` (JSONL). |
| Platforms | Linux x86_64 / aarch64, macOS (Apple Silicon + Intel), Windows x64. |

### Non-goals (explicitly out of scope for v1)

- Full DoclingDocument fidelity (layout, bounding boxes, table structure recovery, reading order, formulas, image classification).
- OCR / VLM pipelines.
- RTF (the original plugin declares the constant but has no working extractor).
- Dynamic loading of any library.
- Python / Rust / Go rewrites of the parsers.

---

## 2. High-Level Architecture

```
┌─────────────────────────────────────────────────────────────┐
│                        CLI (pure C)                         │
│  argparse · source discovery · format filter · progress     │
└────────────────────────────┬────────────────────────────────┘
                             │
┌────────────────────────────▼────────────────────────────────┐
│                     Core C API                               │
│  udoc_open / udoc_convert / udoc_free / exporters / chunker  │
└────────────┬───────────────────────────────┬────────────────┘
             │                               │
┌────────────▼────────────┐     ┌────────────▼────────────┐
│   Parser Layer (C++)    │     │  Chunker (C++ / C API)  │
│  opc · olecf · pdfium   │     │  LlamaChunker (GGUF)    │
│  mime · tidy · txt · md │     └─────────────────────────┘
└─────────────────────────┘
             │
┌────────────▼────────────┐
│   Intermediate Model    │
│   Document → Page → Block│
└─────────────────────────┘
```

**Key principle:** All 4D types (`PA_ObjectRef`, `PA_CollectionRef`, etc.) must be eliminated. Parsers fill a plain C `Document` structure. The CLI never sees C++ types.

---

## 3. Intermediate Document Model (C)

Define these types in a public header `udoc.h` (or `udoc/document.h`).

```c
typedef struct UdocBlock {
    char *text;                 /* null-terminated UTF-8 */
    /* Optional future fields (v1 may leave NULL / 0):
       int type;                // heading, para, list_item, table_cell, …
       float bbox[4];           // x0,y0,x1,y1 (normalised or page coords)
    */
} UdocBlock;

typedef struct UdocPage {
    int index;                  /* 0-based */
    UdocBlock *blocks;
    size_t n_blocks;
    char *meta_name;            /* e.g. sheet name; may be NULL */
} UdocPage;

typedef struct UdocMeta {
    char *subject;
    char *sender;
    char *recipients;           /* simple comma-joined for v1 */
    /* extend later as needed */
} UdocMeta;

typedef struct UdocDocument {
    char *origin;               /* original path or URL */
    char *type;                 /* "docx", "pdf", "xlsx", … */
    UdocPage *pages;
    size_t n_pages;
    UdocMeta *meta;             /* NULL for most formats */
} UdocDocument;
```

**Memory ownership**

- Every string and array is owned by the `UdocDocument`.
- Provide `udoc_document_free(UdocDocument *doc)`.
- Prefer a simple arena allocator per document for v1 to keep free logic trivial.

---

## 4. Supported Input Formats (v1)

Map 1:1 to the original plugin’s working extractors:

| Extension | Internal type | Parser source |
|-----------|---------------|---------------|
| `.xlsx` | `xlsx` | `opc-parser` |
| `.docx` | `docx` | `opc-parser` |
| `.pptx` | `pptx` | `opc-parser` |
| `.xls`  | `xls`  | `xls-parser` / `olecf-parser` |
| `.doc`  | `doc`  | `olecf-parser` |
| `.ppt`  | `ppt`  | `olecf-parser` |
| `.pdf`  | `pdf`  | `pdfium-parser` |
| `.msg`  | `msg`  | `mime-parser` / `olecf` |
| `.eml`  | `eml`  | `mime-parser` |
| `.html` / `.htm` | `html` | `tidy-parser` |
| `.txt`  | `txt`  | `txt-parser` |
| `.md`   | `md`   | `md-parser` |

**Detection order:** explicit `--from` filter → file extension → (optional) magic-byte sniff.

Password, charset and codepage options must be forwarded exactly as the original plugin expects.

---

## 5. Output Formats (v1)

| `--to` value | File extension | Description |
|--------------|----------------|-------------|
| `text` | `.txt` | Plain concatenated text (one page/slide/sheet per section or continuous). |
| `md` | `.md` | Lightweight Markdown. Headings from structure if available; otherwise plain paragraphs. Tables rendered as Markdown tables when the parser supplies cell data. |
| `json` | `.json` | Simplified document JSON (see schema below). Not full DoclingDocument. |
| `chunks` | `.chunks.jsonl` | One JSON object per line (token-aware chunks). |

### 5.1 JSON schema (simplified)

```json
{
  "origin": "path/or/url",
  "type": "docx",
  "meta": { ... },
  "pages": [
    {
      "index": 0,
      "name": "Sheet1",
      "blocks": [
        { "text": "..." }
      ]
    }
  ]
}
```

This is deliberately close to the original plugin’s `Extract Output Object` shape so existing consumers can migrate easily.

### 5.2 Chunks JSONL

Each line:

```json
{
  "text": "the chunk text",
  "tokens": [123, 456, ...],          // optional, when tokenizer available
  "seq_id": 0,
  "page_index": 0,
  "origin": "..."
}
```

---

## 6. Chunking

Reuse / port the existing `LlamaChunker` (`chunker.h` / `chunker.cpp`).

**Requirements**

- Load GGUF **vocabulary only** (no weights).
- Exact token counts (not character approximations).
- Configurable:
  - `target_len` / `tokens_length` (default 1024)
  - `overlap_ratio` (0.0 < ratio < 1.0, default 0.09)
  - `token_padding` + pooling mode (`mean` / `cls` / `last`)
- When no tokenizer is supplied, fall back to a simple character/sentence splitter and emit a warning (or refuse `--to chunks` with a clear error).

Expose a pure C API:

```c
typedef struct UdocChunker UdocChunker;

UdocChunker *udoc_chunker_create(const char *gguf_path, char **err);
void         udoc_chunker_free(UdocChunker *c);

typedef struct {
    uint32_t target_len;
    float    overlap_ratio;
    bool     token_padding;
    int      pooling_mode;   /* 0=mean, 1=cls, 2=last */
} UdocChunkParams;

/* Returns array of chunks; caller frees with udoc_chunks_free */
UdocChunk *udoc_chunk(UdocChunker *c, const char *text,
                      const UdocChunkParams *params, size_t *n_out);
```

---

## 7. CLI Interface

### 7.1 Synopsis

```
udoc [OPTIONS] SOURCE [SOURCE ...]
```

`SOURCE` may be a file, a directory, or (future) a URL.

### 7.2 Options

```
--from FORMAT          Repeatable. Restrict input formats.
                       Values: xlsx,docx,pptx,xls,doc,ppt,pdf,msg,eml,html,txt,md
                       Default: all supported.

--to FORMAT            Repeatable. Output formats.
                       Values: text, md, json, chunks
                       Default: md

--output DIR           Output directory (created if missing). Default: .

--output-file PATH     Write exactly one result to PATH.
                       Only valid with a single source and a single --to.

--password PASS        Password for protected Office / PDF files.

--charset NAME         Charset for .xls (default iso-8859-1).
--codepage N           Codepage for .doc/.ppt/.msg (default 1252).

--unique-values        Skip duplicate cell/paragraph values.
--max-paragraph-length N
                       Limit paragraphs per page/sheet (-1 = unlimited).

--chunks-max-tokens N  (default 1024)
--chunks-overlap R     (default 0.09)
--chunks-tokenizer PATH.gguf
--chunks-padding       Enable token padding of final chunk.
--chunks-pooling MODE  mean | cls | last  (default mean)

-v, --verbose          Increase verbosity.
--abort-on-error       Stop on first failure (default: continue and report).
-h, --help
--version
```

### 7.3 Behaviour

- Multiple `--to` values produce multiple files per source (`report.md`, `report.json`, `report.chunks.jsonl`).
- Directory sources are walked recursively; only files matching the allowed `--from` extensions are processed.
- Exit code: 0 if all succeeded, 1 if any failed (unless `--abort-on-error` was used and aborted early).

### 7.4 Examples

```bash
# Single PDF → Markdown + chunks
udoc report.pdf --to md --to chunks \
     --chunks-tokenizer models/tokenizer.gguf \
     --output ./out

# Batch Office documents
udoc ./inbox --from docx --from xlsx --to json --to text

# Exact Docling-style invocation shape
udoc myfile.pdf --to json --to md --output ./scratch
```

---

## 8. Parser Extraction Work

### 8.1 Source of truth

Repository: https://github.com/miyako/4d-plugin-extract

Important directories:

- `parsers/` – all format-specific code
- `chunker.h` / `chunker.cpp`
- `4DPlugin-Universal-Document-Parser.*` – glue (to be discarded)

### 8.2 Required changes per parser

For every `*-parser.cpp` / `*.h`:

1. Remove all includes of `4DPluginAPI.h`, `C_TEXT.h`, `4DPlugin-JSON.h`, etc.
2. Change the entry point from returning `PA_ObjectRef` / filling 4D collections to filling a `UdocDocument *`.
3. Replace every `PA_CollectionRef` / `PA_ObjectRef` construction with direct allocation into the C model.
4. Keep the existing low-level libraries (libopc, libolecf, PDFium, Tidy, …) intact.
5. Preserve password / charset / codepage handling.

Suggested new signatures:

```c
/* Returns 0 on success, non-zero error code on failure.
   On success *doc_out is allocated and must be freed by the caller. */
int opc_parse(const uint8_t *data, size_t len,
              const UdocParseOptions *opts,
              UdocDocument **doc_out,
              char **err_msg);

int pdfium_parse(...);
int olecf_parse(...);
/* etc. */
```

### 8.3 Known issues to address while extracting

- PDFium is not thread-safe → either serialise all PDF calls with a global mutex or document that concurrent PDF conversion is unsupported.
- RTF constant exists but has no implementation → do not advertise RTF in v1.
- Silent failures in the original code → replace with explicit error codes + messages.
- Intel macOS tokenizer backend is incomplete → test and, if necessary, document the limitation.

---

## 9. Build System & Static Linking

### 9.1 Recommended tooling

- CMake 3.20+ (or Meson).
- C++17 for the parser/chunker objects.
- C11 for the public API and CLI.

### 9.2 Vendored / static libraries

| Library | Purpose | Notes |
|---------|---------|-------|
| PDFium | PDF text extraction | Pre-built static libs or build from source |
| libopc + cybozu | OOXML | Already used by the plugin |
| libolecf | Binary Office | |
| HTML Tidy | HTML | |
| zlib / minizip-ng | OPC container | |
| jsoncpp or cJSON | JSON output | Prefer cJSON for pure-C surface |
| llama.cpp (vocab only) | Tokenizer | Extremely stripped build |

All must be compiled as static libraries and linked into the final binary with `-static` (Linux) / equivalent flags on macOS and Windows.

### 9.3 Binary size expectation

A realistic static binary will be **30–80 MB** depending on PDFium and the tokenizer. This is acceptable for the stated “no dependencies” goal.

### 9.4 Continuous integration

Provide GitHub Actions (or equivalent) that produce:

- Linux x86_64 static binary
- macOS universal (or separate arm64/x86_64)
- Windows x64 static binary

---

## 10. Error Handling

- Every public function that can fail returns an `int` error code.
- Optional `char **err_msg` out-parameter (caller frees).
- CLI maps error codes to human-readable messages and non-zero exit status.
- Never swallow errors silently (the original plugin’s biggest usability problem).

Suggested error codes (extend as needed):

```c
enum {
    UDOC_OK = 0,
    UDOC_ERR_IO,
    UDOC_ERR_FORMAT,
    UDOC_ERR_PASSWORD,
    UDOC_ERR_TOKENIZER,
    UDOC_ERR_NOMEM,
    UDOC_ERR_UNSUPPORTED,
    UDOC_ERR_INTERNAL
};
```

---

## 11. Implementation Phases

### Phase 0 – Scaffolding (1–2 days)
- CMake project skeleton.
- `udoc.h` with the document model and free functions.
- Trivial CLI that only prints help / version.

### Phase 1 – Text & Markdown path (3–5 days)
- Extract `txt-parser` and `md-parser`.
- Implement `text` and `md` exporters.
- End-to-end CLI for `.txt` / `.md` files.

### Phase 2 – Chunker (2–4 days)
- Port `LlamaChunker` behind a C API.
- `--to chunks` + all chunk-related flags.
- Golden tests against known GGUF tokenizers.

### Phase 3 – OOXML (docx / xlsx / pptx) (1 week)
- Extract `opc-parser`.
- Password support.
- JSON exporter.

### Phase 4 – PDF (3–5 days)
- Extract `pdfium-parser`.
- Thread-safety policy (mutex or documented limitation).

### Phase 5 – Binary Office + Email + HTML (1–2 weeks)
- `olecf-parser`, `xls-parser`, `mime-parser`, `tidy-parser`.
- Meta extraction for `.msg` / `.eml`.

### Phase 6 – Polish
- Directory recursion, progress reporting, `--abort-on-error`.
- Full static builds for all target platforms.
- Documentation and example scripts.
- Comparison tests against the original 4D plugin outputs.

---

## 12. Testing Strategy

1. **Unit tests** for the document model and free functions.
2. **Parser golden tests** – for each format, a small set of fixture files and expected text / JSON.
3. **Chunker tests** – verify exact token counts and overlap behaviour against a known GGUF.
4. **CLI integration tests** – scripted invocations that check exit codes and output files.
5. **Regression** – where possible, compare text extraction results with the original 4D plugin on the same inputs.

Keep fixtures small and under version control. Do not commit large PDFs or Office files.

---

## 13. Documentation Deliverables

- `README.md` – install, quick start, CLI reference.
- `ARCHITECTURE.md` – this document (or a condensed version).
- Man page or `--help` that is complete enough to be the primary reference.
- Example shell scripts showing common RAG preprocessing workflows.

---

## 14. Licensing

- The original plugin is MIT.
- All vendored libraries retain their own licenses (PDFium Apache-2.0, Tidy, etc.).
- The new CLI code should also be MIT (or compatible).
- The final binary distribution must include a `THIRD_PARTY_LICENSES` file.

---

## 15. Success Criteria for v1

- [ ] Single static binary runs on a clean machine with no additional packages.
- [ ] `udoc file.docx --to md --to chunks --chunks-tokenizer tok.gguf` produces correct Markdown and token-accurate JSONL.
- [ ] All original plugin formats that actually worked are supported.
- [ ] CLI surface is recognisably Docling-like.
- [ ] Clear error messages; no silent failures.
- [ ] Memory is freed cleanly (ASan / Valgrind clean on the test suite).

---

## Appendix A – Mapping from Original Plugin Options

| Original plugin | New CLI / API |
|-----------------|---------------|
| `Extract Document *` constants | `--from` / automatic detection |
| `Extract Output Object` | `--to json` |
| `Extract Output Text` | `--to text` |
| `Extract Output Collection` | `--to chunks` (flat) |
| `Extract Output Collections` | `--to chunks` (with page grouping via metadata) |
| `Extract SET OPTION (tokenizer)` | `--chunks-tokenizer` |
| `tokens_length` | `--chunks-max-tokens` |
| `overlap_ratio` | `--chunks-overlap` |
| `token_padding` + `pooling_mode` | `--chunks-padding` + `--chunks-pooling` |
| `unique_values_only` | `--unique-values` |
| `max_paragraph_length` | `--max-paragraph-length` |
| `password` / `charset` / `codepage` | same flag names |

---

## Appendix B – Future Extensions (post-v1)

- Hierarchical / sentence-aware chunkers in addition to fixed-token.
- Basic table structure → proper Markdown / JSON tables.
- Optional OCR backend (still static).
- Streaming mode for very large files.
- Docling-compatible JSON subset that can be loaded by `docling-core` with reduced fidelity.
- Windows ARM64 and Linux musl static builds.

---

**End of specification.**  
Any deviation from the intermediate model, CLI surface, or static-linking requirement must be discussed and documented before implementation proceeds.
```