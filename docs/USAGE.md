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
| `-t`, `--to FMT` | output format, repeatable: `md` `json` `yaml` `html` `text` `doctags` `chunks` | `md` |
| `-f`, `--from FMT` | process only inputs detected as FMT (repeatable; extensions such as `htm` are accepted as aliases) | all |
| `-o`, `--output DIR` | write `DIR/<stem>.<ext>`; created if missing | — |
| `--output-file PATH` | exact output path, one source and one `--to` only; `-` is stdout | — |
| `-r`, `--recursive` | walk subdirectories | off |
| `--charset NAME` | charset for text inputs: `utf-8`, `utf-16le`, `utf-16be`, `utf-32le`, `utf-32be`, `windows-1252`, `iso-8859-1`, `us-ascii` | auto |
| `--password PW`, `--pdf-password PW` | password for encrypted PDFs (user or owner password) | — |
| `--max-bytes N` | reject inputs larger than N bytes | 536870912 |
| `--max-depth N` | nesting cap for container formats | 64 |
| `--report text\|json` | per-file diagnostics on stderr | `text` |
| `--abort-on-error` | stop at the first failing source | off |
| `--fail-on never\|failure\|partial` | what makes the exit status non-zero; `partial` also counts documents with warnings | `failure` |
| `--compact` | compact JSON instead of 2-space indentation | off |
| `--tokenizer PATH` | local GGUF tokenizer; required for `--to chunks` | — |
| `--max-tokens N` | maximum chunk token count | 512 |
| `--overlap N` | semantic whole blocks or fixed token overlap | 0 |
| `--min-fill R` | semantic final-chunk merge / fixed tail-drop ratio, 0–1 | semantic: 0.20; fixed: off |
| `--chunks-shape semantic\|fixed` | semantic or fixed chunking | semantic |
| `--pad`, `--no-pad` | pad fixed chunks to `--max-tokens` using GGUF pad ID | off |
| `--pad-reserve N` | fixed-mode content headroom; omit for `max(4, max_tokens/64)` | automatic |
| `--chunks-as-tokens` | include `token_ids` in each chunks JSONL record | off |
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
| 3 | tokenizer/configuration error (missing/unsupported/malformed GGUF) |
| 4 | output could not be written (directory or file) |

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
| md | `.md`/`.markdown` text | CommonMark blocks (ATX/setext headings, nested lists, block quotes, fenced and indented code) and GFM tables; inline markup becomes formatted runs (emphasis, `~~strike~~`, code spans, inline, reference and auto links; images and inline HTML dropped), hard line breaks kept |
| html | `<!doctype html`, `<html`, `<head`, `<body` | docling's HTML backend, ported: the page is parsed as Beautiful Soup's `html.parser` does (no implied end tags, entities as Python's `html.unescape`), then mended as docling mends it (implied `</p>`/`</li>` closed, stray paragraphs fixed, `<br>` kept as line breaks). The result is docling's tree: each heading opens a `header-N` section group that holds what follows it; h1–h6, p, nested ul/ol/li with `start` and markers, description lists (dl/dt/dd), `<details>`/`<summary>`, `<footer>` (a furniture `footer` group), `<figure>`, `<pre>` and code-only paragraphs as code with a language hint or a detected language, checkboxes (`<input type=checkbox>` and checkbox-like classes), other inputs as text, stamp and signature blocks; tables as docling sizes them (the width of the first row, colspan/rowspan, `thead`/`tfoot` order, row and column headers, `row_section` rows) with rich cells (formatting, links, several blocks, lists, pictures or a nested table become a group the cell refers to); b/strong, i/em/var, u/ins, s/del/strike, sub, sup, code/kbd/samp and `a href` as formatting, mixed text as `inline` groups; `img` as a picture captioned by its `figcaption` or alt text; docling's Unicode clean-up; script, noscript, style, template and hidden elements skipped; the `<title>` and everything before the first heading (outside lists and tables) are furniture: in the JSON only, not in md, text or html (an e-mail HTML body has neither); charset from BOM, XML declaration or `<meta>`, `--charset`, then UTF-8/Windows-1252 |
| csv | `.csv`/`.tsv` text | RFC 4180 quoting; delimiter sniffed from `,` `;` tab `|`; first row is the header |
| docx | ZIP with `word/document.xml` | as docling's Word backend: Title and Heading *n* styles (and `outlineLvl`, `basedOn` chains, numbered headings) become a title and headings; numbering definitions and `List …` styles give bullet/numbered lists with their markers, nesting, resumed numbering and lists nested by indentation; Code-styled paragraphs become code blocks with a detected language; checkboxes; tables with `gridSpan`/`vMerge`/`gridBefore`/`gridAfter`, rich cells as docling decides them (several paragraphs, formatted runs, pictures, text boxes, nested tables) and single-cell tables unwrapped into the text; pictures (DrawingML and VML, grouped pictures in a picture area), charts as pictures with their data, text boxes and shape text; equations (OMML) as LaTeX `formula` items — inline in their paragraph, standalone, in list items, and as `$…$` in table cells; headers and footers per section (first page, even pages, linked to the previous section) and footnotes/endnotes as furniture; comments in the notes layer with the items they refer to; hidden text in the invisible layer; run bold, italic, underline, strike and sub/superscript, and external hyperlinks; tabs and line breaks kept; deleted revisions, field codes and `mc:Fallback` skipped |
| xlsx/xlsm | ZIP with `xl/workbook.xml` | as docling's Excel backend: a `sheet` group per sheet (hidden sheets in the invisible layer), one table per connected region of values and merged cells (a merged title row over a header row becomes a text), merged cells as one cell with its span; values as openpyxl reads them and docling formats them (dates, times and durations from built-in and custom number formats in the 1900 and 1904 systems, currencies, percentages, `True`/`False`); pictures, charts (title as caption, chart type as classification, cached series as chart data) and images placed in cells (rich cells holding a picture with its alt text); items in sheet cell coordinates, listed by their top row; cell comments, legacy and threaded, as notes-layer comment groups linked from the table they are on |
| pdf | `%PDF-` in the first 1 KiB | the text layer, laid out without models: see below |
| pptx | ZIP with `ppt/presentation.xml` | as docling's PowerPoint backend: a `chapter` group and a page (slide size, EMU) per slide; shapes in reading order (rows of tops within 45720 EMU, then left to right, placeholder positions inherited from the layout and master), groups recursed; each paragraph of a text shape is an item with the shape's box: a `title` per paragraph of a title placeholder, list items from the bullet that applies (paragraph, shape list style, layout placeholder, master text styles, else indent level), nested by level with their markers (`1.`, `a)`, `(iv)`, …), other paragraphs as `paragraph`; footer, date and slide-number placeholders are furniture; hidden shapes and slides are invisible; tables with merged cells; pictures (also picture fills) when their part is an image; charts as pictures with caption, classification and data; a shape's link on its text; speaker notes and comments in the notes layer. Equations are left out |
| doc | compound file with a `WordDocument` stream | Word 97–2003: text through the piece table (8-bit and UTF-16 pieces), headings from built-in heading styles, `Heading n`/`Title` style names or outline levels (so localized style names work), bullet and numbered lists from the list tables, tables with merged cells laid out on their cell edges, field results without field codes, inline pictures as pictures. Word 6/95 files give their text as paragraphs |
| xls | compound file with a `Workbook` or `Book` stream | Excel 97–2003 (BIFF8) and Excel 5/95 (BIFF5, codepage from the file): the same output as xlsx — a sheet group per worksheet, one table per region, numbers and dates formatted from the cell's number format, formula results, merged cells; no pictures, charts or comments |
| ppt | compound file with a `PowerPoint Document` stream | PowerPoint 97–2003, read like pptx (docling converts it with LibreOffice and reads the pptx): slides in order through the persist directory (stream order when it is damaged) with their groups and pages, shapes in the same reading order, boxes converted as LibreOffice does; title paragraphs, list items (numbered when the paragraph has automatic numbering) and paragraphs per text box; tables rebuilt from their cells' positions; speaker notes in the notes layer |
| msg | compound file with `__properties_version1.0` | Outlook message, as docling's email backend writes it: the subject as the title, then `From:`, `To:`, `Cc:` and `Date:` (ISO 8601, UTC) lines, then the body split into paragraphs at blank lines. The sender comes from the transport headers' `From:` when present, else the sender name and SMTP address. Bcc recipients and attachments are not shown. A plain-text body wins over an HTML body, which is converted like an HTML file; Unicode and 8-bit properties (decoded with the message codepage) both work |
| email | RFC 5322 header block (`.eml`) | the same output as msg: subject title, `From:`/`To:`/`Cc:` (encoded words decoded after the address list is split, groups flattened, comment names used), `Date:` converted to UTC, then the body. Body parts are chosen as mailparser chooses them: attachments (named parts, Content-ID parts that are not text, RTF parts, `attachment` dispositions) are skipped; all plain-text parts are used, `format=flowed` joined; else all HTML parts; else every other text part. Charsets come from the part (ISO-2022-JP, Shift_JIS, GBK, ... included) |
| mhtml | e-mail headers with a top-level `multipart/related` and no recipients, or `.mht`/`.mhtml` | a saved web page: the HTML root of the `multipart/related` part (its `start` part, or the first; the last HTML alternative), converted as an HTML file. Images and other resources are not used |
| rtf | `{\rtf` | the Title style is the title; `heading n` styles and outline levels are section headers; `\ls` paragraphs (and the older `\pn` numbering) are list items, bulleted or numbered from the list table; `\trowd`/`\cell`/`\row` tables laid out on their cell edges with merged cells repeated; field results without field codes (a `HYPERLINK` field links its result); `\b`, `\i`, `\ul`, `\strike`, `\sub`/`\super` as formatting on paragraphs and list items; pictures as picture items. Text is decoded with each font's charset (`\fcharset`, `\cpg`) or `\ansicpg`, double-byte codepages included, and `\u` escapes with their `\uc` fallbacks skipped. Headers, footers, footnotes, annotations and hidden text are left out |

Text decoding: a BOM always wins; then `--charset`; then BOM-less UTF-16
by NUL pattern; then UTF-8 if valid, else Windows-1252. Malformed UTF-8 is
replaced with U+FFFD; NUL bytes are dropped; CRLF and CR become LF.

ZIP containers are opened through their central directory with a
built-in DEFLATE decoder; XML is read with a non-validating parser that
never expands DTD entities. Encrypted (CFB-wrapped) Office files report
`E_PASSWORD`, and so do password-protected doc, xls and ppt files: their
RC4 encryption is recognised but not decrypted yet. Decompressed parts are capped at 200 × the input size
(at least 64 MiB) and `--max-bytes`.

Legacy Office files are compound files (OLE2): a built-in reader follows
their allocation tables with every chain bounded, so cyclic or truncated
files end instead of looping. 8-bit text is decoded through built-in
codepage tables (Windows 874 and 1250–1258, Shift_JIS, GBK, UHC, Big5,
EUC, ISO-2022-JP, ISO-8859-x, KOI8, Mac and DOS codepages).

Detected but not yet parsed (exit 1, `E_FMT`): odf, epub, other
compound files, other zip.

### PDF

The PDF reader is built in (no PDFium or other library):

- **Objects**: cross-reference tables and streams, hybrid files, object
  streams, incremental updates; a damaged or missing cross-reference
  table is rebuilt by scanning for objects. Filters: Flate, LZW (with
  PNG/TIFF predictors), ASCIIHex, ASCII85, RunLength; image codecs are
  not decoded.
- **Encryption**: the standard security handler, RC4 40–128 bit,
  AES-128 and AES-256 (revisions 2–6), with the user or the owner
  password. A missing or wrong password is `E_PASSWORD`; files with an
  empty user password open without one.
- **Text**: ToUnicode CMaps, simple-font encodings (standard, WinAnsi,
  MacRoman, PDFDoc, Symbol, ZapfDingbats, Differences, the built-in encoding of
  embedded Type 1 programs) through the Adobe Glyph List, composite fonts
  with Identity, UCS-2/UTF-16 or embedded CMaps, Type 3 fonts, form
  XObjects, the standard 14 font widths when a font has none. Ligatures
  (U+FB00–FB06) are written as letters.
- **Layout**: glyphs are grouped into lines; running headers, footers and
  page numbers (repeated at the page edges, or tagged as pagination
  artifacts) are dropped; reading order comes from a recursive XY-cut
  that follows column gutters; paragraphs break on vertical gaps, font
  changes, indents and list markers, and a hyphen at a line end is joined
  (`high-` + `quality` → `highquality`, as docling does). Lines in
  right-to-left scripts are reordered from visual to logical order;
  pages whose text mostly runs vertically are laid out in a turned frame.
- **Classes**: headings (larger or bold short paragraphs, written as
  docling's section headers, `##`), list items (bullets stripped; `1.`
  numbered; `(a)` and `[1]` kept in the text), monospaced blocks as code,
  images and figure-like form XObjects as pictures (`<!-- image -->`;
  text drawn on them is dropped, as in docling). Numbered one-line
  section titles (`4.1 Results`) keep their number; paragraphs after a
  References or Bibliography heading become list items. A line ending in
  leader dots and a page number (a contents entry) ends its paragraph.
- **Tables**: tables drawn with rules are rebuilt from the lines and
  filled boxes on the page: full grids, booktabs-style tables (top,
  middle and bottom rules only) and shaded rows. Columns come from the
  vertical rules or, without them, from the gaps between the cell texts;
  rows from the horizontal rules or the text lines. Inside a ruled
  column, gaps that no body text crosses split it further (vertical
  rules that only part groups of columns). Cells that no rule separates
  are merged, across columns and across rows (a cell spanning rows, with
  the empty rows it reaches into kept); the band above the first inner
  rule is the header, cut into a row per line or at a shorter rule when
  its text heads a group of columns. A band of stacked entries (three
  lines or more, two columns or more with a short entry on every line,
  numbers in one) is a row per line, and a column with a single text in
  the band spans it. Rules that only edge a line of text
  (a highlight box) do not part rows. Right-to-left cell text is
  reordered.
  Rules around pictures, and grids of very short labels, are not taken
  as tables.
  Tables drawn without rules are found from the text alone: rows whose
  pieces keep to the same three or more columns (two columns when the
  second holds short values, mostly numbers, beside labels, or short
  words under a bold header row, with a clear gap between), and header
  lines
  stacked above. A line with nothing in the first column, or indented
  there, continues the cell text of the row above (a row of numbers
  stays a row). Such a block is kept when its cells are short and mostly
  data (numbers, ticks, codes) and its rows share a baseline; a table of
  words needs five rows or more, every column flush left or right, and
  lines that do not read as running text (lowercase starts, hyphenated
  breaks). Author blocks, equations, side-by-side lists, chart labels,
  newspaper columns and the body text of a neighbouring page column stay
  text. Text drawn inside a figure is never a table; a bold first row is
  the header. A row label spans the rows of values under it whose first
  cell is empty.
- **Form fields** (AcroForm widgets): text, choice, checkbox and radio
  fields with their values become docling's `field_region`/`field_item`
  groups. The key is the text beside the widget (left of a checkbox,
  else left of or above a text field), the value is the field value
  (`kind: fillable`), and a checkbox gets a `checkbox_selected` or
  `checkbox_unselected` item. Push buttons, signatures and hidden
  fields are skipped.
- **Links**: URI link annotations link the paragraph they cover.
- **JSON** carries `prov` (page and bottom-left bounding box) for every
  item and the page sizes.

Not done: OCR of scanned pages (a document without a text layer converts
with a warning and no text), tables of contents as tables (docling's
models make one; here each entry is a paragraph), annotations other
than links and form fields.

## Output formats

- **md** — docling's Markdown: title `#`, section header level *k* as
  *k*+1 `#`s, lists indented 4 spaces per level, GitHub tables (stacked
  header rows joined per column with ` - `, header + 2 minimum width, numeric columns right-aligned, `|` written as
  `&#124;`), `_` escaped as `\_` and `& < >` as entities outside code,
  line breaks inside a paragraph or list item as hard breaks. Inline
  formatting as docling writes it: `**bold**`, `*italic*`, `~~strike~~`,
  code spans, `[text](url)` for relative links and the http(s), ftp(s),
  sftp, mailto, tel and file schemes (other links keep their text);
  white space at the edge of a run goes outside the markers. Underline,
  subscript and superscript are not marked (docling's default). A
  picture's caption comes before its `<!-- image -->`.
- **text** — the same without heading markers, code fences, escaping or
  formatting (docling's `export_to_text`).
- **json** — DoclingDocument 1.12.0: `body` tree with `$ref` pointers,
  `groups` for lists (nested lists are children of their parent item),
  `texts`, `tables` with `table_cells` and `grid`, `origin` with mimetype,
  filename and `binary_hash`. Text with one formatting carries
  `formatting` (and `hyperlink`) itself; mixed text becomes an `inline`
  group of runs (for a heading or list item, its first child, with the
  item's own text empty), as docling builds it. Link targets are
  normalised as pydantic does (lowercase scheme and host, punycode,
  default port dropped, dot segments resolved, percent-encoding; paths
  without a scheme cleaned like `PurePosixPath`). Pictures carry their
  caption as a `caption` child.
- **yaml** — the same canonical DoclingDocument data as JSON, emitted as
  YAML 1.2 block style with quoted string scalars. Numbers, booleans, nulls,
  arrays and mappings retain their JSON types.
- **html** — standalone semantic HTML5 (`article`, `h1`–`h6`, `p`,
  `ul`/`ol`, `table` with `thead`, `pre`, `figure`/`figcaption`;
  `strong`, `em`, `u`, `del`, `sub`, `sup`, `code` and `a` for runs, links
  only for the schemes above), everything escaped, inline CSS only. The
  content follows docling's HTML export: line breaks as `<br>` (not in
  code), a list item's original marker as its `list-style-type` (so
  `<ol start="42">` still counts from 42), `<th>` for column headers, row
  headers and row sections, inline code items as `<code>`, code blocks
  with `class="language-…"` for a known language, and no element for an
  empty list or a picture without caption or meta. The page around it
  (an `article` and a short stylesheet instead of docling's `div.page`
  and stylesheet, `<p>` instead of `span.inline-group`) is extract's own.
- **doctags** — a stable flat projection: level-1 headings map to
  `<title>`, deeper headings to `<section_header_level_N>`, paragraphs to
  `<text>`, list items to `<list_item>` / `<ordered_list_item>`, and code,
  quote, formula and picture blocks to their same-named tags. Tables map
  to `<table><row><cell>…`; page breaks map to `<page_break/>`. Text is
  XML-escaped. Inline formatting, coordinates and other Docling-specific
  metadata are omitted; this is not full DocTags parity.
- **chunks** — one JSON object per line with `seq`, `text`, `token_count`,
  `heading_path`, `provenance`, `char_start` and `char_length`. Provenance
  is an array of page/source-span records; unknown page/offset values are
  JSON `null`. `pages` is also included as a convenience. Fixed-mode
  character spans refer to the flattened text fed to the tokenizer.
  `--chunks-as-tokens` adds exact `token_ids`. Chunks require
  `--tokenizer PATH`; ordinary parsing and other output formats never
  load or depend on a GGUF file.

Release binaries ending in `-no-gguf` (or `-no-gguf.exe`) omit GGUF
tokenization and chunks; `formats` and `--help` reflect this. Select the
`-gguf` release binary to use these options. Build a no-GGUF binary with
`-DEXTRACT_ENABLE_GGUF=OFF`.

The default build uses a dependency-free GGUF tokenizer that supports only
`tokenizer.ggml.model = gpt2` with `tokenizer.ggml.pre = gpt2`, and only
ASCII input. Token IDs are exact for this supported byte-BPE contract.
For broader exact support, configure with `-DEXTRACT_USE_LLAMA_CPP=ON` and
allow CMake to fetch and build the pinned llama.cpp source. The optional
backend delegates tokenization and detokenization to
llama.cpp and accepts BPE (`gpt2` with `gpt-2`, `llama-bpe` or `llama3`
pre-tokenizers), LLaMA SPM (`llama` with `llama-spm`,
`llama` or `spm`), and T5 UGM (`t5` with
`t5`). Other vocab or pre-tokenizer families, missing required metadata and
malformed GGUF files fail explicitly with exit code 3; token counts are never
estimated. The default build remains independent of llama.cpp. The optional
backend statically links llama.cpp and ggml. macOS system libraries remain
dynamically linked as required by the platform; see
[`STATIC_TOKENIZER.md`](STATIC_TOKENIZER.md) for build provenance and linkage checks.

Semantic chunks accumulate document blocks under their heading path,
prefer sentence boundaries when a block is too large, and use token
windows only when a sentence itself exceeds the budget. `--overlap` repeats
whole semantic blocks where they fit within one quarter of the token
budget. A short final semantic chunk is merged when it fits the budget;
any repeated overlap prefix is excluded from that merge. Fixed chunks cut
the encoded document into token windows;
`--pad-reserve` reduces content capacity (default `max(4, max_tokens/64)`),
and `--pad` fills each window to the requested maximum with the GGUF pad
token. In fixed mode, an underfilled final window is retained unless
`--min-fill R` is explicitly supplied; then the final window is dropped
when its content is below that fraction of `--max-tokens`.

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
4. **Text output** keeps pipe tables, list markers and `$…$`/`$$…$$`
   around formulas, as docling's text export does, instead of
   `"  |  "`-joined cells.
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
- Merged table cells are one cell with its span for xlsx, xls, pptx and
  ppt (and rich cells everywhere); other formats repeat the text in every
  grid position with spans of 1.
- Block quotes have no docling label; they are written as `text` items.
- `prov` is empty for non-paged formats, as in docling; PDF items carry
  the page and a bounding box.
- PDF: docling uses layout and table-structure models; extract uses
  geometry only. Tables without rules need three columns, and five
  aligned rows when they hold words (docling's model finds any table, and keeps right-to-left cell
  text in visual order), heading detection relies on font size, weight and section
  numbers, and figure text is only removed for images and small-text
  form XObjects (vector drawings keep their labels).
  `test/docling_compare.py ... pdf` scores the difference (mean 88 of 100
  on docling's own test PDFs).
- docx: pictures are placeholders without image data. Equations are
  converted to LaTeX as docling does; in HTML they are written as
  `<pre>`/`<code>` LaTeX (docling's output without MathML), not MathML.
  Drawings that docling renders with LibreOffice (shapes without a picture)
  stay single empty pictures.
- doc: charts, comments, headers/footers and footnotes are not extracted
  yet.
- doc, xls and ppt: docling converts them with LibreOffice first. A Word
  `Title` paragraph comes out as a top-level section header (`##`), as in
  docling's results for .doc; every PowerPoint slide title is a `#`
  heading. Bold and italic are not marked in these formats yet. ppt boxes
  can differ from LibreOffice's by a rounding step, and its pptx export
  makes the slide one master unit wider.
- Rich table cells (a cell with formatting, links, several paragraphs,
  lists, pictures or a nested table becomes a group of items that the
  cell refers to, as in docling) come from HTML and docx; in other
  formats a cell is plain text. xlsx, pptx and PDF text carries no formatting.
- HTML: docling's own HTML tests give the same JSON and Markdown (31 of
  32 files; the other has a form, which docling turns into key-value
  items and extract reads as ordinary text). Forms and their fields are
  not extracted as key-value items. Pictures carry no image data.
- msg: HTML bodies keep their bold, italic and links as Markdown markers
  in the text, as docling writes them. A body stored only as compressed
  RTF is read (HTML encapsulated in RTF as HTML); docling gives no body
  for it.
- email: calendar parts (meeting invitations, `.ics` attachments) are
  not converted; docling adds them under a `Calendar` heading. Bodies in
  7-bit charsets such as ISO-2022-JP are decoded; docling (through
  mailparser) leaves them as raw escape sequences.
- mhtml: converted as an HTML file; images are pictures without image
  data.
- rtf: docling converts RTF with LibreOffice and reads the docx, so the
  output follows the docx reader. Field results are kept as stored (LibreOffice recomputes page numbers),
  and a monospaced paragraph without a code style is not taken as code.
- Checkbox list items and East Asian list numbering are rendered as plain
  list items.
- Code fence info strings map to docling's `CodeLanguageLabel` when they
  name a known language (`py`, `js`, `c++`, ...), otherwise `unknown`.

## Limits

Inline Markdown search (link text, code spans) looks at most 4 KiB ahead,
which keeps inputs full of unmatched `[` or `` ` `` linear; emphasis
matching stops after about 4 million steps per paragraph and leaves the
rest as literal text. HTML elements nest at most 4 × `--max-depth`
(256) deep, deeper content going to the deepest element kept; an HTML
cell spans at most 1000 columns and 65534 rows, and a table that would
not fit in memory fails the file with `E_NOMEM`. Markdown lists nest 16
levels deep (deeper items share the deepest level); tables are capped at
256 (Markdown) and 4096 (CSV) columns. Spreadsheets keep at most 4 million cells per sheet; extra
cells are dropped with a warning.
