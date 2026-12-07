# extract-cli

`extract` is a standalone C11 command-line tool that converts documents to
[docling](https://github.com/docling-project/docling)-compatible output
(Markdown, DoclingDocument JSON, YAML, DocTags, plain text, HTML and chunks
JSONL) without Python, neural
models or shared libraries. It is a port of the parsing side of
[4d-plugin-extract](https://github.com/miyako/4d-plugin-extract) to a
CLI: one parser per format fills one in-memory document model, and every
output is a writer over that model.

The design is in [`docs/specs/`](docs/specs) (six independent reviews and
specs of the plugin). This repository implements **phase P0** of
[`docs/specs/mistral.md`](docs/specs/mistral.md), with the
docling-compatibility goal from [`docs/specs/claude.md`](docs/specs/claude.md).

## Status

| Area | State |
| --- | --- |
| Input: txt, md, html, csv/tsv | done (built-in parsers, no dependencies) |
| Input: docx, xlsx/xlsm, pptx | done (built-in ZIP, DEFLATE and XML readers) |
| Input: pdf | done (built-in: xref repair, RC4/AES encryption, fonts and CMaps, layout analysis; no OCR or table models) |
| Input: doc, xls, ppt | done (built-in compound-file reader, BIFF8/BIFF5, Word 97 piece tables, PowerPoint records; legacy encryption is reported, not decrypted) |
| Input: msg | done (headers, recipients, plain, HTML or compressed RTF body, HTML encapsulated in RTF) |
| Input: eml, mhtml | done (MIME tree, RFC 2047/2231, quoted-printable/base64, format=flowed; MHTML through the HTML parser) |
| Input: rtf | done (built-in reader: stylesheet headings, list tables, merged table cells, font codepages, `\u` text) |
| Input: odf, epub | detected by content, parsing planned |
| Output: md, json, text, html | done |
| Inline formatting | done for html, md, docx, rtf (bold, italic, underline, strike, sub/superscript, code, links; HTML images as captioned pictures) |
| Rich table cells, furniture | done for html and docx (cells holding formatting, lists, pictures or tables; HTML `<title>`, `<footer>` and content before the first heading as docling's furniture layer) |
| Output: yaml | done (same canonical model as JSON, YAML 1.2) |
| Output: doctags | done (documented flat mapping; not full Docling parity) |
| Output: chunks | done (JSONL; requires supported GGUF tokenizer) |
| GGUF tokenizer and chunking | optional llama.cpp backend builds selected BPE/SPM/UGM support into the executable as static archives |

Formats are detected from content (magic bytes, HTML and mail sniffing);
the file extension only breaks ties between text formats, so an HTML file
saved as `.doc` is still read as HTML.

## Build

The default build uses any C11 compiler and has no third-party runtime
dependency. The optional llama.cpp tokenizer backend requires a C++ compiler
and fetches a pinned llama.cpp source revision to build static archives.

```bash
make            # ./build/extract
make check      # unit, golden and CLI tests
```

or with CMake (Linux, macOS, Windows/MSVC):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

CMake options: `-DEXTRACT_STATIC=ON` (fully static on Linux, `/MT` on
Windows), `-DEXTRACT_SANITIZE=ON` (ASan + UBSan), `-DEXTRACT_WERROR=ON`.
For broader exact GGUF tokenization, configure with
`-DEXTRACT_USE_LLAMA_CPP=ON`. CMake fetches the pinned llama.cpp source and
statically links the tokenizer libraries; the default build remains
dependency-free. See [`docs/STATIC_TOKENIZER.md`](docs/STATIC_TOKENIZER.md)
for provenance, build flags and platform linkage guarantees. macOS still
dynamically links its required system libraries.

Release assets are provided in two variants for each platform:
`*-gguf` includes the statically linked llama.cpp tokenizer and chunks output;
`*-no-gguf` omits GGUF tokenization and chunks entirely. To build the latter
yourself, set `-DEXTRACT_ENABLE_GGUF=OFF`. Both retain the ordinary document
conversion formats. The default local build retains its limited built-in
ASCII GPT-2 tokenizer unless GGUF is disabled explicitly.

## Usage

```bash
extract report.html                       # Markdown to stdout
extract notes.md --to json --output-file notes.json
extract ./inbox -r --from html --to md --to json -o out/   # out/<stem>.md, out/<stem>.json
cat page.html | extract --to text -
extract report.pdf --to chunks --tokenizer tokenizer.gguf -o chunks/
extract inspect data.csv                  # detected format, charset, block counts
extract formats                           # what this build can read and write
```

Flags follow docling's names (`--from`, `--to`, `--output`,
`--output-file`, `--abort-on-error`, `--fail-on`), so scripts can switch
between the two. docling flags that drive neural models (`--ocr`,
`--pipeline`, `--table-mode`, ...) are accepted and ignored. See
[`docs/USAGE.md`](docs/USAGE.md) for the full reference, exit codes, the
JSON report format and the known differences from docling.

## Compatibility with docling

- `--to json` writes a `DoclingDocument` (schema 1.12.0) that
  `docling_core.types.doc.DoclingDocument.model_validate` accepts.
- `--to md` and `--to text` are byte-identical to what docling-core's
  `export_to_markdown()` / `export_to_text()` render from that same JSON,
  including its escaping and table alignment rules. `test/conformance.py`
  checks this for the whole test corpus (it runs in CI).

## Tests

- `test/unit/` — UTF-8/16/32 and codepage conversion (including the
  surrogate-pair bug found in the plugin), JSON escaping, SHA-256, arena,
  detection on mislabeled files, parser and writer cases.
- `test/golden.sh` — every file in `test/corpus/` through every writer,
  compared with `test/golden/` (`UPDATE=1` regenerates).
- `test/cli.sh` — exit codes, output layout, filters, reports, limits,
  YAML/DocTags, GGUF IDs and chunking.
- `test/conformance.py` — DoclingDocument validation and md/text parity
  with docling-core.
- `test/docling_compare.py` — scores Markdown output against docling's
  own ground truth for its test documents (`docx xlsx pptx ...`).
- `test/tools/gen_office.py` — regenerates the Office samples in the
  corpus (needs python-docx, openpyxl, python-pptx); `gen_pdf.py` writes
  the PDF samples by hand (pypdf only for the encrypted one);
  `gen_formatting.py` writes the docx formatting sample;
  `gen_legacy.py` converts the Office samples to doc/xls/ppt with
  LibreOffice and writes an Excel 95 workbook by hand;
  `gen_mail.py` writes the Outlook and e-mail samples (with
  `cfbwrite.py`, a small compound-file writer); `gen_rtf.py` writes the
  RTF samples (LibreOffice for report.rtf);
  `gen_codepages.py` regenerates the codepage tables;
  `gen_pdf_tables.py` regenerates the glyph list and font tables.
- `test/fuzz/` — a libFuzzer harness over all parsers and writers, plus a
  standalone mutation driver for machines without libFuzzer.

## Licence

MIT, see [LICENSE](LICENSE).
