# extract usage reference

```
extract [convert] [OPTIONS] SOURCE...
extract formats
extract inspect FILE...
```

`SOURCE` is a file, a directory, or `-` for standard input. Directories
are read in sorted order; entries whose names start with `.` are skipped;
`-r` descends into subdirectories.

## Options

| Option | Meaning | Default |
| --- | --- | --- |
| `-t`, `--to FMT` | output format, repeatable: `md` `json` `html` `text` | `md` |
| `-f`, `--from FMT` | process only inputs detected as FMT (repeatable; extensions such as `htm` are accepted as aliases) | all |
| `-o`, `--output DIR` | write `DIR/<stem>.<ext>`; created if missing | — |
| `--output-file PATH` | exact output path, one source and one `--to` only; `-` is stdout | — |
| `-r`, `--recursive` | walk subdirectories | off |
| `--charset NAME` | charset for text inputs: `utf-8`, `utf-16le`, `utf-16be`, `utf-32le`, `utf-32be`, `windows-1252`, `iso-8859-1`, `us-ascii` | auto |
| `--password PW`, `--pdf-password PW` | password for encrypted inputs (reserved for P1 parsers) | — |
| `--max-bytes N` | reject inputs larger than N bytes | 536870912 |
| `--max-depth N` | nesting cap for container formats | 64 |
| `--report text\|json` | per-file diagnostics on stderr | `text` |
| `--abort-on-error` | stop at the first failing source | off |
| `--fail-on never\|failure\|partial` | what makes the exit status non-zero; `partial` also counts documents with warnings | `failure` |
| `--compact` | compact JSON instead of 2-space indentation | off |
| `-v`, `--verbose` | report every file, its warnings and a summary | off |
| `-q`, `--quiet` | report nothing but usage errors | off |

Without `--output` or `--output-file`, a single source with a single
`--to` goes to stdout; several sources or formats need `--output`.
When two sources in one run share a stem, later outputs get `-1`, `-2`, ...
(`a/x.txt` and `b/x.txt` give `x.md` and `x-1.md`).

### Accepted and ignored

docling options that select neural models or features this build does not
have are accepted so existing command lines keep working: `--ocr`,
`--no-ocr`, `--force-ocr`, `--tables`, `--no-tables`, `--pipeline`,
`--table-mode`, `--device`, `--vlm-model`, `--asr-model`, `--ocr-engine`,
`--ocr-lang`, `--image-export-mode`, `--num-threads`, `--artifacts-path`,
`--document-timeout`, `--pdf-backend`, `--enrich-*`, `--show-layout`.
`-v` prints a note for each.

## Exit status

| Code | Meaning |
| --- | --- |
| 0 | every source converted (or `--fail-on never`) |
| 1 | at least one source failed |
| 2 | usage error |
| 4 | output could not be written (directory or file) |

Code 3 is reserved for tokenizer/configuration errors (chunking, P2).

## Reports

Errors always go to stderr. With `--report json` each source produces one
JSON line:

```json
{"file":"a.html","status":"ok","format":"html","blocks":12,"charset":"windows-1252","warnings":[]}
{"file":"b.pdf","status":"error","format":"pdf","code":"E_FMT","detail":"pdf: no parser in this build","warnings":[]}
```

`status` is `ok`, `empty` (parsed, no content), `error` or `skipped`
(filtered out by `--from`). Error codes: `E_IO`, `E_FMT`, `E_CAP`,
`E_PASSWORD`, `E_CHARSET`, `E_TOKENIZER`, `E_NOMEM`, `E_ARGS`,
`E_INTERNAL`.

## Input formats

| Format | Detection | Notes |
| --- | --- | --- |
| txt | fallback for text | one paragraph per blank-line-separated run; line breaks inside are kept |
| md | `.md`/`.markdown` text | CommonMark blocks (ATX/setext headings, nested lists, block quotes, fenced and indented code) and GFM tables; inline markup is reduced to plain text as docling stores it |
| html | `<!doctype html`, `<html`, `<head`, `<body` | h1–h6, p, nested ul/ol/li, tables with colspan/rowspan, pre, blockquote; script/style/template skipped; charset from BOM, `<meta>`, `--charset`, then UTF-8/Windows-1252 |
| csv | `.csv`/`.tsv` text | RFC 4180 quoting; delimiter sniffed from `,` `;` tab `|`; first row is the header |
| docx | ZIP with `word/document.xml` | Title and Heading *n* styles (and `outlineLvl`, `basedOn` chains) become headings; numbering definitions and `List …` styles give bullet/numbered lists with depth; tables with `gridSpan`/`vMerge` (nested tables are flattened into their cell); tabs and line breaks kept; deleted revisions, field codes and `mc:Fallback` skipped |
| xlsx/xlsm | ZIP with `xl/workbook.xml` | one heading per sheet, then one table per connected region of non-empty cells (as docling splits sheets); shared and inline strings, booleans, errors, numbers formatted like Excel's General, dates and times from built-in and custom number formats (1900 and 1904 systems); merged cells repeat their value |
| pptx | ZIP with `ppt/presentation.xml` | slides in presentation order; title placeholders become headings (the first slide's centred title is the document title); body placeholders and bulleted paragraphs become list items with their level; tables with merges |

Text decoding: a BOM always wins; then `--charset`; then BOM-less UTF-16
by NUL pattern; then UTF-8 if valid, else Windows-1252. Malformed UTF-8 is
replaced with U+FFFD; NUL bytes are dropped; CRLF and CR become LF.

ZIP containers are opened through their central directory with a
built-in DEFLATE decoder; XML is read with a non-validating parser that
never expands DTD entities. Encrypted (CFB-wrapped) Office files report
`E_PASSWORD`. Decompressed parts are capped at 200 × the input size
(at least 64 MiB) and `--max-bytes`.

Detected but not yet parsed (exit 1, `E_FMT`): pdf, odf, epub, cfb
(doc/xls/ppt/msg), rtf, email (eml/mhtml), other zip.

## Output formats

- **md** — docling's Markdown: title `#`, section header level *k* as
  *k*+1 `#`s, lists indented 4 spaces per level, GitHub tables (header +
  2 minimum width, numeric columns right-aligned, `|` written as
  `&#124;`), `_` escaped as `\_` and `& < >` as entities outside code,
  line breaks inside a paragraph as hard breaks.
- **text** — the same without heading markers, code fences or escaping
  (docling's `export_to_text`).
- **json** — DoclingDocument 1.12.0: `body` tree with `$ref` pointers,
  `groups` for lists (nested lists are children of their parent item),
  `texts`, `tables` with `table_cells` and `grid`, `origin` with mimetype,
  filename and `binary_hash`.
- **html** — standalone semantic HTML5 (`article`, `h1`–`h6`, `p`,
  `ul`/`ol`, `table` with `thead`, `pre`), everything escaped, inline CSS
  only.

## Decisions taken where the specs differ

The six specs in `docs/specs/` disagree in places. Where docling
compatibility and another spec's choice conflicted, docling won:

1. **JSON shape.** `mistral.md` proposed a simplified `extract.document.v1`
   schema; `claude.md` a real DoclingDocument. The output is a real
   DoclingDocument so docling's own tools can load it.
2. **Output layout.** `--output DIR` writes `DIR/<stem>.<ext>` (docling)
   rather than `DIR/<to>/<stem>.<ext>`.
3. **Page breaks** are not written into Markdown (docling's default has no
   page-break placeholder). The IR keeps `UX_PAGEBREAK` for paged formats.
4. **Text output** keeps pipe tables and list markers, as docling's text
   export does, instead of `"  |  "`-joined cells.
5. **Headings.** IR level 1 is docling's `title`; level *n* > 1 is
   `section_header` with `level` *n*−1.
6. **List items** are separate IR blocks with a depth and a list id; the
   writers rebuild the list groups. This keeps the IR flat, as specified.
7. **Arena.** A bump allocator in 64 KiB chunks, no free list; the
   per-document cap is 16 × input size + 64 MiB.
8. **Doctags** will carry no coordinates in v1 (recommended in the spec).

## Known differences from docling

- `binary_hash` is the low 64 bits of SHA-256 of the file. docling derives
  its hash from SHA-256 as well; equality with docling's value has not been
  verified yet.
- docling's own Markdown backend may nest content under section headers;
  extract keeps body items flat under `#/body`. Markdown rendering is the
  same either way.
- Table cells repeat spanned text in every grid position and report
  `row_span`/`col_span` as 1.
- Block quotes have no docling label; they are written as `text` items.
- `prov` is empty for all current (non-paged) formats, as in docling.
- Charts, images, comments, headers/footers and footnotes in Office files
  are not extracted yet; docling turns some charts into tables.
- Checkbox list items and East Asian list numbering are rendered as plain
  list items.
- Code fence info strings map to docling's `CodeLanguageLabel` when they
  name a known language (`py`, `js`, `c++`, ...), otherwise `unknown`.

## Limits

Inline Markdown search (link text, code spans) looks at most 4 KiB ahead,
which keeps inputs full of unmatched `[` or `` ` `` linear. HTML lists
nest at most 16 levels deep and Markdown lists 16 (deeper items share the
deepest level); tables are capped at 512 (HTML), 256 (Markdown) and 4096
(CSV) columns. Spreadsheets keep at most 4 million cells per sheet; extra
cells are dropped with a warning.
