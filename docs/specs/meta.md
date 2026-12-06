# Extract CLI — Developer Specification

**Project:** `extract` — C CLI for document extraction and RAG preprocessing
**Version:** 0.1.0-draft
**Date:** 2026-12-05
**Status:** Ready for implementation
**Audience:** C developer(s) implementing the CLI from scratch, reusing parsers from `4d-plugin-extract`
**Source repos to read first:**
- `https://github.com/miyako/4d-plugin-extract` — parser source, chunker, README behavior contract
- `https://docling-project.github.io/docling/usage/supported_formats/` — input/output format contract
- `https://docling-project.github.io/docling/reference/cli/` — CLI contract
- `https://docling-project.github.io/docling/concepts/docling_document/` — DoclingDocument contract

---

## 1. Goal and Non-Goals

### 1.1 Goal

Build a single-binary CLI, written in C, with no runtime dependencies, that:

1. Reuses the document parsers from `4d-plugin-extract`.
2. Produces the same output formats as Docling, for the formats in scope.
3. Uses CLI syntax compatible with `docling convert` where practical.
4. Preserves the plugin's distinctive feature: token-accurate chunking driven by a GGUF tokenizer, for a `llama.cpp` / embeddings pipeline.
5. Replaces the plugin's crude JSON with a Docling-like intermediate representation (IR) that can drive all exporters consistently.

### 1.2 Non-Goals for v1

Do NOT implement in v1:

- OCR, VLM layout, table-structure ML models, ASR, picture enrichment, chart extraction.
- Remote conversion (`docling convert-remote`), model download, Hugging Face download.
- Image, audio, video input. Audio/video on slides is out of scope.
- AFP, EBCDIC, BoxNote, iCalendar, USPTO/JATS/XBRL XML, MediaWiki XML, DocLang archive input, unless listed as Phase 4 stretch.
- OOXML Agile encryption, legacy Office RC4 crypto. Return a clear `ENCRYPTED` error.
- Full PDFium replacement in v1 if PDFium is already working. Provide a builtin fallback behind an interface, see Section 7.5.

If a user passes a Docling flag that maps to a non-goal, the CLI must error with `unsupported in this build`, never silently ignore it.

### 1.3 Definition of "Static, No Dependencies"

Two separate promises:

1. **No runtime dependencies:** no Python, no LibreOffice, no network, no dynamically loaded `.dll` / `.so` / `.dylib`, no Hugging Face download, no model download.
2. **Vendored build dependencies allowed:** small amalgamated C sources compiled into the binary. This is still static, but it is not zero code. Document every vendored file with license and version in `third_party/NOTICE.md`.

Per-OS static story:

| Target | Build requirement |
| --- | --- |
| Linux | `musl-gcc -static` for portable binary. Do NOT rely on `glibc -static` for DNS/NSS/locale behavior. |
| macOS | Fully static is not supported because `libSystem` must stay dynamic. Ship universal binary (`arm64` + `x86_64`), set `-mmacosx-version-min`, static CRT where possible, no Homebrew dylibs. |
| Windows | `/MT` static CRT, no `vcruntime` redist. |

The binary must run after copying the single file to a clean machine with no other files except the input document and, for chunking, the GGUF tokenizer file.

### 1.4 Definition of "Same Output Formats as Docling"

Same formats means same file extensions, same CLI `--to` names, and same semantics for the formats in scope. It does NOT mean byte-identical output to Python Docling for every document. The acceptance bar is:

- `json` loads in Python `docling-core` via `DoclingDocument.load_from_json` for the test corpus, and round-trips to the same Markdown via the CLI's own exporters.
- `md`, `html`, `text`, `chunks` are deterministic and derived from the same IR, so they agree with each other.
- `chunks` JSONL has the same fields Docling users expect: text, contextualized text, headings, page numbers, token count, item refs.

See Section 10 for per-format acceptance.

---

## 2. Scope: Input and Output Formats

### 2.1 Input formats, v1 (must)

These are the plugin's formats, plus fixes:

| Ext | Name | Parser family | v1 requirement |
| --- | --- | --- | --- |
| `.pdf` | PDF | PDFium + builtin fallback | Text layer only. No OCR. Page boxes if available. |
| `.docx` | Word OOXML | ZIP + XML | Paragraphs, headings, lists, tables, footnotes, captions. |
| `.xlsx` | Excel OOXML | ZIP + XML | Sheets, shared strings, merged cells, dates, numbers as text. |
| `.pptx` | PowerPoint OOXML | ZIP + XML | Slides, notes, placeholders, tables, text boxes. |
| `.doc` | Word legacy | CFB + Word Binary | Keep existing parser, add bounds checks. |
| `.xls` | Excel legacy | CFB + BIFF | Keep existing parser, add bounds checks. |
| `.ppt` | PowerPoint legacy | CFB + records | Keep existing parser, add bounds checks. |
| `.msg` | Outlook MSG | CFB + MAPI | Fix Object-format body loss. See Section 7.7. |
| `.eml` | MIME mail | MIME parser | Fix Object-format `From:` failure. See Section 7.7. |
| `.html`, `.xhtml` | HTML | HTML parser | Headings, lists, tables, code, links. Strip script/style. |
| `.txt` | Plain text | Text | BOM + encoding detection, see Section 7.8. |
| `.md` | Markdown | Markdown parser | Parse to IR, then re-emit normalized Markdown. Do NOT leave raw Markdown syntax in `text` fields. |
| `.csv` | CSV | CSV parser | First row is header if it looks like header, else data. Quote handling per RFC 4180. |
| `.rtf` | RTF | RTF parser | NEW. Must be implemented. The plugin declares it but has no extractor. Return `UNSUPPORTED` is not acceptable in v1. Implement a minimal RTF reader: control words, groups, `\par`, `\pard`, font table skip, picture skip, Unicode `\uN`. |

### 2.2 Input formats, Phase 4 (stretch, do not block v1)

- `.odt`, `.ods`, `.odp` (ODF, ZIP + XML, reuse OOXML engine)
- `.epub` (ZIP + XHTML, reuse HTML engine)
- `.mhtml`, `.mht` (MIME + HTML)
- `.asciidoc`, `.adoc` (AsciiDoc, minimal headings/lists/code/tables)
- `.tex` (LaTeX, minimal sections, paragraphs, formulas as formula items)
- `.wiki`, `.wikitext` (MediaWiki, minimal)
- `.json` (Docling JSON input, round-trip: parse Docling JSON into IR, re-export)

Explicitly out of v1 and Phase 4: images, audio, video, AFP, EBCDIC, BoxNote, iCalendar, USPTO/JATS/XBRL, MediaWiki XML.

### 2.3 Output formats, v1 (must)

Docling `--to` values:

| `--to` | File ext | Priority | Notes |
| --- | --- | --- | --- |
| `md` | `.md` | Must | Default. |
| `json` | `.json` | Must | Lossless DoclingDocument. Flagship parity target. |
| `yaml` | `.yaml` | Must | Same IR as JSON, YAML serializer. |
| `html` | `.html` | Must | Single file. |
| `html_split_page` | `.pNNN.html` | Must | One file per page. Naming: `<stem>.p001.html`. |
| `text` | `.txt` | Must | Plain text, no Markdown markers. |
| `doctags` | `.doctags` | Must | DocTags markup from IR labels. |
| `vtt` | `.vtt` | Should | One cue per page or section for text docs. See Section 10.8. |
| `doclang` | `.doclang.xml` | Should | DocLang XML serializer from IR. Pin spec version. |
| `dclx` | `.dclx` | Should | ZIP of DocLang XML + images. Reuse ZIP writer. |
| `chunks` | `.chunks.jsonl` | Must | JSONL, see Section 9. |
| `latex` | `.tex` | Should | Standalone `.tex`, images as placeholders. |

All output formats must be derived from the same IR in a single conversion. Do not re-parse the input per exporter.

---

## 3. Repository Layout

Create a new repo, e.g. `extract-cli`. Do NOT fork the 4D plugin repo. Vendor or submodule the parser code after extraction, see Section 4.

```
extract-cli/
  README.md
  SPEC.md                  # this file, kept in repo
  LICENSE
  third_party/NOTICE.md    # license for every vendored file
  CMakeLists.txt
  Makefile                 # thin wrapper over CMake, for `make` users
  include/
    extract/
      extract.h            # public C API, see Section 5
      error.h
      ir.h
      tokenizer.h
      chunker.h
      export.h
  src/
    main.c                 # CLI only, no parsing logic
    cli.c / cli.h          # arg parsing, batch, exit codes
    core/
      arena.c / arena.h
      utf8.c / utf8.h
      error.c
      ir.c
      json_writer.c        # hand-rolled, no dependency
      yaml_writer.c
      html_escape.c
      md_escape.c
    io/
      file.c               # FILE*, stdin/stdout, limits
      zip.c                # vendored miniz + limits wrapper
      xml_sax.c            # SAX parser + DTD reject + limits
      cfb.c                # OLE2 CFB reader
      mime.c               # MIME / EML parser
      html_parser.c
      md_parser.c
      csv_parser.c
      rtf_parser.c
    parsers/
      pdf.c                # backend interface
      pdf_pdfium.c
      pdf_builtin.c
      docx.c
      xlsx.c
      pptx.c
      ooxml_common.c
      doc.c
      xls.c
      ppt.c
      msg.c
      eml.c
      html.c
      txt.c
      md.c
      csv.c
      rtf.c
    tokenizer/
      gguf.c               # GGUF KV + tensor header parser
      tokenizer.c          # BPE + SPM, see Section 8
      tokenizer_llama.cpp  # OPTIONAL shim, see Section 8.4
    chunker/
      hierarchical.c
      hybrid.c
      token_sliding.c
    export/
      export_md.c
      export_json.c
      export_yaml.c
      export_html.c
      export_text.c
      export_doctags.c
      export_doclang.c
      export_dclx.c
      export_vtt.c
      export_latex.c
      export_chunks.c
  vendor/
    miniz.c / miniz.h      # ZIP + inflate, single-file
    # Add only what is approved in Section 6. No other vendor code without review.
  tests/
    fixtures/              # sample docs, one per format, small
    golden/                # expected .md, .json, .chunks.jsonl
    unit/                  # C unit tests
    parity/                # tokenizer + docling parity scripts
    fuzz/                  # fuzz targets
  tools/
    check_golden.py
    validate_docling_json.py  # loads CLI JSON with docling-core
  .github/workflows/
    build.yml              # linux-musl, macos-universal, windows-MT
    test.yml
```

Rules:

- `src/main.c` and `src/cli.c` must contain no parser logic. They parse args, open files, call `libextract-core`, write outputs, set exit codes.
- No file in `src/core`, `src/io`, `src/parsers`, `src/tokenizer`, `src/chunker`, `src/export` may include 4D headers or use 4D types.
- No parser may do I/O except through `file.c` with limits. No parser may call `exit()`, `abort()` on bad input, or print to stdout/stderr except via error return.
- All parsers must be re-entrant and thread-safe except PDFium, which must be serialized with a global mutex in `pdf_pdfium.c`. Document this.

---

## 4. Extraction: From 4D Plugin to Pure C Core

### 4.1 What to reuse

Reuse from `4d-plugin-extract`:

- OOXML part selection: which ZIP entries to read for docx/xlsx/pptx, how to resolve `.rels`, `sharedStrings`, styles, slides.
- Legacy CFB parsing logic, BIFF record handling, Word Binary handling, PPT record handling.
- MSG MAPI property parsing.
- PDF text extraction ordering, if the plugin has page ordering logic.
- Chunker sliding-window logic, as the legacy `token-sliding` chunker, see Section 9.3.
- GGUF tokenizer loading logic, if it already parses tokenizer metadata. If it delegates to llama.cpp, keep the delegation as the shim in Section 8.4, do not copy llama.cpp source into this repo.

### 4.2 What to change during extraction

1. **Remove 4D types.** Replace `C_TEXT`, `C_COLLECTION`, `C_OBJECT`, `4D.File` with C structs in Section 5. The plugin's `Extract` function becomes a thin wrapper that converts IR to 4D objects. The CLI does not use that wrapper.
2. **Replace `success: false` with structured errors.** See Section 5.2. Every parser returns `ExtractError`.
3. **Replace global tokenizer with explicit tokenizer handle.** See Section 8. No global mutable tokenizer. The CLI loads a tokenizer once, passes the handle to chunking. Multiple conversions in one process must not share mutable state.
4. **Replace silent fallbacks with explicit errors or warnings.** See Section 5.3.
5. **Add limits to every parser.** See Section 12.
6. **Fix known plugin bugs, do not port them.** See Section 7.7 and Section 13.

### 4.3 Extraction checklist

For each parser file, the developer must produce:

- [ ] Pure C file in `src/parsers/` with no 4D include.
- [ ] Function signature: `int parser_parse(ExtractCtx *ctx, const char *path, FILE *in, Document *out, ExtractError *err);`
- [ ] Unit test with at least 3 fixtures: normal, empty, malformed/truncated.
- [ ] Golden output for at least 1 fixture.
- [ ] Fuzz target that runs 10k iterations without crash, hang, or OOM.
- [ ] Documentation of what the parser does NOT handle, in `README.md` per parser.

Do not mark a parser as done until its fuzz target passes.

---

## 5. Core API and IR

### 5.1 Public C API (`include/extract/extract.h`)

```c
#ifndef EXTRACT_H
#define EXTRACT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ExtractCtx ExtractCtx;
typedef struct Document Document;
typedef struct Tokenizer Tokenizer;
typedef struct ChunkList ChunkList;
typedef struct ExtractError ExtractError;

/* Context: limits, options, allocator. One per conversion batch. */
ExtractCtx *extract_ctx_new(void);
void extract_ctx_free(ExtractCtx *ctx);
void extract_ctx_set_limits(ExtractCtx *ctx, const ExtractLimits *limits);
void extract_ctx_set_password(ExtractCtx *ctx, const char *password);
void extract_ctx_set_charset(ExtractCtx *ctx, const char *charset);
void extract_ctx_set_codepage(ExtractCtx *ctx, int codepage);

/* Parse: path or stream. `format_hint` is extension without dot, e.g. "docx", or NULL for sniffing. */
int extract_parse_file(ExtractCtx *ctx, const char *path, const char *format_hint, Document **out, ExtractError *err);
int extract_parse_stream(ExtractCtx *ctx, FILE *in, const char *format_hint, const char *display_name, Document **out, ExtractError *err);

/* Document lifetime */
void extract_document_free(Document *doc);

/* Tokenizer */
int extract_tokenizer_load_gguf(const char *gguf_path, Tokenizer **out, ExtractError *err);
void extract_tokenizer_free(Tokenizer *tok);
int extract_tokenizer_encode(Tokenizer *tok, const char *utf8_text, int add_special, int32_t **out_ids, size_t *out_n, ExtractError *err);
int extract_tokenizer_decode(Tokenizer *tok, const int32_t *ids, size_t n, char **out_text, ExtractError *err);
int extract_tokenizer_vocab_size(Tokenizer *tok);
int extract_tokenizer_bos_id(Tokenizer *tok);
int extract_tokenizer_eos_id(Tokenizer *tok);

/* Chunking */
int extract_chunk_hierarchical(Document *doc, ChunkList **out, ExtractError *err);
int extract_chunk_hybrid(Document *doc, Tokenizer *tok, const HybridOptions *opts, ChunkList **out, ExtractError *err);
int extract_chunk_token_sliding(Document *doc, Tokenizer *tok, const SlidingOptions *opts, ChunkList **out, ExtractError *err);
void extract_chunk_list_free(ChunkList *list);

/* Export: `format` is "md", "json", "yaml", "html", "html_split_page", "text", "doctags", "doclang", "dclx", "vtt", "latex", "chunks". */
int extract_export(Document *doc, ChunkList *chunks_or_null, const char *format, const ExportOptions *opts, FILE *out, ExtractError *err);

#ifdef __cplusplus
}
#endif
#endif
```

Notes:

- Return `0` on success, non-zero on error. On error, `*err` must be filled. Never return success with empty output when the caller asked for chunking without a tokenizer.
- `FILE *` is the only I/O type in the public API. No 4D types, no C++ types.
- C99 is the target. Do not use C11 `_Generic`, VLA, or C++ features in `src/` except in the optional llama.cpp shim, which must be isolated in its own file and guarded by a build flag.

### 5.2 Error model (`include/extract/error.h`)

```c
typedef enum {
  EXT_OK = 0,
  EXT_ERR_NOT_FOUND = 1,
  EXT_ERR_UNSUPPORTED_FORMAT = 2,
  EXT_ERR_ENCRYPTED = 3,
  EXT_ERR_TOO_LARGE = 4,
  EXT_ERR_BAD_FORMAT = 5,
  EXT_ERR_TRUNCATED = 6,
  EXT_ERR_TOKENIZER_MISSING = 7,
  EXT_ERR_TOKENIZER_BAD = 8,
  EXT_ERR_IO = 9,
  EXT_ERR_OUT_OF_MEMORY = 10,
  EXT_ERR_INVALID_ARG = 11,
  EXT_ERR_UNSUPPORTED_BUILD = 12
} ExtractErrorCode;

typedef struct {
  ExtractErrorCode code;
  char *message;    /* one line, human readable, e.g. "encrypted OOXML not supported" */
  char *detail;     /* file, part name, offset, parser name */
  char *suggestion; /* what to try next, e.g. "provide --pdf-password or use --fail-on never" */
} ExtractError;
```

CLI mapping:

- `EXT_ERR_NOT_FOUND`, `BAD_FORMAT`, `TRUNCATED`, `ENCRYPTED`, `TOO_LARGE` -> exit 1, unless `--fail-on never`.
- `EXT_ERR_INVALID_ARG` -> exit 2.
- `EXT_ERR_UNSUPPORTED_BUILD` -> exit 1 with message `unsupported in this build: <flag>`.

The error must be printed to stderr as:

```
extract: <display_name>: <code_name>: <message> (<detail>)
```

And, in batch mode, also appended to the batch error manifest, see Section 11.4.

### 5.3 Warnings and Provenance

Every `Document` must carry:

```c
typedef struct {
  char *parser_name;      /* e.g. "docx", "pdf_pdfium" */
  char *parser_version;   /* CLI version + parser version */
  char *origin_filename;
  char *origin_mimetype;
  char *input_sha256;     /* hex, of input bytes, if available */
  int page_count;
  int warning_count;
  char **warnings;        /* e.g. "truncated sheet 3 at max_rows", "dedup removed 12 duplicate rows" */
} Provenance;
```

Rules:

- Truncation, dedup, encoding fallback, and missing tokenizer must be warnings, never silent.
- Warnings must be emitted to stderr in verbose mode, and included in JSON output under `metadata.warnings` if the format supports it.
- If a parser drops content due to a limit, it must set a warning and set `is_partial = 1` on the Document. The CLI must then respect `--fail-on partial`.

### 5.4 Intermediate Representation (IR)

The IR is the single source of truth for all exporters. Do not let exporters re-parse the input.

```c
typedef enum {
  ITEM_TITLE,
  ITEM_SECTION_HEADER,
  ITEM_PARAGRAPH,
  ITEM_LIST_ITEM,
  ITEM_TABLE,
  ITEM_PICTURE,
  ITEM_CODE,
  ITEM_FORMULA,
  ITEM_CAPTION,
  ITEM_FOOTNOTE,
  ITEM_PAGE_BREAK,
  ITEM_KEY_VALUE
} ItemKind;

typedef struct {
  char *id;              /* stable, e.g. "texts/12" */
  ItemKind kind;
  int level;             /* heading level, 0 if not a heading */
  char *text;            /* UTF-8, normalized, no raw Markdown syntax for .md input */
  char *orig_text;       /* optional, for code / md source */
  int page_no;           /* 1-based, 0 if unknown */
  float bbox[4];         /* x0,y0,x1,y1, or -1 if unknown */
  int is_furniture;      /* 1 = header/footer, 0 = body */
  char **headings;       /* heading path, e.g. ["Chapter 1", "Section 1.2"] */
  int n_headings;
  char *parent_ref;      /* e.g. "#/groups/3" */
  char **child_refs;
  int n_children;
  char *label;           /* Docling label: "title", "section_header", "list_item", etc. */
} TextItem;

typedef struct {
  char *id;              /* e.g. "tables/0" */
  int n_rows;
  int n_cols;
  char ***cells;         /* UTF-8, row-major, cells[r][c] */
  char *caption;
  int page_no;
  float bbox[4];
  char *parent_ref;
} TableItem;

typedef struct {
  char *id;              /* e.g. "pictures/0" */
  char *caption;
  char *placeholder;     /* e.g. "[Picture: Figure 1]" */
  int page_no;
  float bbox[4];
  /* Image bytes are optional. For v1, placeholder only unless --image-export-mode embedded. */
  unsigned char *image_bytes;
  size_t image_len;
  char *image_mimetype;  /* e.g. "image/png" */
} PictureItem;

typedef struct {
  char *id;              /* e.g. "groups/0" */
  char *label;           /* "list", "section", "chapter" */
  char **child_refs;
  int n_children;
  char *parent_ref;
} GroupItem;

typedef struct {
  TextItem *texts; int n_texts; int cap_texts;
  TableItem *tables; int n_tables; int cap_tables;
  PictureItem *pictures; int n_pictures; int cap_pictures;
  GroupItem *groups; int n_groups; int cap_groups;
  /* Body and furniture are GroupItems that own the tree. */
  GroupItem body;
  GroupItem furniture;
  Provenance provenance;
  int is_partial;
} Document;
```

IR rules:

- Every item gets a stable ID. IDs must be deterministic for the same input. No random IDs, no pointer addresses.
- Headings are real items, not bold text. `break_by_section` is a special case of heading parsing, not a Markdown-only hack.
- Tables stay tables in the IR, even if Markdown flattens them. Do not convert a table to paragraphs and then try to reconstruct it for JSON.
- Pictures are items with placeholder, caption, and optional image bytes. For v1 text-first, emit placeholders unless `--image-export-mode embedded`.
- Furniture (headers, footers, page numbers) goes to `furniture`, not into the middle of body text.
- Lists are groups: a `GroupItem` with label `list` owns `list_item` TextItems as children. Do not emit list items as flat paragraphs without grouping.
- Reading order is the order of children in `body`. Exporters must walk `body`, not the raw `texts` array order, unless the format is explicitly flat.
- Page numbers are 1-based. If a format has no pages (e.g. `.txt`, `.md`), use `page_no = 1` for all items, or `0` if the exporter must not claim pagination. Document the choice per parser in its README.

### 5.5 Memory and UTF-8

- Use an arena allocator per conversion. All IR strings are allocated from the arena, freed in one call. No per-string `malloc`/`free` in parsers except for tokenizer and image bytes, which have explicit free functions.
- All text in IR is UTF-8. Parsers must convert from source encoding to UTF-8. Invalid UTF-8 in input must be replaced with U+FFFD and warned, never crash, never emit invalid UTF-8 in JSON/Markdown.
- JSON writer must escape `"`, `\`, control chars as `\u00XX`, and must not emit raw control bytes. YAML writer must quote strings that look like numbers, booleans, or contain `:` / `#`.
- HTML writer must escape `&`, `<`, `>`, `"`, `'`. Markdown writer must escape characters that would change meaning when re-parsed, e.g. `#` at line start, `|` in tables, backticks in code.

---

## 6. Vendored Dependencies (Approved List)

Only these vendored files are approved for v1. Any other vendored code needs a review entry in `third_party/NOTICE.md`.

| Vendored file | Purpose | License check required |
| --- | --- | --- |
| `vendor/miniz.c` / `miniz.h` | ZIP reading, inflate (FlateDecode) | MIT, keep header |
| `vendor/` PDFium, if kept | PDF text extraction | BSD, keep license, isolate in `pdf_pdfium.c` |

Do NOT vendor:

- `libxml2`, `libexpat`, `zlib` as dynamic deps. Write the SAX parser in-house for v1, or vendor a single-file XML parser only after review.
- `llama.cpp` source. If you use it, link it as a separate static library via the shim, see Section 8.4, do not copy its source into this repo.
- Any HTTP, Hugging Face, or tokenizer download code.

Build must fail if a vendored file is missing. Do not silently fall back to system libs.

---

## 7. Parsers: Per-Format Requirements

### 7.1 Common parser contract

Every parser must:

1. Accept `ExtractCtx`, `path` or `FILE *`, `Document *out`, `ExtractError *err`.
2. Return `0` on success, non-zero on error, with `err` filled.
3. Respect all limits in Section 12. On limit hit, set `is_partial = 1`, add a warning, and return success unless the limit is a hard security limit (e.g. ZIP bomb ratio), in which case return `EXT_ERR_TOO_LARGE`.
4. Never crash on truncated, empty, or random bytes. Fuzz targets must prove this.
5. Produce deterministic IR: same input bytes -> same IR, same IDs, same order.
6. Record provenance: parser name, page count, warnings.

### 7.2 OOXML: DOCX, XLSX, PPTX

Common:

- Read ZIP central directory, validate entry count and sizes before decompressing.
- Reject any OOXML part containing `<!DOCTYPE` (DTD). This is a security rule from the plugin. Return a warning and skip that part, do not abort the whole doc unless all parts are rejected.
- Resolve `.rels` for images, hyperlinks, and slide layouts.
- Handle `w:ins`, `w:del` in DOCX: include inserted text, exclude deleted text, warn if tracked changes are present.
- Handle shared strings, inline strings, and rich text runs. Concatenate runs in order, preserve spaces via `xml:space="preserve"`.

DOCX:

- Map `pStyle` to heading levels: `Title` -> `ITEM_TITLE`, `Heading1`..`Heading6` -> `ITEM_SECTION_HEADER` with level, `ListParagraph` -> `ITEM_LIST_ITEM`, `Code` / `Preformatted` -> `ITEM_CODE`, `Caption` -> `ITEM_CAPTION`.
- Tables: `w:tbl` -> `TableItem` with `tblGrid` for column count, `gridSpan` and `vMerge` handling. If a cell spans rows, repeat the text in the IR cell or mark as merged, document the choice.
- Footnotes: `footnotes.xml` -> `ITEM_FOOTNOTE`, linked via parent ref.
- Headers/footers: `header*.xml`, `footer*.xml` -> `furniture`, not body.

XLSX:

- Sheets in workbook order. Each sheet is a logical page. `page_no` = sheet index + 1.
- `sharedStrings.xml` streaming, not DOM. `sheet*.xml` streaming.
- Merged cells: emit merged value in top-left cell, empty in others, or repeat, document choice.
- Dates: convert Excel serial dates to ISO `YYYY-MM-DD` text, with workbook date system (1900 vs 1904) respected.
- Numbers: preserve original text if available, else format with `%.15g` and document it.
- `unique_values_only` (if used): dedup at row level only, warn, do not dedup inside a table cell.

PPTX:

- Slides in presentation order. Each slide is a page. `page_no` = slide number.
- Placeholders: title, body, table, picture. Title placeholder -> `ITEM_TITLE`, body -> `ITEM_PARAGRAPH` or `ITEM_LIST_ITEM` if bullet.
- Notes: `notesSlide*.xml` -> paragraphs after slide content, with heading `Notes` or as footnote items, document choice.
- Tables in shapes: `a:tbl` -> `TableItem`.
- Video/audio on slides: out of scope. Emit a picture placeholder with warning `media not transcribed in this build`.

### 7.3 Legacy Office: DOC, XLS, PPT (CFB)

- Implement `cfb.c` once, reuse for all three plus MSG. CFB reader must bounds-check every sector, directory entry, and stream offset. No `fseek` past EOF, no unchecked `malloc` from header fields.
- DOC: Word Binary File Format. Handle `Fib`, `Clx`, `PlcPcd`, piece table. If piece table is malformed, return `BAD_FORMAT`, not crash.
- XLS: BIFF records. Handle `BOF`, `SHEET`, `DIMENSION`, `ROW`, `LABEL`, `NUMBER`, `RK`, `SST`. Stream `SST` with continuation records. Respect max sheets and max rows limits.
- PPT: PPT records. Handle slide list, text records, placeholder atoms. If slide count exceeds limit, truncate with warning and `is_partial`.
- Password: legacy RC4 crypto is out of scope. If file is encrypted, return `ENCRYPTED` with suggestion to use LibreOffice or provide decrypted file.

### 7.4 PDF

Interface in `pdf.c`:

```c
typedef struct {
  int (*open)(const char *path, FILE *in, void **handle, ExtractError *err);
  int (*page_count)(void *handle, int *out);
  int (*extract_page)(void *handle, int page_no_1based, Document *doc, ExtractError *err);
  void (*close)(void *handle);
} PdfBackend;
```

- `pdf_pdfium.c`: wraps PDFium. Global mutex around all PDFium calls. Must handle password via `--pdf-password`. Must handle broken text layer: if `ToUnicode` is missing, emit warning and fall back to glyph IDs or empty text, never crash.
- `pdf_builtin.c`: minimal builtin parser. Must handle: xref table and xref streams, FlateDecode via miniz, content stream `Tj` / `TJ` / `'` / `"`, `ToUnicode` CMaps, font encoding fallback, page boxes (`MediaBox`, `CropBox`). Must handle linearized PDFs and object streams. If builtin cannot parse a PDF that PDFium can, return `BAD_FORMAT` with suggestion to use `--pdf-backend pdfium`.
- Page boxes: if available, fill `bbox` for text items. If not available, set `bbox = {-1,-1,-1,-1}`.
- Reading order: PDFium order is the source of truth for v1. Do not try to infer columns or layout in v1. Document this limitation.

### 7.5 ODF, EPUB, MHTML (Phase 4)

- ODF: ZIP + XML, same engine as OOXML. `content.xml`, `styles.xml`, `meta.xml`. Map ODF styles to headings, lists, tables.
- EPUB: ZIP + XHTML, reuse HTML parser. `META-INF/container.xml` to find OPF, OPF spine to order chapters. Each spine item is a section, not a page, unless the EPUB has page breaks.
- MHTML: MIME + HTML, reuse MIME and HTML parsers.

### 7.6 Text, Markdown, HTML, CSV

- TXT: BOM detection: UTF-8 BOM, UTF-16 LE/BE BOM, UTF-32. If no BOM, use `--charset` if given, else UTF-8 with replacement. Split on `\n`, `\r\n`, `\r`. Preserve empty lines as paragraph breaks, not as empty paragraphs.
- MD: Parse headings (`#`..`######`), lists (`-`, `*`, `1.`), code fences (```), inline code, links, images, tables (`|`), blockquotes, horizontal rules. Emit `ITEM_CODE` for fenced code, `ITEM_FORMULA` for `$$...$$` if present. Re-emit normalized Markdown in exporter. `break_by_section` means: use headings to create `GroupItem` sections, not a separate code path.
- HTML: Parse with a tolerant HTML parser, not XML parser. Handle unclosed tags, nested tables, entities (`&amp;`, `&nbsp;`, numeric). Map `h1`..`h6` to headings, `ul`/`ol` + `li` to list groups, `table` to `TableItem`, `pre`/`code` to `ITEM_CODE`, `footer` to furniture. Strip `script`, `style`, `nav` unless `--include-nav` is given. For `.eml` HTML bodies, keep `footer` in furniture, as Docling does.
- CSV: RFC 4180, quoted fields with embedded newlines and `""` escapes. Header detection: if first row has no numbers and all cells are non-empty, treat as header and emit as table header, else treat as data. Emit one `TableItem` per file, `page_no = 1`.

### 7.7 Mail: MSG and EML (Fixes Required)

These are known plugin bugs. Do NOT port them.

- MSG: Object format must fill `pages` with body text, not only `meta`. In IR terms, MSG body becomes `TextItem`s in `body`, and `meta` becomes provenance plus a header section: `Subject`, `From`, `To`, `Cc`, `Date`. Attachments are listed as picture placeholders or warnings, not parsed recursively in v1.
- EML: Object format must NOT fail when `From:` is present. Parse `From`, `To`, `Cc`, `Subject`, `Date` with RFC 5322 unfolding and RFC 2047 encoded-word decoding. If a header is malformed, warn and continue, do not fail the whole message.
- EML MIME: handle `multipart/alternative` (prefer plain text, else HTML), `multipart/mixed`, `multipart/related`, nested `message/rfc822` with recursion limit (max 5). Handle `Content-Transfer-Encoding`: `7bit`, `8bit`, `base64`, `quoted-printable`. Handle `charset` per part, with fallback to UTF-8.
- EML calendar: Docling adds calendar parts under a `Calendar` heading. For v1, if an `.ics` part is present, emit it as a `TextItem` with heading `Calendar` and raw text, do not parse iCalendar. Document as v1 limitation.

### 7.8 Encoding and Charset

- CLI flags: `--charset <name>`, `--codepage <n>`. These are overrides, not defaults.
- Detection order for text-like formats: BOM -> `--charset` / `--codepage` -> HTML `<meta charset>` for HTML -> MIME `charset` for EML -> UTF-8 with replacement.
- Legacy defaults: `.xls` charset `iso-8859-1`, `.doc`/`.ppt`/`.msg` codepage `1252` are preserved as fallback when no BOM and no explicit flag, but must be logged as warnings in verbose mode.
- Never emit invalid UTF-8 in IR or output. Replace invalid bytes with U+FFFD and warn.

---

## 8. Tokenizer: GGUF

### 8.1 GGUF file format (what to implement)

GGUF is a binary container: magic `GGUF`, version, tensor count, metadata KV count, then KV pairs, then tensor infos, then tensor data. For tokenizer, tensors are NOT loaded. Only KV metadata is needed.

Required KV keys (all under `tokenizer.ggml.` prefix unless noted):

| Key | Type | Required |
| --- | --- | --- |
| `tokenizer.ggml.model` | string | Yes, e.g. `llama`, `gpt2`, `bert` |
| `tokenizer.ggml.tokens` | array of strings | Yes |
| `tokenizer.ggml.scores` | array of float32 | If present, use for BPE ranking |
| `tokenizer.ggml.token_type` | array of int32 | If present, use for special / control / byte tokens |
| `tokenizer.ggml.merges` | array of strings | For BPE models |
| `tokenizer.ggml.bos_token_id` | uint32 | Yes, or `general.bos_token_id` |
| `tokenizer.ggml.eos_token_id` | uint32 | Yes, or `general.eos_token_id` |
| `tokenizer.ggml.padding_token_id` | uint32 | Optional |
| `tokenizer.ggml.add_bos_token` | bool | Optional, default true for llama, false for gpt2 |
| `tokenizer.ggml.add_eos_token` | bool | Optional, default false |
| `tokenizer.ggml.pre` | string | Optional, e.g. `llama-bpe`, `gpt-2`, `llama-spm` |
| `tokenizer.ggml.add_space_prefix` | bool | Optional, for SPM |
| `tokenizer.ggml.remove_extra_whitespaces` | bool | Optional |

Also handle `general.name`, `general.architecture` for logging, but do not require them.

Implementation in `src/tokenizer/gguf.c`:

- Read file header, validate magic and version (2 or 3). If version is unknown, return `TOKENIZER_BAD`.
- Parse KV store generically: string, int32, uint32, float32, bool, array. Do not assume order.
- Do NOT load tensor data. Seek past tensor infos, do not read tensor bytes.
- Validate: token count > 0, `bos_id` < token count, `eos_id` < token count, merges refer to valid tokens if present.
- If file is truncated, return `TOKENIZER_BAD` with offset.

### 8.2 Tokenizer types to support in v1

| Type | `tokenizer.ggml.model` / `pre` | v1 |
| --- | --- | --- |
| BPE, GPT-2 style | `gpt2`, `llama-bpe` | Must |
| BPE, Llama-3 style | `llama-bpe` with byte-level BPE | Must |
| SentencePiece | `llama-spm`, `llama` | Must, if time allows, else error `TOKENIZER_BAD` with message `SPM not yet supported` |
| BERT WordPiece | `bert` | Out of v1, error clearly |
| Tiktoken / other | — | Out of v1, error clearly |

For v1, the developer must support at least one BPE family fully, and must error clearly on unsupported families. Silently producing wrong token IDs is a critical bug.

### 8.3 Encoding algorithm (BPE)

Pseudocode for BPE encode, to be implemented in C:

```
encode(text, add_special):
  if add_special and add_bos: emit BOS
  pre_tokens = pre_tokenize(text, pre)  # see below
  for each pre_token:
    ids = byte_encode(pre_token)  # UTF-8 bytes -> byte tokens, or initial tokens
    ids = bpe_merge(ids, merges, scores)  # repeatedly merge highest-rank pair
    emit ids
  if add_special and add_eos: emit EOS
```

Pre-tokenizer rules, by `pre`:

- `gpt-2`: regex-like split on letters, numbers, spaces, punctuation, as in GPT-2 pre-tokenizer. Implement the standard GPT-2 regex in C with a hand-written scanner, not a regex library.
- `llama-bpe`: similar to GPT-2, plus handling for leading space, digits split into max 3-digit groups, and special tokens.
- `llama-spm`: SentencePiece: add `▁` (U+2581) for space, split on whitespace, then BPE on pieces.

Special tokens: tokens with `token_type` = control / user-defined / unknown must be matched literally before BPE, e.g. `<|im_start|>`, `<|endoftext|>`. Do not BPE-split inside a special token.

Byte fallback: if a byte has no token, use the byte-level token mapping from the vocab. If vocab has no byte token, return `TOKENIZER_BAD`.

BOS/EOS accounting: the chunker must call `encode(text, add_special=true)` to get true token count, including BOS/EOS. The CLI flag `--chunks-max-tokens` is the model limit including special tokens. The chunker must NOT require the user to subtract 2. This fixes the plugin's `1022 for 1024` leak.

### 8.4 Optional llama.cpp shim (if pure C is too slow)

If the pure C tokenizer cannot reach parity in the milestone, the developer may implement a shim:

- File: `src/tokenizer/tokenizer_llama.cpp` (C++ only, guarded by `EXTRACT_USE_LLAMA_CPP`).
- It must expose the same C API as `tokenizer.c`: `extract_tokenizer_load_gguf`, `encode`, `decode`.
- It must link llama.cpp as a separate static library, not copy llama.cpp source.
- The CLI must log `tokenizer backend: llama.cpp` vs `tokenizer backend: builtin` in verbose mode.
- The default build must be builtin pure C. Llama.cpp build is opt-in via `-DEXTRACT_USE_LLAMA_CPP=ON`.

Do not use the shim to avoid writing parity tests. Parity tests must pass for whichever backend is built.

### 8.5 Tokenizer parity tests

- Tokenize 100 test strings: empty, ASCII, Unicode, emoji, code, Markdown, numbers, URLs, CJK, Arabic, long repeated text, special tokens.
- Compare IDs and detokenized text against llama.cpp `llama_tokenize` for the same GGUF file, if llama.cpp is available in CI, or against a golden file committed to `tests/parity/tokenizer_golden.jsonl`.
- Any mismatch is a failing test. Do not ship with known tokenizer mismatches.

---

## 9. Chunker

### 9.1 Chunk data model

```c
typedef struct {
  char *text;                 /* chunk text, UTF-8 */
  char *contextualized_text;  /* headings + text, for RAG */
  char **headings; int n_headings;
  int *page_numbers; int n_pages;
  int token_count;            /* including BOS/EOS if add_special */
  int32_t *token_ids; int n_tokens;  /* only if --chunks-as-tokens */
  char **item_refs; int n_item_refs;  /* e.g. "#/texts/12" */
  char *doc_name;
  int chunk_index;            /* 0-based, in document order */
} Chunk;

typedef struct {
  Chunk *chunks; int n_chunks; int cap;
} ChunkList;
```

Chunker must be deterministic: same IR + same tokenizer + same options -> same chunks, same order, same IDs.

### 9.2 Hierarchical chunker

Algorithm:

1. Walk `body` tree in order.
2. For each `TextItem`, emit one chunk: `text = item.text`, `headings = item.headings`, `page_numbers = [item.page_no]`, `item_refs = [item.id]`.
3. For each `TableItem`, emit one chunk: `text = table as Markdown` (see exporter), `headings = parent headings`, `item_refs = [table.id]`. Do NOT split a table in hierarchical mode.
4. For each `PictureItem`, emit one chunk: `text = placeholder + caption`, or skip if `--skip-pictures` is given.
5. For each `GroupItem` with label `list`, emit chunks for its children, but keep `item_refs` pointing to the group as well, so the chunk knows it is part of a list.

No tokenizer is needed for hierarchical. `--chunks-tokenizer` is ignored, with a warning if given.

### 9.3 Hybrid chunker (Docling-compatible)

Algorithm, matching Docling `HybridChunker`:

1. Start from hierarchical chunks.
2. Pass 1, split: for each chunk where `token_count > max_tokens`, split it by tokens into sub-chunks of at most `max_tokens`, preserving heading path and page numbers. Split on token boundaries, not character boundaries. For tables, if a table chunk is oversized, split by rows, not by tokens inside a cell, if possible. If a single cell is oversized, split that cell by tokens as a last resort.
3. Pass 2, merge: for successive chunks that share the same heading path and are both undersized, merge them if merged `token_count <= max_tokens`. Merging must preserve `item_refs` as the union of merged chunks, and `page_numbers` as the union. `merge_peers` defaults to true. If `--no-merge-peers` is given, skip Pass 2.
4. Re-index chunks in document order.

Options:

```c
typedef struct {
  int max_tokens;            /* 0 = tokenizer limit */
  int merge_peers;           /* bool, default 1 */
  int include_headings_in_text; /* for contextualized_text, default 1 */
  int max_tokens_per_table_row; /* optional, for table split */
} HybridOptions;
```

`--chunks-tokenizer` is required for hybrid. If missing, return `TOKENIZER_MISSING`, do NOT emit empty chunks.

### 9.4 Token-sliding chunker (plugin legacy, keep for compatibility)

Algorithm, matching plugin behavior:

1. Flatten IR to text in document order, with a separator between pages/sheets/slides. The separator must be documented, e.g. `\n\n`, and must be consistent.
2. Encode full text to token IDs, including BOS/EOS handling per Section 8.3.
3. Sliding window: `window = max_tokens`, `stride = window * (1 - overlap_ratio)`, `overlap = window * overlap_ratio`. Validate `overlap_ratio` strictly between `0` and `1`. If `overlap_ratio == 0`, that means NO overlap, do NOT fall back to `0.09`. This fixes the plugin bug where `0` was treated as invalid.
4. For each window, decode to text, emit chunk with `page_numbers` approximated from token offsets, or empty if page mapping is not available, with warning.
5. Padding: if `token_padding` is true, pad last chunk to `max_tokens` with padding token. `pooling_mode` controls pad position: `mean` = pad masked, position does not matter, `cls` = append (real tokens first), `last` = prepend (real tokens last). Document this in `--help`.
6. `text_as_tokens`: if `--chunks-as-tokens` is given, emit `token_ids` instead of decoded text.

Options:

```c
typedef struct {
  int max_tokens;
  double overlap_ratio;      /* (0,1), 0 = no overlap, must be explicit */
  int token_padding;         /* bool */
  int pooling_mode;          /* 0=mean, 1=cls, 2=last */
  int text_as_tokens;        /* bool */
} SlidingOptions;
```

Do NOT allow `--overlap-ratio` with `--chunks-type hybrid` or `hierarchical`. If user passes it, error with `invalid arg: --overlap-ratio only valid for --chunks-type token-sliding`, unless `--fail-on never` is given, in which case warn and ignore.

### 9.5 Chunks output

`--to chunks` writes JSONL, one object per line, no pretty printing, UTF-8:

```json
{"chunk_index": 0, "text": "Chapter 1\n\nHello world.", "contextualized_text": "Chapter 1\n\nHello world.", "headings": ["Chapter 1"], "page_numbers": [1], "token_count": 12, "item_refs": ["#/texts/2"], "doc_name": "report.pdf"}
```

If `--chunks-as-tokens` is given, add `"token_ids": [1, 123, 456]`.

If `--chunks-type hierarchical` is used, `token_count` may be `0` or omitted if no tokenizer is loaded. Document this in `--help`.

---

## 10. Exporters

All exporters take `Document *doc` and optional `ChunkList *chunks`. They must not re-parse input. They must be deterministic.

### 10.1 Markdown (`--to md`)

- Title: `# <text>` for `ITEM_TITLE`.
- Section header: `#` * level, e.g. `## <text>` for level 2.
- Paragraph: `<text>` + blank line.
- List item: `- <text>` with indentation for nested lists, based on group nesting.
- Code: ``` fence with language if known, else plain.
- Formula: `$$<text>$$` for block, `$<text>$` for inline if `orig_text` indicates inline.
- Table: GitHub Markdown table, `| a | b |`, header row, separator, rows. Escape `|` as `\|` in cells. If table has no header, use first row as header and document it.
- Picture: `![<caption>](<placeholder>)` or `![<caption>](<image_url>)` if `--image-export-mode referenced` and image bytes are available.
- Footnote: `[^n]: <text>` at end, with `[^n]` reference in paragraph.
- Page break: `<!-- page: N -->` comment, or `---` if `--page-break-as-hr` is given.
- Furniture: do NOT emit furniture in default Markdown. If `--include-furniture` is given, emit as HTML comment or footer section, document choice.

### 10.2 JSON (`--to json`)

Emit DoclingDocument JSON. Pin schema version in code and in output.

```json
{
  "schema_name": "DoclingDocument",
  "version": "1.10.0",
  "name": "report.pdf",
  "origin": {"mimetype": "application/pdf", "binary_hash": "<sha256>", "filename": "report.pdf", "uri": ""},
  "furniture": {"self_ref": "#/furniture", "parent": null, "children": [], "content_layer": "furniture", "name": "furniture", "label": "furniture"},
  "body": {"self_ref": "#/body", "parent": null, "children": [{"$ref": "#/texts/0"}, {"$ref": "#/tables/0"}], "content_layer": "body", "name": "body", "label": "body"},
  "groups": [],
  "texts": [
    {"self_ref": "#/texts/0", "parent": {"$ref": "#/body"}, "children": [], "content_layer": "body", "label": "title", "orig": "Report", "text": "Report", "prov": [{"page_no": 1, "bbox": {"l": 0, "t": 0, "r": 0, "b": 0, "coord_origin": "TOPLEFT"}}], "name": "title_0"}
  ],
  "tables": [],
  "pictures": [],
  "key_value_items": [],
  "metadata": {"parser": "extract-cli 0.1.0, pdf_pdfium", "warnings": [], "is_partial": false}
}
```

Rules:

- `self_ref` must match the array index: `texts[i].self_ref == "#/texts/i"`.
- `body.children` must be `$ref` objects, not inline items.
- `label` must be one of Docling labels: `title`, `section_header`, `paragraph`, `list_item`, `code`, `formula`, `caption`, `footnote`, `page_header`, `page_footer`, `table`, `picture`.
- `prov` must have `page_no` and `bbox`. If bbox is unknown, use `0,0,0,0` and `coord_origin: TOPLEFT`, with a warning in metadata.
- `version` must be `1.10.0` for v1. Do not claim `1.11.0` unless you have tested against docling-core 1.11.
- JSON must be pretty-printed with 2-space indent for `--to json` file output, and compact for stdout if `--compact-json` is given. Document the default.

Validation: `tools/validate_docling_json.py` must load every golden JSON with `docling-core` and fail if it does not load.

### 10.3 YAML (`--to yaml`)

Same data as JSON, YAML 1.2, 2-space indent. Hand-rolled writer, no libyaml. Quote strings that would be parsed as numbers, booleans, null, or contain `:` / `#` / leading `-`.

### 10.4 HTML (`--to html`, `--to html_split_page`)

- Single file: `<!DOCTYPE html><html><head><meta charset="utf-8"><title>...</title></head><body>...</body></html>`.
- Headings: `<h1>`..`<h6>`, title as `<h1>`.
- Paragraph: `<p>`, list: `<ul>/<ol>/<li>`, code: `<pre><code>`, table: `<table><thead><tbody>`.
- Picture: `<figure><img src="..." alt="..."><figcaption>...</figcaption></figure>`. If `--image-export-mode placeholder`, `src` is placeholder text. If `embedded`, `src` is `data:image/png;base64,...`. If `referenced`, write PNG files next to HTML and `src` is relative path.
- Split-page: one file per page, `<stem>.p001.html`, with navigation links to prev/next if `--html-nav` is given.

### 10.5 Text (`--to text`)

- Plain text, no Markdown markers. Headings as plain lines, lists as `- ` lines, tables as tab-separated or Markdown-less rows, document choice but must be consistent.
- Pages separated by `\n\n\f\n\n` or `\n\n--- Page N ---\n\n` if `--text-page-markers` is given. Default: `\n\n`.

### 10.6 DocTags (`--to doctags`)

Emit DocTags markup from IR labels. Example:

```
<document>
<title>Report</title>
<section_header>Chapter 1</section_header>
<paragraph>Hello world.</paragraph>
<table>...</table>
</document>
```

Pin the DocTags spec version in code. If a label has no DocTags mapping, emit as `<paragraph>` and warn.

### 10.7 DocLang and DCLX (`--to doclang`, `--to dclx`)

- `doclang`: XML serialization per DocLang spec. Pin version, e.g. `doclang 1.0`. CLI flag `--to doclang` writes `.doclang.xml`.
- `dclx`: ZIP containing `document.doclang.xml` + images + `manifest.json` with source info. Reuse ZIP writer. If `--keep-source` is given, also store original file in archive as `source/<filename>`.

### 10.8 WebVTT (`--to vtt`)

For text docs, emit one cue per page or per section, with fake timestamps starting at `00:00:00.000` and incrementing by 1 second per cue, or by page number if `--vtt-by-page` is given. Document that VTT for text docs is a placeholder for timed text, not a real transcript.

```
WEBVTT

00:00:00.000 --> 00:00:01.000
Chapter 1

00:00:01.000 --> 00:00:02.000
Hello world.
```

### 10.9 LaTeX (`--to latex`)

Standalone `.tex`:

```latex
\documentclass{article}
\usepackage[utf8]{inputenc}
\usepackage{graphicx}
\begin{document}
\section{Chapter 1}
Hello world.
\end{document}
```

Images as `\includegraphics{placeholder}` with warning. Tables as `tabular`. Code as `verbatim`. Formulas as `$$...$$`.

---

## 11. CLI Specification

### 11.1 Command shape

```
extract convert [OPTIONS] <source>
extract --help
extract convert --help
extract --version
```

`source` is:

- File path, e.g. `report.pdf`
- Directory path, e.g. `./inbox` (walked recursively, filtered by `--from`)
- `-` for stdin (requires `--from <format>`)
- URL: NOT supported in v1. If source looks like `http://` or `https://`, error `unsupported: URL input not supported in this build, download first`.

Legacy alias: `extract <source> [OPTIONS]` without `convert` should also work, for Docling's old syntax where `docling <source>` was allowed. Document it as deprecated alias.

### 11.2 Full flag list (v1)

| Flag | Type | Default | Description |
| --- | --- | --- | --- |
| `--from` | string, repeatable | all | Input formats to accept. Use `odf` for odt/ods/odp. Filters directories. |
| `--to` | string, repeatable | `md` | Output formats: `md`, `json`, `yaml`, `html`, `html_split_page`, `text`, `doctags`, `vtt`, `doclang`, `dclx`, `chunks`, `latex`. |
| `--chunks-type` | `hybrid` / `hierarchical` / `token-sliding` | `hybrid` | Chunker for `--to chunks`. `token-sliding` is plugin legacy. |
| `--chunks-max-tokens` | int | tokenizer limit | Max tokens per chunk, including BOS/EOS. |
| `--chunks-tokenizer` | path | none | Path to `.gguf` tokenizer file. Required for hybrid and token-sliding. |
| `--overlap-ratio` | float | none | Token-sliding only. `0` = no overlap. Must be in `[0,1)`. |
| `--token-padding` | flag | false | Token-sliding only. Pad last chunk to fixed token count. |
| `--pooling-mode` | `mean` / `cls` / `last` | `mean` | Token-sliding only. Pad position. |
| `--chunks-as-tokens` | flag | false | Emit `token_ids` in chunks JSONL, for debugging. |
| `--chunks-merge-peers` / `--no-chunks-merge-peers` | flag | true | Hybrid only. Merge undersized neighbours with same headings. |
| `--chunks-contextualize` / `--no-chunks-contextualize` | flag | true | Prepend heading path to `contextualized_text`. |
| `--unique-values-only` | flag | false | Dedup at row/paragraph level. Warn for tables. |
| `--max-paragraphs-per-page` | int | `-1` | `-1` = no limit. Truncation warns and sets `is_partial`. |
| `--break-by-section` / `--no-break-by-section` | flag | true | Use headings to create sections. |
| `--charset` | string | auto | Override charset for text-like formats. |
| `--codepage` | int | auto | Override codepage for legacy formats. |
| `--pdf-password` | string | none | Password for PDF. |
| `--office-password` | string | none | Password for OOXML. If file is encrypted, error. |
| `--pdf-backend` | `pdfium` / `builtin` | `pdfium` | PDF backend. |
| `--page-range` | string | all | e.g. `1-4`, `1,3,5`. Page numbers start at 1. Honored by PDF, XLSX, PPTX. |
| `--image-export-mode` | `placeholder` / `embedded` / `referenced` | `placeholder` for text-first v1, `embedded` for JSON if `--image-export-mode embedded` is given | Image handling. See Section 10.4. |
| `--output` | path | `.` | Output directory. Created if missing. |
| `--output-file` | path | none | Write primary result to exact path. Requires one input and one output format. `-` means stdout. |
| `--fail-on` | `never` / `failure` / `partial` | `failure` | Which outcome makes exit code 1. |
| `--abort-on-error` / `--no-abort-on-error` | flag | false | If true, stop batch on first error. |
| `--document-timeout` | float | none | Timeout per document, seconds. If exceeded, error `TIMEOUT` and continue unless `--abort-on-error`. |
| `--verbose` / `-v` | int | `0` | `-v` info, `-vv` debug. |
| `--quiet` / `-q` | flag | false | Suppress per-file progress, warnings and errors only. |
| `--version` | flag | — | Show version. |
| `--help` | flag | — | Show help. |

Unsupported Docling flags that must error if passed: `--pipeline`, `--ocr`, `--ocr-engine`, `--vlm-model`, `--asr-model`, `--enrich-*`, `--layout-engine`, `--table-structure-engine`, `--convert-remote`, `--service-url`. Error message: `unsupported in this build: --<flag> requires OCR/VLM/ASR, not included in extract-cli`.

### 11.3 Examples (must work)

```bash
# Markdown default
extract convert report.pdf --output ./out

# Multiple outputs
extract convert report.pdf --to md --to json --to chunks --output ./out

# Directory batch with input filter
extract convert ./inbox --from pdf --from docx --to md --to json --output ./out

# Single file to stdout
extract convert report.docx --to md --output-file -

# Stdin
cat report.docx | extract convert --from docx - --to json

# Chunks with GGUF tokenizer, hybrid
extract convert ./docs --to chunks --chunks-type hybrid --chunks-max-tokens 512 --chunks-tokenizer ./models/embed.gguf --output ./out

# Legacy sliding chunks, explicit
extract convert report.pdf --to chunks --chunks-type token-sliding --chunks-max-tokens 1024 --overlap-ratio 0.09 --token-padding --pooling-mode last --output ./out

# Page range and password
extract convert report.pdf --to md --pdf-password secret --page-range 1-4 --output ./out

# Fail-on never for batch jobs
extract convert ./inbox --to md --fail-on never --output ./out
```

### 11.4 Batch, output naming, errors

- Input directory: walk recursively, filter by `--from`, sort by path for determinism.
- Output naming: for input `a/b/report.pdf` and `--to md`, output is `<output>/report.md`. For `--to json`, `<output>/report.json`. For `--to chunks`, `<output>/report.chunks.jsonl`. For `--to html_split_page`, `<output>/report.p001.html`, etc. If two inputs have same stem, second gets `<stem>_1.md`, etc., and a warning is emitted.
- Batch manifest: if `--output` is a directory and more than one file is converted, write `<output>/_manifest.json` with per-file status, output files, warnings, and errors. Also write `<output>/_errors.jsonl` if any file failed.
- Stdout: when `--output-file -` is given, write only the primary output to stdout, no progress logs. Progress logs go to stderr.
- Exit codes: `0` = all success, `1` = failure or partial per `--fail-on`, `2` = usage error.

### 11.5 Arg parsing

- Hand-rolled arg parsing in C, no external arg library. Support `--flag value`, `--flag=value`, `-v`, `-vv`, `-q`, `--`, and repeatable flags.
- `--help` must print the full flag list from Section 11.2, with defaults.
- Unknown flag must error with `unknown flag: --<flag>, see --help` and exit 2.
- Missing value for a flag that needs a value must error and exit 2.

---

## 12. Security, Limits, and Hardening

### 12.1 Limits table (defaults, all configurable via `--limit-*` flags or `ExtractCtx`)

| Limit | Default | On exceed |
| --- | --- | --- |
| Max input file bytes | 512 MiB | `TOO_LARGE` |
| Max ZIP entries | 10,000 | `TOO_LARGE` |
| Max ZIP uncompressed bytes | 2 GiB | `TOO_LARGE` |
| Max ZIP compression ratio | 100:1 | `TOO_LARGE` (zip bomb) |
| Max XML depth | 100 | `BAD_FORMAT` |
| Max XML bytes per part | 256 MiB | `TOO_LARGE` |
| Max HTML depth | 100 | `BAD_FORMAT`, truncate with warning |
| Max MIME nesting | 5 | `BAD_FORMAT`, truncate with warning |
| Max sheets / slides / pages | 10,000 | Truncate with warning, `is_partial` |
| Max rows per sheet | 1,000,000 | Truncate with warning, `is_partial` |
| Max paragraphs per doc | 1,000,000 | Truncate with warning, `is_partial` |
| Max tokenizer vocab | 1,000,000 tokens | `TOKENIZER_BAD` |
| Max chunk count | 1,000,000 | `TOO_LARGE` |

All limits must be checked before allocation. Never `malloc(header_field)` without a cap. Never `fseek` past EOF. Never recurse without a depth counter.

### 12.2 Security rules

- Reject `<!DOCTYPE` in OOXML parts. Reject DTD in ODF parts. Log warning and skip part.
- No entity expansion. If an XML parser expands entities, set expansion limit to 0.
- No external file access from parsers. Do not follow `file://` URLs, do not fetch HTTP URLs from HTML or OOXML. If an HTML file references an image, do not fetch it unless `--html-image-fetch` is explicitly implemented in Phase 4, and then only with allow-list.
- No path traversal in ZIP: reject entries with `../`, absolute paths, or drive letters. DCLX output must not write outside `--output`.
- No shell execution, no `system()`, no `popen()` in the CLI.
- Passwords: do not log passwords, do not include them in error messages or manifest. Zero password buffers after use if possible.

### 12.3 Fuzzing

- Every parser must have a fuzz target in `tests/fuzz/` using `libFuzzer` or `AFL` harness, or a simple `fuzz_<parser>.c` that reads stdin and calls the parser.
- CI must run each fuzz target for at least 10k iterations on every PR, and for 1M iterations nightly if possible.
- No crash, hang, or OOM on random bytes. A hang is defined as > 5 seconds for a single fuzz input.
- Add regression corpus: every crash found must be added as a test case in `tests/fuzz/corpus/`.

---

## 13. Fixes to Port, Not Bugs to Port

The developer must NOT port these plugin behaviors as-is. Fix them:

| Plugin behavior | CLI fix |
| --- | --- |
| `success: false` with no detail | Structured `ExtractError` with code, message, detail, suggestion. |
| Empty chunks with `success: true` when tokenizer missing | Return `TOKENIZER_MISSING`, exit 1. |
| RTF declared but unwired | Implement RTF parser, see Section 2.1. |
| MSG Object has empty pages | MSG body must be in IR `body`. |
| EML Object fails on `From:` | Parse `From:` correctly, warn on malformed header, do not fail. |
| PDFium not serialized | Global mutex in `pdf_pdfium.c`. |
| Intel slice untested for tokenizing | CI must test both `arm64` and `x86_64` on macOS, and tokenizer parity on both. |
| No size caps | Limits in Section 12, enforced. |
| `overlap_ratio: 0` silently falls back to `0.09` | `0` means no overlap for token-sliding. Validate and document. |
| `tokens_length: 1022` for 1024 model | CLI flag is model limit, BOS/EOS handled internally. |
| No provenance | `Provenance` in every Document, warnings in JSON metadata. |
| `unique_values_only` silently dedups tables | Warn, dedup at row level only, document. |
| `max_paragraph_length` silently truncates | Warn, set `is_partial`, respect `--fail-on partial`. |
| MD syntax left in text | Parse MD to IR, re-emit normalized MD. |

---

## 14. Build, CI, and Release

### 14.1 Build

- `CMakeLists.txt` must support: `cmake -B build -DCMAKE_BUILD_TYPE=Release`, `cmake --build build`, `ctest --test-dir build`.
- `Makefile` is a thin wrapper: `make`, `make test`, `make install`, `make clean`.
- Build flags: `-std=c99 -Wall -Wextra -Werror -O2 -D_FORTIFY_SOURCE=2 -fstack-protector-strong -fPIE`, link with `-pie` on Linux. For Windows, `/W4 /WX /MT`.
- No warnings in CI. Any warning is a build failure.
- `cmake -DEXTRACT_USE_LLAMA_CPP=ON` builds the optional shim, see Section 8.4. Default is OFF.

### 14.2 CI matrix

| Job | Runner | Compiler |
| --- | --- | --- |
| Linux static | `ubuntu-latest`, musl | `musl-gcc -static` |
| Linux glibc (test only) | `ubuntu-latest` | `gcc` |
| macOS universal | `macos-latest` | `clang -arch arm64 -arch x86_64` |
| Windows static | `windows-latest` | `MSVC /MT` |

Each job must: build, run unit tests, run golden tests, run tokenizer parity, run fuzz smoke (10k iterations), validate JSON with `docling-core` if Python is available.

### 14.3 Release

- Tag `v0.1.0`, `v0.2.0`, etc. GitHub Releases must attach three binaries: `extract-linux-musl-x86_64`, `extract-macos-universal`, `extract-windows-x64.exe`.
- Each release must include `SHA256SUMS` and a `CHANGELOG.md` entry.
- Binary size must be reported in CI. If PDFium is included, report size with and without PDFium.

---

## 15. Testing and Acceptance

### 15.1 Test layers

1. **Unit:** arena, UTF-8, JSON writer, YAML writer, ZIP, XML SAX, CFB, MIME, tokenizer encode/decode, chunker split/merge.
2. **Golden:** for each fixture in `tests/fixtures/`, compare CLI output to `tests/golden/` with `tools/check_golden.py`. Golden files must be deterministic. No timestamps, no random IDs, no absolute paths in golden output.
3. **Parity:** tokenizer parity vs llama.cpp, JSON parity vs `docling-core` load, chunk parity vs Docling for a small corpus (at least 10 docs, at least 1 per format).
4. **Fuzz:** see Section 12.3.
5. **E2E CLI:** run every example in Section 11.3, check exit codes, output files, and error messages.

### 15.2 Acceptance criteria for v1 (must all pass)

- [ ] `extract convert --help` prints all flags in Section 11.2.
- [ ] All examples in Section 11.3 work on Linux, macOS, Windows.
- [ ] For each input format in Section 2.1, at least one fixture converts to `md`, `json`, `text`, `chunks` without crash.
- [ ] `json` output for all golden fixtures loads in `docling-core` via `DoclingDocument.load_from_json`.
- [ ] Tokenizer parity: 100 test strings, 0 mismatches vs llama.cpp or golden file.
- [ ] Chunker: hierarchical and hybrid produce deterministic chunks, token counts match tokenizer encode of chunk text (within BOS/EOS accounting).
- [ ] Error handling: missing file, bad format, truncated file, encrypted file, missing tokenizer, unknown flag, all return correct exit codes and non-empty stderr.
- [ ] Static check: `ldd extract` on Linux musl build shows `not a dynamic executable` or only `linux-vdso`. On macOS, `otool -L extract` shows only `libSystem`. On Windows, no extra DLLs in output directory.
- [ ] Fuzz: 10k iterations per parser, 0 crashes, 0 hangs.
- [ ] No 4D headers in `src/` except in a separate `plugin/` wrapper, if that wrapper is in this repo. The CLI must build without 4D SDK.

### 15.3 Definition of Done for a Parser

A parser is done only when:

- [ ] Code is in `src/parsers/` with no 4D include.
- [ ] Unit test, golden test, fuzz target all pass.
- [ ] README per parser documents what it handles and what it does NOT handle.
- [ ] Limits are enforced and tested.
- [ ] Warnings and provenance are implemented.

---

## 16. Milestones

**Milestone 0 — Extraction (1-2 weeks)**
- Repo layout, CMake, CI skeleton.
- `libextract-core` with arena, error, IR, JSON writer.
- One parser extracted: DOCX, with golden test.
- CLI skeleton: `extract convert --to md --to json` for DOCX only.

**Milestone 1 — IR and Exporters (2-3 weeks)**
- All exporters for DOCX: md, json, yaml, html, text, doctags.
- JSON validation with `docling-core`.
- Batch, output naming, manifest, exit codes.

**Milestone 2 — Tokenizer (2-3 weeks)**
- GGUF parser, BPE encode/decode, BOS/EOS handling.
- Tokenizer parity tests.
- Hierarchical chunker.

**Milestone 3 — Chunker and Remaining Parsers (3-4 weeks)**
- Hybrid and token-sliding chunkers, chunks JSONL.
- XLSX, PPTX, PDF, TXT, MD, HTML, CSV, RTF.
- Legacy DOC/XLS/PPT, MSG/EML with fixes.

**Milestone 4 — Hardening and Release (1-2 weeks)**
- Fuzzing, limits, security review.
- Static builds for Linux/macOS/Windows.
- Golden corpus, docs, v0.1.0 release.

**Milestone 5 — Phase 4 stretch (optional)**
- ODF, EPUB, MHTML, AsciiDoc, LaTeX, MediaWiki, Docling JSON input.
- `doclang`, `dclx`, `vtt`, `latex` exporters if not done in Milestone 1.

---

## 17. Open Questions for Product Owner (do not block Milestone 0)

1. Binary name: `extract` vs `xextract` vs `docling-extract`? `extract` is used in this spec, but check for name collision on target systems.
2. PDF backend default: `pdfium` or `builtin`? This spec defaults to `pdfium` for fidelity, `builtin` for pure C. Confirm before Milestone 3.
3. Tokenizer backend default: pure C builtin or llama.cpp shim? This spec defaults to builtin pure C, shim opt-in. Confirm before Milestone 2.
4. Docling JSON schema version: `1.10.0` in this spec. Confirm against current `docling-core` version at implementation time.
5. DocLang spec version: pin before implementing `doclang`/`dclx`.
6. Should the 4D plugin be updated to use `libextract-core` in the same release, or should the CLI ship first and the plugin migration be a separate milestone? This spec assumes CLI first, plugin wrapper later.

---

## Appendix A: Example Golden Test

Input: `tests/fixtures/docx/simple.docx` (1 title, 1 heading, 2 paragraphs, 1 table)

Expected `simple.md`:

```markdown
# Report

## Chapter 1

Hello world.

| Name | Value |
| --- | --- |
| A | 1 |
```

Expected `simple.chunks.jsonl` (hybrid, max_tokens 512):

```json
{"chunk_index": 0, "text": "Report", "contextualized_text": "Report", "headings": [], "page_numbers": [1], "token_count": 3, "item_refs": ["#/texts/0"], "doc_name": "simple.docx"}
```

The developer must add golden files for every fixture, not just this example.

## Appendix B: CLI Help Text (exact, to be printed by `--help`)

```
Usage: extract convert [OPTIONS] <source>

Convert documents to a unified representation.

Arguments:
  <source>  File, directory, or - for stdin. URL not supported in this build.

Options:
  --from <fmt>                 Input formats to accept, repeatable. Use 'odf' for odt/ods/odp.
  --to <fmt>                   Output formats, repeatable. Default: md.
  --chunks-type <type>         hybrid, hierarchical, token-sliding. Default: hybrid.
  --chunks-max-tokens <n>      Max tokens per chunk, including BOS/EOS.
  --chunks-tokenizer <gguf>    Path to .gguf tokenizer file. Required for chunks.
  --overlap-ratio <f>          Token-sliding only. 0 = no overlap. Must be in [0,1).
  --token-padding              Token-sliding only. Pad last chunk.
  --pooling-mode <mode>        Token-sliding only. mean, cls, last. Default: mean.
  --chunks-as-tokens           Emit token_ids in chunks JSONL.
  --chunks-merge-peers         Hybrid only. Merge undersized neighbours. Default: on.
  --unique-values-only         Dedup at row/paragraph level. Warns for tables.
  --max-paragraphs-per-page <n>  -1 = no limit. Default: -1.
  --break-by-section           Use headings to create sections. Default: on.
  --charset <name>             Override charset for text-like formats.
  --codepage <n>               Override codepage for legacy formats.
  --pdf-password <s>           Password for PDF.
  --office-password <s>        Password for OOXML.
  --pdf-backend <b>            pdfium, builtin. Default: pdfium.
  --page-range <r>             e.g. 1-4. Pages start at 1.
  --image-export-mode <m>      placeholder, embedded, referenced. Default: placeholder.
  --output <dir>               Output directory. Default: .
  --output-file <path>         Write primary result to exact path. - = stdout.
  --fail-on <mode>             never, failure, partial. Default: failure.
  --abort-on-error             Stop batch on first error.
  --document-timeout <sec>     Timeout per document.
  -v, --verbose                -v info, -vv debug.
  -q, --quiet                  Suppress per-file progress.
  --version                    Show version.
  --help                       Show this help.
```

## Appendix C: References

- Docling supported formats: https://docling-project.github.io/docling/usage/supported_formats/
- Docling CLI reference: https://docling-project.github.io/docling/reference/cli/
- DoclingDocument: https://docling-project.github.io/docling/concepts/docling_document/
- Docling chunking: https://docling-project.github.io/docling/usage/chunking/ (HybridChunker: hierarchical + split oversized + merge undersized)
- Plugin README behavior contract: https://github.com/miyako/4d-plugin-extract
- GGUF tokenizer metadata: `tokenizer.ggml.*` keys, BPE merges, `pre`, `add_bos_token`, `add_eos_token`
- Docling.rs chunking parity: hierarchical 91% identical, hybrid 87% identical on 83-doc corpus vs live Docling (reference for what parity is achievable)
