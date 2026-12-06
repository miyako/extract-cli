# extract CLI: review of 4d-plugin-extract and design for a docling-compatible C tool

Dec 5, 2026 · @keisuke miyako

## Summary

The plugin's format coverage is a real asset: it reads legacy `.doc`, `.ppt`, `.xls` and `.msg` natively, which docling can only do through LibreOffice. Its weakness is the layer above the parsers. Every parser flattens its input to a list of strings per page before output, so headings, lists, tables and page provenance are lost, and the chunker works on that flat text with a plain sliding window.

The proposed CLI, `extract`, keeps the parsers but inserts one in-memory document model between parsing and output. That model mirrors docling's DoclingDocument, so every docling output (`md`, `json`, `yaml`, `html`, `text`, `doctags`, `chunks`) becomes a serializer over one tree. Chunking moves onto that tree and uses a GGUF vocabulary through llama.cpp, emitting docling's `chunks.jsonl` record plus token ids.

Code review turned up 4 bugs worth fixing in the plugin now, 2 of them reproduced here: rich-text Excel cells come out with their runs reversed, and PDF text outside the Basic Multilingual Plane (emoji, rare kanji, math symbols) is written as invalid UTF-8.

Reviewed: `miyako/4d-plugin-extract` (default branch, shallow clone) and `docling-project/docling` main, schema version 1.12.0.

## How the plugin works today

`Extract(documentType; outputFormat; task)` reads the whole file into memory, then the caller's `documentType` constant picks a parser. There is no detection from the file's magic bytes. Each parser fills a small private struct (pages of paragraphs of runs, or sheets of rows of cells). It then writes one of four 4D result shapes straight from that struct: `Object` (pages and paragraphs), `Text` (one string per page), `Collection` (all chunks) or `Collections` (chunks grouped by page). The about 5,650 lines of parser code hold 8 near-copies of that output switch.

| Format | Parser file | Library | What is extracted |
| --- | --- | --- | --- |
| docx, pptx, xlsx | `opc-parser.cpp` (1,132 lines) | libopc, libxml2, zlib; msoffcrypto-cpp for passwords | `w:t`/`a:t` text per paragraph; xlsx cell values per row, sheet names |
| pdf | `pdfium-parser.cpp` (323) | PDFium (shared DLL on Windows) | one text string per page from `FPDFText_GetText` |
| doc, ppt, msg | `olecf-parser.cpp` (1,923) | libolecf; CoreFoundation or Win32 for codepages; RichEdit or Cocoa for RTF bodies | doc piece table, ppt text atoms, msg MAPI properties |
| xls | `xls-parser.cpp` (411) | libxls, libiconv | cell strings per row |
| eml | `mime-parser.cpp` (529) | GMime with GLib, jsoncpp, tidy | headers, text and HTML parts |
| html | `tidy-parser.cpp` (296) | tidy-html5 | text with newlines at block tags |
| md | `md-parser.cpp` (341) | cmark-gfm | plain text, optionally split at headings |
| txt | `txt-parser.cpp` (115) | none | whole file as one string |
| rtf | none | librtf is linked but never called | always fails |

Chunking happens in `build_chunks()` in the main plugin file. Each page string is tokenized with a vocab-only GGUF load through llama.cpp. The token array is cut into fixed windows of `tokens_length` with an overlap of `overlap_ratio`. Each window is detokenized back to text, or returned as token ids with optional left or right padding for the pooling mode.

The richer `LlamaChunker::chunk()` in `chunker.cpp` is never called. It has sentence-aware packing, a pad reserve, a minimum fill ratio and offset-exact text recovery.

Several vendored libraries are linked but unused: `tokenizers_c`/`tokenizers_cpp` (a Rust static library), `sentencepiece`, `lexbor`, `librtf`, `plib` and `mce`. The macOS build also links Metal, BLAS and OpenMP backends, which a vocab-only tokenizer never touches.

## Flaws found

The four bugs below lose or corrupt text silently and are cheap to fix. The two marked *reproduced* were confirmed by compiling the plugin's own code against small inputs.

### Bugs that corrupt or drop text

| Severity | Where | Defect | Effect |
| --- | --- | --- | --- |
| High, reproduced | `opc-parser.cpp`, `xml_get_text_concat` | Walks the tree with a LIFO stack, so sibling `<t>` runs come out in reverse order. It also collects `<rPh>` phonetic runs. | A shared string with runs ` Hello  ` + `World` yields ` WorldHello  `. A Japanese cell `東京` with furigana yields `トウキョウ東京`. |
| High, reproduced | `pdfium-parser.cpp`; `WITH_NATIVE_UTF_DECODE` is `0` on every platform | The hand-written UTF-16 to UTF-8 loop encodes each surrogate half on its own (CESU-8). | U+1F600 becomes `ED A0 BD ED B8 80` instead of `F0 9F 98 80`: invalid UTF-8 for emoji, CJK Extension B and math alphanumerics. |
| High | `xls-parser.cpp`; default `charset` is `iso-8859-1` | libxls converts BIFF8's UTF-16 strings into the requested charset, then the code converts that to UTF-8. | Every character outside Latin-1 (all Japanese, Chinese, Greek, Cyrillic) is lost by default. Passing `UTF-8` to libxls fixes it. |
| High | `mime-parser.cpp`, `processBodyOrAttachment` | Text parts with no `charset` parameter are skipped. Both halves of `multipart/alternative` are appended with no separator. | Plain US-ASCII mail bodies vanish; HTML mail bodies appear twice, glued together. |

### Structure that is thrown away

- **docx**: heading styles, list numbering, tables, footnotes, headers and footers are not read. `w:tab` and `w:br` are ignored, so words on either side are glued. Text boxes inside `mc:AlternateContent` are read twice, from `Choice` and `Fallback`. A nested `w:p` inside a text box splits the outer paragraph and sends its remaining runs to the inner one.
- **pptx**: slides are read as `slide1.xml`, `slide2.xml`, … until the first gap. The `sldIdLst` order in `presentation.xml` is ignored, so reordered or deleted slides come out wrong or are cut short. Speaker notes are not read.
- **xlsx**: the cell reference `r` is ignored, so empty columns collapse and values shift left. Numbers come out raw, so dates are serials like `45632`. A whole sheet is parsed as one DOM tree, which is slow and memory-heavy on large workbooks.
- **pdf**: one string per page, no lines, blocks, headings or tables. The structure tree of tagged PDFs (`fpdf_structtree.h` is already vendored) and per-character font size and position are both unused.
- **eml/msg**: attachments are never descended into, although the same dispatcher could parse them. RTF bodies in `.msg` rely on Windows RichEdit or macOS Cocoa, so they cannot work on Linux.

### Chunking

- Windows are cut at fixed token counts with no regard for sentences, paragraphs or headings. Chunks start and end mid-sentence.
- A window edge can fall inside a character that byte-level BPE split across 2 tokens. Detokenizing then gives an invalid UTF-8 byte at the chunk's start or end, a real risk for CJK text.
- Each chunk is detokenized piece by piece with `special=true`, rather than with `llama_detokenize` or by slicing the source text. The chunk text can differ from the source, for example in leading spaces.
- In `Collections` mode each spreadsheet row is chunked on its own, which yields hundreds of tiny chunks. Nothing merges small neighbours, as docling's `merge_peers` does.
- Chunks carry no provenance: no page number, heading path, source offsets or item reference, so a retrieval hit cannot be cited.
- `tokens_length` is not checked against the model's `n_ctx_train`, though the unused `validate_params` does exactly that.

### Interface and engineering

- Failure is reported only as `success: false`, with no error code or message.
- The format comes only from the caller. A `.doc` that is really RTF, or a `.xls` that is really HTML (common in exports), just fails.
- `sanitize_docx_buffer` prints to `std::cout`. In a CLI that would corrupt the output stream.
- Platform code (CoreFoundation, Win32 codepages, RichEdit windows) sits inside the parsers, so they cannot build on Linux as they are.
- The 8 copies of the output switch already drift apart: `max_paragraph_length` is honoured in one mode and ignored in another, and `unique_values_only` deduplicates at different levels per parser.

## Technology research

### docling's interface today

docling's CLI is `docling [convert] [OPTIONS] source...`. Sources can be files, directories or URLs. Outputs go to `--output` (default `.`) as `<stem>.<ext>` per format. The [CLI reference](https://docling-project.github.io/docling/reference/cli) lists these flags relevant to a non-ML tool:

| Flag | Values | Default |
| --- | --- | --- |
| `--from` (repeatable) | input formats | all |
| `--to` (repeatable) | `md` `json` `yaml` `html` `html_split_page` `text` `doctags` `vtt` `doclang` `dclx` `chunks` `latex` | `md` |
| `--chunks-type` | `hybrid`, `hierarchical` | `hybrid` |
| `--chunks-max-tokens` | int | the tokenizer's limit |
| `--chunks-tokenizer` | HuggingFace model name or path | `sentence-transformers/all-MiniLM-L6-v2` |
| `--image-export-mode` | `placeholder`, `embedded`, `referenced` | `embedded` |
| `--pdf-password` | string | none |
| `--abort-on-error` | flag | off |
| `--document-timeout` | seconds | none |
| `--output-file` | path; one input and one format only | none |
| `--fail-on` | `never`, `failure`, `partial` | `failure` |
| `-v`, `-vv` | log level | quiet |

OCR, layout, table-model, VLM and ASR flags (`--ocr`, `--pipeline`, `--table-mode`, `--vlm-model`, `--device`) drive neural models. A static C tool would accept and ignore them, or reject them with a clear message.

### Formats

[docling's format list](https://docling-project.github.io/docling/usage/supported_formats/) is now broad: PDF, Office Open XML, legacy Office and RTF (through LibreOffice), ODF, EPUB, iWork, Markdown, MediaWiki, AsciiDoc, LaTeX, HTML and MHTML, CSV, images, audio and video, WebVTT, BoxNote, email, AFP, iCalendar, plus JATS, USPTO, XBRL and docling JSON. Images, audio and video need neural models and are out of scope for a static tool. The cheapest additions reuse parsers the plugin already has:

- **ODT, ODS, ODP**: a zip of XML, the same stack as OOXML.
- **EPUB**: a zip of XHTML, reusing the HTML backend.
- **MHTML**: a MIME message holding HTML, reusing the MIME and HTML backends.
- **CSV**: a table item.
- **RTF**: a small tokenizer (control words, `\u`, `\'hh` in the `\ansicpg` codepage, skipped `\*` destinations). The same code would serve `.msg` RTF bodies and replace RichEdit and Cocoa.
- **WebVTT**, **docling JSON** (as input) and **AsciiDoc**: small text formats.

### DoclingDocument JSON, schema 1.12.0

The top level holds `schema_name` (`"DoclingDocument"`), `version`, `name`, `origin` (`mimetype`, `binary_hash`, `filename`), two tree roots `body` and `furniture`, and flat arrays `groups`, `texts`, `pictures`, `tables`, `key_value_items`, `form_items` plus a `pages` map. Every item has a `self_ref` JSON pointer such as `#/texts/5`, a `parent` and `children` as `{"$ref": ...}`, a `content_layer` (`body` or `furniture`) and a `label`. Text items add `orig`, `text` and `prov`. `prov` is a list of `{page_no, bbox{l,t,r,b,coord_origin}, charspan}` and stays empty for formats without pages. Tables add `data.table_cells` with row and column spans, offsets and header flags, plus a `num_rows` × `num_cols` `grid`.

Text labels include `title`, `section_header` (with `level`), `text`, `list_item`, `caption`, `footnote`, `page_header`, `page_footer`, `code` and `formula`. Group labels include `list`, `section`, `chapter`, `sheet`, `slide` and `inline`. The plugin's parsers can supply most of these from data they already read and discard.

### Chunks JSONL

`--to chunks` writes `<stem>.chunks.jsonl`, one record per line: `filename`, `chunk_index`, `text` (contextualized, with heading path prepended), `raw_text`, `num_tokens`, `headings`, `captions`, `doc_items` (`self_ref` pointers), `page_numbers` and `metadata.origin`. The record is defined in `ChunkedDocumentResultItem`, in docling's `datamodel/service/responses.py`.

The hybrid chunker builds one chunk per item, grouped under headings. It splits chunks that exceed the token budget, then merges small neighbours that share headings and captions (`merge_peers`). Split tables repeat their header row. Neither chunker overlaps chunks. Overlap would be an `extract` extension.

### Static linking, library by library

| Need | Plugin uses | Recommendation for a static build | Language, licence |
| --- | --- | --- | --- |
| PDF | PDFium (DLL on Windows) | Keep PDFium; build `pdf_is_complete_lib=true`, `is_component_build=false`, no V8 or XFA, giving one `libpdfium.a` | C++ with C API, BSD-3 |
| Tokenizer | llama.cpp with Metal, BLAS, OpenMP | Keep libllama + ggml-base + ggml-cpu, all accelerators off; vocab-only load | C++ with C API, MIT |
| ZIP + XML | libopc, libxml2, zlib | Keep libxml2 (use the streaming `xmlTextReader` for sheets); swap libopc for miniz or minizip-ng | C, MIT / zlib |
| OLE2 | libolecf | Keep | C, LGPL-3 (static linking needs relinkable objects) |
| BIFF xls | libxls | Keep; open with `UTF-8` | C, BSD-2 |
| MIME | GMime + GLib, gio, gpgme, libffi | Replace with about 1,000 lines of C, or libetpan's MIME module | C |
| HTML | tidy-html5 | Switch to lexbor, already vendored: HTML5-conformant, faster, includes charset sniffing | C, Apache-2 |
| Markdown | cmark-gfm | Keep | C, BSD-2 |
| Charsets | CoreFoundation, Win32, libiconv | One portable path: libiconv, or libuna (already a libolecf dependency) | C, LGPL |
| JSON out | jsoncpp | A small streaming writer, about 300 lines | C |

The core can be C11, but PDFium and llama.cpp are C++ inside. The binary therefore links `libstdc++`/`libc++` statically and is built with a C++ linker, while the program itself is C. A fully static Linux build needs musl, through Alpine or `zig cc`. pdfium-binaries' musl builds were [listed as failing](https://gitee.com/ak17/pdfium-binaries), so expect to build PDFium yourself there. macOS forbids fully static executables: there, “no dependencies” means only `libSystem`. Windows can link `/MT` with a static PDFium.

libolecf and libuna are LGPL-3. A statically linked closed binary must ship relinkable objects, or those parts must be replaced. That is worth deciding before release.

### Prior art

- [docling.rs (`docling-cli`)](https://docs.rs/crate/docling-cli/0.46.0/source/src/main.rs), a Rust port with `--to md|json|dclx|chunks`, shows a docling-compatible native tool is workable.
- [kreuzberg](https://docs.rs/crate/kreuzberg/4.2.13/source/build.rs), a Rust extraction library, links PDFium statically, a reference for build flags.
- docling's repository ships per-format test sources with ground-truth `.md` and `.json`, including `doc`, `ppt`, `docx`, `pptx`, `xlsx`, `html`, `pdf` and `email`. That is a ready conformance suite.

## Suggested improvements

The biggest single gain is a shared document tree between parsers and output; the rest follow from it. Items 1 to 4 also apply to the 4D plugin as it stands.

1. **Fix the 4 text-corruption bugs.** Walk `<si>` children in order and skip `rPh`. Turn on a correct UTF-16 decoder that pairs surrogates (about 20 lines, no platform API). Open xls with `UTF-8`. Default MIME text parts to `us-ascii`, and prefer one part of `multipart/alternative` (HTML for structure, else plain).
2. **Detect formats from content.** Check magic bytes (`%PDF`, `PK` plus the `[Content_Types].xml` main part, OLE `D0 CF 11 E0` plus stream names, `{\rtf`, a MIME header block, a BOM or `<html`). Use the extension as a hint only.
3. **Return errors.** Use a stable error code and message per failure (`E_PASSWORD`, `E_FORMAT`, `E_CORRUPT`, `E_TOKENIZER`), in the plugin result and as the CLI's exit code and stderr.
4. **Remove dead dependencies.** Drop `tokenizers_*`, `sentencepiece`, `plib`, `mce`, the Metal, BLAS and OpenMP backends and, after the HTML switch, tidy. Expect a much smaller binary and faster builds.
5. **Parse into one tree (DoclingDocument-shaped), then serialize.** That replaces the 8 output switches with one set of writers. Each parser then only has to report what it already sees:
   - docx: `w:pStyle` heading levels (via `styles.xml` `outlineLvl`), `w:numPr` lists, `w:tbl` tables with `gridSpan` and `vMerge`, footnotes, headers and footers as furniture, `w:tab` and `w:br` as whitespace.
   - pptx: slides in `sldIdLst` order as `slide` groups, title placeholders as headings, `a:tbl` tables, notes in their own layer.
   - xlsx, xls, ods, csv: one table per sheet with the real column positions from `r`; number formats applied (dates at least).
   - pdf: lines and blocks from character boxes, headings from font-size rank, page headers and footers from repetition across pages; the structure tree when the PDF is tagged.
   - eml, msg: headers as key-value items, the body, then attachments parsed recursively as child documents.
6. **Chunk on the tree, docling-style, with your tokenizer.** Emit one candidate per item, carrying its heading path. Split oversize items at sentence ends and then at token windows aligned to UTF-8 characters; merge small peers under the same headings. Repeat table headers in split tables. Then optionally add overlap, which the plugin has and docling lacks.
7. **Recover chunk text by offsets, not detokenization.** Keep each item's byte span from tokenizing (llama.cpp can return per-token pieces), so `raw_text` is an exact slice of the source and never splits a character.
8. **Make it fit the llama.cpp pipeline.** Optionally emit `token_ids` per chunk, count BOS/EOS against the budget automatically (`llama_vocab_get_add_bos`/`_eos`), check the budget against `n_ctx_train`, and print the GGUF's tokenizer model and pre-tokenizer type in the output's metadata. An embedding server can then reject mismatched vocabularies.
9. **Fuzz and limit.** Every parser reads untrusted input. Run each one under libFuzzer and AFL++ with ASan; the existing ownership harness shows the habit is already there. Add hard caps for zip expansion ratio, XML depth, OLE chain length and pages.

## CLI design sketch

`extract` is a single static C11 binary: detect, parse into one `dl_doc` tree, then run each requested writer over that tree. Chunks are one more writer, driven by a GGUF vocabulary.

&#91;embedded content: extract pipeline · detect, parse, one tree, writers and chunker\]

Parsers only fill the tree; the GGUF vocabulary is read only by the chunker, so non-chunk outputs need no model file.

### Command line

Flags follow docling's names wherever the meaning is the same, so scripts can switch between the two. Extensions are marked.

```
extract [convert] [OPTIONS] SOURCE...        # files, directories, or - for stdin

  --from FMT            (repeatable) restrict inputs: pdf docx pptx xlsx doc ppt xls
                        msg email rtf html mhtml md csv odf epub txt json_docling
  --to FMT              (repeatable) md json yaml html text doctags chunks   [md]
  --output DIR          output directory                                     [.]
  --output-file PATH    exact path; one source and one --to only (- = stdout)
  --image-export-mode   placeholder | embedded | referenced          [placeholder]
  --pdf-password PW     (docling)      --password PW   (extension: any format)
  --abort-on-error      --fail-on never|failure|partial        [failure]
  --document-timeout S  -v | -vv

  # chunks (docling names; tokenizer is a GGUF path instead of a HF id)
  --chunks-type         hybrid | hierarchical                         [hybrid]
  --chunks-tokenizer    PATH.gguf      (required for hybrid)
  --chunks-max-tokens N                (default: the GGUF's n_ctx_train)
  # extensions
  --chunks-overlap R    0..0.5 fraction of max tokens carried over       [0]
  --chunks-token-ids    add token_ids to each JSONL record
  --chunks-pad MODE     none | mean | cls | last   (pad token_ids to max)  [none]
  --chunks-no-merge     disable merge_peers
  --charset CS          fallback charset for txt/xls/doc/ppt/msg   [auto]
  --unique-values       drop duplicate rows/paragraphs (plugin compatibility)
  -j N                  parse N documents in parallel                       [1]

extract formats         list input and output formats
extract inspect FILE    print detected format, page count, encryption, charset
extract tokenizer FILE.gguf   print vocab type, pre-tokenizer, BOS/EOS/PAD, n_ctx_train
```

Exit codes: `0` all succeeded, `1` a failure counted by `--fail-on`, `2` usage error. Every failure is also one JSON line on stderr: `{"source":…,"code":"E_PASSWORD","message":…}`.

Examples:

```
extract report.docx                                   # -> ./report.md
extract ./inbox --from email --to json --to md -o out/
extract spec.pdf --to chunks --chunks-tokenizer bge-m3-Q8_0.gguf \
        --chunks-max-tokens 510 --chunks-overlap 0.1 --output-file - | jq .text
```

### Source layout

```
src/
  main.c  cli.c            argument parsing, batch loop, exit codes
  detect.c                 magic-byte format detection
  io/      buf.c zip.c ole.c charset.c utf.c     shared readers, one charset path
  model/   dl_doc.c        the tree: items, groups, tables, prov, arena allocator
  parse/   pdf.c docx.c pptx.c xlsx.c doc.c ppt.c xls.c msg.c eml.c
           rtf.c html.c md.c csv.c odf.c epub.c txt.c dljson.c
  write/   json.c yaml.c md.c html.c text.c doctags.c chunks.c
  chunk/   hier.c hybrid.c tok_llama.cpp      (the only C++ file: a thin C shim)
  third_party/  pdfium llama.cpp libxml2 miniz libolecf libxls cmark-gfm lexbor libiconv
```

Parsers never write output and never call platform APIs. Each has one entry point:

```c
typedef struct { const char *password; const char *charset; int max_pages; } ex_opts;
int ex_parse_docx(const uint8_t *buf, size_t len, const ex_opts *o, dl_doc *out, ex_err *err);
```

### The document tree

The tree mirrors DoclingDocument, so the JSON writer is a direct walk and docling's own tools can load the result with `DoclingDocument.model_validate`.

```c
typedef enum { DL_TEXT, DL_TITLE, DL_SECTION_HEADER, DL_LIST_ITEM, DL_CAPTION,
               DL_FOOTNOTE, DL_PAGE_HEADER, DL_PAGE_FOOTER, DL_CODE, DL_FORMULA,
               DL_TABLE, DL_PICTURE, DL_KEY_VALUE, DL_GROUP } dl_kind;

typedef struct { uint32_t page_no; float l, t, r, b; uint32_t cs0, cs1; } dl_prov;

typedef struct dl_item {
  dl_kind   kind;
  uint16_t  group_label;      /* list, section, sheet, slide, chapter, inline */
  uint8_t   layer;            /* body | furniture | notes */
  uint8_t   level;            /* section_header level, list depth */
  uint32_t  self, parent;     /* index into the per-kind array -> "#/texts/12" */
  uint32_t *children; uint32_t n_children;
  str8      text, orig;       /* UTF-8, arena-owned */
  dl_prov  *prov; uint32_t n_prov;
  dl_table *table;            /* cells with row/col spans and header flags */
} dl_item;

typedef struct { dl_origin origin; dl_item *texts, *tables, *groups, *pictures;
                 uint32_t n_texts, n_tables, n_groups, n_pictures;
                 dl_page *pages; uint32_t n_pages; arena *mem; } dl_doc;
```

All strings live in one arena per document and are freed at once. With `-j`, each worker owns its arena, its PDFium instance and its tokenizer state: PDFium is not thread-safe, so PDFs get a lock or a process per worker.

### Writers

- **json** / **yaml**: schema `1.12.0` with `$ref` pointers. Write `binary_hash` as docling does (a 64-bit hash of the file bytes); confirm the exact hash function against docling-core before relying on equality.
- **md**: docling's conventions: `#` depth from heading level, `-` and `1.` lists, GitHub pipe tables, `<!-- image -->` placeholders, furniture omitted.
- **text**: md without markers. **html**: semantic tags with a minimal style. **doctags**: docling's tag set with `<loc_*>` from `prov` bounding boxes, only where pages exist.
- **chunks**: docling's JSONL record unchanged, plus optional fields that docling readers ignore.

```json
{"filename":"spec","chunk_index":7,
 "text":"2 Installation\n2.1 Linux\nDownload the static build and …",
 "raw_text":"Download the static build and …","num_tokens":384,
 "headings":["2 Installation","2.1 Linux"],"captions":null,
 "doc_items":["#/texts/41","#/texts/42"],"page_numbers":[3],
 "metadata":{"origin":{"mimetype":"application/pdf","binary_hash":…,"filename":"spec.pdf"},
             "tokenizer":{"gguf":"bge-m3-Q8_0.gguf","model":"t5","pre":"default"},
             "overlap_tokens":38},
 "token_ids":[0, 4523, …, 2]}
```

### Chunking pipeline

1. Walk the tree in reading order and emit one unit per item, carrying `headings` (the path of `section_header` ancestors) and `captions`. List items of one list form one unit; a table is one unit serialized as `| a | b |` rows. This is the `hierarchical` output.
2. Count tokens for the contextualized text (headings + text) with the GGUF vocabulary, plus BOS/EOS if the model adds them.
3. Split any unit over budget: first at paragraph and sentence boundaries (ICU-free rules for `.!?` plus CJK `。！？`), then at token windows snapped back to UTF-8 character starts. Split tables by rows and repeat the header row.
4. Merge consecutive undersized units with the same headings and captions while they fit (`merge_peers`).
5. If `--chunks-overlap` is set, prepend the tail of the previous chunk within the same heading path, snapped to a sentence start.
6. Recover `raw_text` from source byte offsets, not detokenization; `--chunks-token-ids` adds the ids and optional padding by pooling mode.

### Build

- Linux: Alpine or `zig cc -target x86_64-linux-musl`, `-static`, LTO; PDFium built from source with `pdf_is_complete_lib=true`, `use_custom_libcxx=false`.
- macOS: universal binary, all third-party code static, only `libSystem` dynamic.
- Windows: `/MT`, static PDFium.
- llama.cpp: `BUILD_SHARED_LIBS=OFF GGML_METAL=OFF GGML_BLAS=OFF GGML_OPENMP=OFF GGML_CUDA=OFF`; vocab-only loading needs no compute kernels.
- CMake drives it, with one `third_party/` pin per library and a reproducible build in CI for the 4 targets.

## Roadmap and tests

Build it in five phases, each ending in a usable binary. Each phase's gate is a test that passes, not a date.

| Phase | Scope | Gate |
| --- | --- | --- |
| 0. Port | Lift parsers out of 4D: replace `PA_*` output with a temporary flat writer; one charset path; fix the 4 bugs; static Linux build with PDFium and llama.cpp | `extract --to text` matches the plugin's `Text` output on its own `test/Resources`, except where a bug is fixed |
| 1. Tree | `dl_doc`, detection, json and md writers; docx, pptx, xlsx, html, md, txt, csv parsers emit structure | docling's ground truth for those formats: the same heading, list and table skeleton, text equal after whitespace normalization |
| 2. Chunks | hierarchical and hybrid chunkers on GGUF; token ids, overlap, padding | every chunk within budget per llama.cpp's own count; `raw_text` is valid UTF-8 and a byte slice of the source; same chunk boundaries as docling's HybridChunker when both use the same tokenizer |
| 3. Legacy and mail | doc, ppt, xls, msg, eml, rtf, mhtml into the tree, attachments recursive | docling's `doc`, `ppt` and `email` ground truth; a corpus of Japanese files in CP932 and UTF-16 |
| 4. PDF structure | lines and blocks from character boxes, heading ranks, furniture by repetition, tagged-PDF structure tree; yaml, html, text, doctags writers | docling's `pdf` ground truth scored on reading order and heading recall, accepted below 100% since docling uses layout models |

### Test strategy

- **Conformance**: vendor docling's `tests/data/<format>/sources` and `groundtruth` for each format, and compare normalized trees, not bytes: labels, nesting, table shapes and text.
- **Schema**: validate every JSON output against DoclingDocument's JSON schema, and load it with `docling_core` in CI.
- **Regression**: keep the two reproduced bugs as named tests, a rich-text shared string with `rPh` and a PDF with U+1F600, plus one test per later bug.
- **Robustness**: libFuzzer targets per parser under ASan and UBSan in CI; corpus seeded from the conformance files; hard limits tested with zip bombs, deep XML and cyclic OLE chains.
- **Tokenizer**: for 3 GGUFs (a SentencePiece, a BPE and a WordPiece model), compare token counts with llama.cpp's `llama-tokenize` on the same text.

One decision is still open: whether `extract` stays MIT/BSD-only, which means replacing libolecf and libuna, or accepts LGPL-3 with relinkable object files shipped beside the binary.
