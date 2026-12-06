# Technical Specification
# Extract — Standalone Document Extraction and Conversion CLI

**Project:** Extract  
**Reference implementation:** https://github.com/miyako/4d-plugin-extract  
**Reference project:** https://github.com/docling-project/docling  
**Target platforms:** Windows x64, macOS Universal (arm64 + x86_64)  
**CLI language:** C  
**Parser implementation:** Reuse existing C/C++ parser implementations  
**Distribution:** Self-contained executables with statically linked third-party dependencies  
**Primary use case:** Document preprocessing for LLM, embedding and vector database retrieval pipelines.

---

# 1. Project Objective

Develop a standalone command-line application that extracts, normalizes, structures and converts documents into machine-readable formats suitable for downstream processing.

The application shall reuse the document parsers implemented in:

https://github.com/miyako/4d-plugin-extract

Its command-line interface and general conversion workflow should be similar to:

https://github.com/docling-project/docling

Supported input and output formats should follow Docling's documented format catalogue:

https://docling-project.github.io/docling/usage/supported_formats/#supported-input-formats

However, this project is not intended to reproduce Docling's internal implementation or its AI-powered document understanding capabilities.

The objective is to build a lightweight, offline, self-contained document extraction and conversion utility with particular emphasis on:

1. Accurate text extraction.
2. Preservation of document structure.
3. Consistent machine-readable JSON.
4. Markdown conversion.
5. Token-aware overlapping chunk generation.
6. GGUF tokenizer compatibility.
7. Reliable preprocessing for retrieval-augmented generation (RAG).
8. Batch processing.
9. Cross-platform deployment without external runtime dependencies.

The existing plugin's GGUF-based tokenization and overlapping chunking are important differentiating features and must be retained.

## 1.1 Fundamental requirements

The following requirements are mandatory.

| Requirement | Specification |
|---|---|
| CLI language | C |
| Parser implementation | Reuse existing parser code |
| C++ | Permitted internally for existing parsers and libraries |
| Public API | C ABI |
| Build system | CMake |
| Windows | x64 |
| macOS | Universal binary |
| Third-party dependencies | Statically linked where possible |
| Runtime | No Python, Java, Node.js, LibreOffice or external parser installations |
| Network | No network access required |
| Input | Files, directories and stdin |
| Output | Files, directories and stdout |
| Default output | Markdown |
| Structured output | JSON |
| Chunking | GGUF tokenizer |
| Batch processing | Required |
| Error reporting | Structured and machine-readable |
| Testing | Automated regression tests |

The CLI must not depend on the 4D Plugin API.

The existing 4D plugin should eventually be able to reuse the same parser core, rather than maintaining an independent implementation.

---

# 2. Repository Assessment and Code Reuse

Before implementation, inspect the complete source tree of:

https://github.com/miyako/4d-plugin-extract

Do not rewrite existing parsers without first assessing their capabilities and limitations.

The existing implementation includes the following parser families:

| Parser | Existing implementation | Formats |
|---|---|---|
| PDFium | C++ | PDF |
| OPC | C++ | DOCX, XLSX, PPTX |
| OLECF | C++ | DOC, PPT, MSG |
| XLS | C++ | XLS |
| GMime | C++ | EML/MIME |
| Tidy | C++ | HTML |
| Markdown | C++ | MD |
| Text | C++ | TXT |
| Chunker | C++ | GGUF tokenization and chunking |

The exact supported subformats and parser capabilities must be verified against the current source code.

## 2.1 Reuse policy

The developer must:

- Preserve existing parser functionality.
- Preserve existing format-specific extraction logic.
- Preserve character encoding handling.
- Preserve spreadsheet extraction capabilities.
- Preserve legacy Office extraction capabilities.
- Preserve email metadata extraction.
- Preserve PDF page extraction.
- Preserve GGUF tokenizer integration.
- Preserve token-aware overlapping chunking.

The developer must not replace these parsers with LibreOffice, external conversion services or Python packages.

Where an existing parser is incomplete, improve it or introduce a dedicated native implementation.

## 2.2 Remove 4D dependencies

The current parser implementations are coupled to the 4D Plugin API.

Examples include:

- `PA_ObjectRef`
- `C_TEXT`
- `4DPluginAPI.h`
- `4DPlugin-JSON.h`
- 4D-specific object construction
- 4D-specific memory management

These dependencies must be removed from the parser core.

Parser functions must not construct 4D objects or write directly into 4D-owned data structures.

Instead, parsers must populate a platform-independent document representation.

The 4D-specific interface should eventually become an adapter around the shared parser library.

## 2.3 Parser interface refactoring

Replace interfaces resembling:

```cpp
bool pdfium_parse_data(
    std::vector<uint8_t>& data,
    PA_ObjectRef obj,
    output_type mode,
    ...
);
```

with an interface independent of 4D.

The preferred architecture is:

```text
4D Plugin API       Standalone CLI
      |                   |
      v                   v
 4D Adapter          C CLI Frontend
      |                   |
      +---------+---------+
                |
                v
         C Public API
                |
                v
        Document Core
                |
        +-------+-------+
        |       |       |
      PDF    Office   Email
        |       |       |
        +-------+-------+
                |
                v
        Canonical Document
                |
        +-------+-------+
        |               |
     Exporters       Chunker
```

Existing C++ parsers may remain C++.

The CLI entry point, argument handling and public API must be C.

Do not attempt an unnecessary full rewrite of the existing parser implementations in C.

---

# 3. Architecture

The implementation must be divided into independent layers.

## 3.1 CLI frontend

Responsibilities:

- Parse command-line arguments.
- Validate options.
- Detect input formats.
- Dispatch files to the parser registry.
- Manage batch processing.
- Invoke exporters.
- Invoke the chunking subsystem when requested.
- Handle stdout and stderr.
- Return appropriate process exit codes.

The CLI must not contain format-specific parsing logic.

## 3.2 Public C API

Provide a stable C interface for document parsing, document inspection, conversion and chunking.

Use opaque handles for internal C++ objects.

Suggested API:

```c
#ifndef EXTRACT_H
#define EXTRACT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ex_document ex_document;
typedef struct ex_options ex_options;
typedef struct ex_error ex_error;
typedef struct ex_chunker ex_chunker;

typedef enum {
    EX_OK = 0,
    EX_ERROR,
    EX_UNSUPPORTED_FORMAT,
    EX_INVALID_DOCUMENT,
    EX_PASSWORD_REQUIRED,
    EX_INVALID_PASSWORD,
    EX_RESOURCE_LIMIT,
    EX_TOKENIZER_ERROR,
    EX_IO_ERROR,
    EX_SERIALIZATION_ERROR
} ex_status;

ex_options *ex_options_create(void);

void ex_options_free(ex_options *options);

ex_status ex_parse_file(
    const char *path,
    const ex_options *options,
    ex_document **document,
    ex_error **error
);

ex_status ex_parse_memory(
    const void *data,
    size_t size,
    const char *format_hint,
    const ex_options *options,
    ex_document **document,
    ex_error **error
);

void ex_document_free(ex_document *document);

void ex_error_free(ex_error *error);

const char *ex_error_message(const ex_error *error);

const char *ex_error_code(const ex_error *error);

const char *ex_version(void);

#ifdef __cplusplus
}
#endif

#endif
```

This is the initial interface proposal. Adjust details where necessary, but preserve the following principles:

- C-compatible headers.
- No C++ types exposed.
- Explicit ownership.
- No exceptions crossing the ABI boundary.
- Thread-safety documented.
- All allocated resources released through corresponding API functions.
- Consistent error reporting.

The library must not require the caller to know which parser is used internally.

## 3.3 Document model

All parsers must populate one common internal document model.

Do not generate JSON independently inside each parser.

Do not let each parser invent its own paragraph, page or metadata structure.

Introduce a common document tree.

---

# 4. Canonical Document Representation

The canonical document representation is one of the most important parts of this project.

It must be sufficiently expressive to support Markdown, JSON, HTML, plain text, YAML and retrieval-oriented chunks.

It should preserve the original document's meaningful structure without pretending to reproduce information that the underlying parser cannot extract.

## 4.1 Document structure

Suggested conceptual representation:

```json
{
  "schema_version": "1.0",
  "name": "example.docx",
  "format": "docx",
  "metadata": {
    "title": "Example",
    "author": "Author",
    "created": null,
    "modified": null
  },
  "content": [
    {
      "type": "heading",
      "level": 1,
      "text": "Introduction"
    },
    {
      "type": "paragraph",
      "text": "This is an example."
    },
    {
      "type": "table",
      "rows": [
        ["Name", "Value"],
        ["Example", "100"]
      ]
    }
  ],
  "pages": [],
  "warnings": []
}
```

The example is illustrative. The final schema must be formally documented.

## 4.2 Required node types

Support at least:

- Document.
- Section.
- Heading.
- Paragraph.
- Text.
- List.
- List item.
- Table.
- Table row.
- Table cell.
- Image reference.
- Hyperlink.
- Page break.
- Page.
- Code block.
- Footnote.
- Caption.
- Header.
- Footer.
- Metadata.

The internal model may use a tree or an equivalent hierarchical representation.

Each node should have:

- Type.
- Text or structured content.
- Optional attributes.
- Optional children.
- Optional source provenance.
- Optional page information.

## 4.3 Provenance

Preserve source information wherever available.

Examples:

```json
{
  "type": "paragraph",
  "text": "Example paragraph.",
  "provenance": {
    "page": 3,
    "paragraph_index": 12
  }
}
```

Provenance should be optional because not all formats have pages.

Do not invent page numbers or offsets for formats that do not expose them.

## 4.4 Metadata

Extract available document metadata.

Examples:

- Title.
- Author.
- Subject.
- Creator.
- Creation date.
- Modification date.
- Language.
- Source filename.
- File format.
- File size.
- Content hash.

Preserve format-specific metadata where useful.

## 4.5 Normalization

Implement a shared normalization stage.

Requirements:

- Output valid UTF-8.
- Normalize line endings.
- Handle invalid encoding safely.
- Preserve meaningful whitespace.
- Avoid accidental word concatenation.
- Preserve paragraph boundaries.
- Preserve Unicode characters.
- Handle soft hyphens consistently.
- Avoid destroying meaningful table structure.

Do not apply aggressive whitespace normalization that damages document meaning.

Normalization behavior must be configurable where it changes the extracted content.

---

# 5. Parser Registry and Input Formats

Introduce a parser registry.

Each parser must register:

- Supported extensions.
- Supported format identifiers.
- Optional MIME types.
- Format detection function.
- Parsing function.
- Parser-specific options.
- Capabilities.

Example:

```cpp
struct ParserDescriptor {
    const char *name;
    const char **extensions;
    bool (*can_parse)(const uint8_t *, size_t);
    ex_status (*parse)(
        const uint8_t *,
        size_t,
        const ex_options *,
        Document *,
        Error *
    );
};
```

This is conceptual; implementation details may differ.

## 5.1 Format detection

Use the following priority:

1. Explicit `--from` argument.
2. File signature/magic bytes.
3. Extension.
4. Unsupported-format error.

Do not rely exclusively on file extensions.

For container formats, inspect the package contents to distinguish DOCX, XLSX, PPTX, EPUB and other ZIP-based formats.

Do not assume every ZIP file is an Office document.

## 5.2 Required input format inventory

The supported input catalogue should follow the Docling documentation:

https://docling-project.github.io/docling/usage/supported_formats/#supported-input-formats

Implement the following roadmap.

### Existing parser formats — P0

| Format | Extensions | Parser |
|---|---|---|
| PDF | `.pdf` | PDFium |
| Word | `.docx` | Existing OPC |
| Excel | `.xlsx` | Existing OPC |
| PowerPoint | `.pptx` | Existing OPC |
| Legacy Word | `.doc` | Existing OLECF |
| Legacy Excel | `.xls` | Existing XLS |
| Legacy PowerPoint | `.ppt` | Existing OLECF |
| Outlook Message | `.msg` | Existing OLECF |
| Email | `.eml` | Existing GMime |
| MIME | MIME streams | Existing GMime |
| HTML | `.html`, `.htm` | Existing Tidy |
| Markdown | `.md` | Existing Markdown parser |
| Text | `.txt` | Existing text parser |

These formats must be functional before expanding the catalogue.

### Additional formats — P1

| Format | Extensions | Suggested implementation |
|---|---|---|
| RTF | `.rtf` | Native RTF parser |
| CSV | `.csv` | Dedicated CSV parser |
| EPUB | `.epub` | ZIP + XML + HTML |
| OpenDocument Text | `.odt` | ZIP + XML |
| OpenDocument Spreadsheet | `.ods` | ZIP + XML |
| OpenDocument Presentation | `.odp` | ZIP + XML |
| XHTML | `.xhtml` | XML/HTML parser |
| MHTML | `.mht`, `.mhtml` | GMime |
| XML | `.xml` | XML parser |
| AsciiDoc | `.adoc` | Lightweight parser |
| LaTeX | `.tex` | Structural parser |
| iCalendar | `.ics` | Dedicated parser |
| WebVTT | `.vtt` | Dedicated parser |

### Additional formats — P2

Investigate:

- Image formats requiring OCR.
- Apple iWork formats.
- Additional email archive formats.
- Additional XML-based document formats.
- Specialized enterprise document formats.

Audio and video transcription should not be part of the initial release.

## 5.3 RTF implementation

The current OLECF parser contains platform-specific native RTF conversion code:

- Cocoa/AppKit on macOS.
- RichEdit on Windows.

This approach is unsuitable for a portable, self-contained parser architecture.

Implement a native RTF extraction path that does not require launching native document editors or GUI frameworks.

Reuse any existing RTF parsing code where practical.

RTF must support:

- Unicode escapes.
- Character encoding/codepage handling.
- Paragraphs.
- Basic formatting.
- Tables.
- Hyperlinks where feasible.
- Nested groups.
- Compressed RTF if required for Outlook message extraction.

## 5.4 Spreadsheet extraction

For XLS and XLSX, preserve:

- Worksheet names.
- Row and column structure.
- Cell values.
- Formula values where available.
- Sheet order.
- Merged cells where available.
- Table-like regions.

Do not flatten all spreadsheet data into one unstructured text string.

Provide a meaningful Markdown representation for tables.

JSON must preserve cell coordinates or an equivalent row/column structure.

## 5.5 Email extraction

For EML and MSG, preserve:

- Subject.
- From.
- To.
- CC.
- BCC where available.
- Date.
- Message ID.
- Body text.
- HTML body.
- Attachments metadata.
- Nested messages where available.

Email attachments must not automatically be recursively extracted unless explicitly requested.

Provide a separate option for attachment processing.

---

# 6. Output Formats

The output catalogue should follow Docling's supported output formats:

https://docling-project.github.io/docling/usage/supported_formats/

However, do not claim semantic compatibility with Docling unless the corresponding schema and semantics are actually implemented.

The project must have its own documented canonical schema.

## 6.1 P0 outputs

Implement:

1. Markdown.
2. JSON.
3. Plain text.
4. Chunk JSONL.

## 6.2 P1 outputs

Implement:

5. HTML.
6. YAML.

## 6.3 P2/P3 outputs

Investigate and implement where meaningful:

7. LaTeX.
8. DocTags.
9. WebVTT.
10. DocLang.
11. DocLang archive.
12. Split-page HTML.

Some formats are specialized representations rather than general-purpose document conversions.

For example, WebVTT is meaningful for timed transcripts, not ordinary PDFs.

Do not generate misleading or fabricated representations merely to claim support.

## 6.4 JSON exporter

JSON must be the canonical structured output.

Requirements:

- Valid UTF-8.
- Valid JSON.
- Consistent schema.
- Stable field names.
- Explicit schema version.
- Correct escaping.
- Proper handling of null and empty values.
- Stable ordering where practical.
- No parser-specific ad hoc JSON structures.

Example:

```bash
extract convert document.pdf --to json
```

## 6.5 Markdown exporter

Markdown should be optimized for LLM consumption.

Requirements:

- Preserve heading hierarchy.
- Preserve paragraphs.
- Preserve lists.
- Convert tables into Markdown tables.
- Preserve links.
- Preserve code blocks.
- Preserve meaningful document ordering.
- Avoid excessive blank lines.
- Avoid duplicated text.
- Preserve page boundaries when requested.

Example:

```bash
extract convert document.docx --to md
```

## 6.6 Plain-text exporter

Provide clean text without HTML or Markdown markup.

Preserve paragraph boundaries.

Table conversion should be deterministic and readable.

## 6.7 HTML exporter

Generate semantic HTML.

Use:

- `<h1>` through `<h6>`.
- `<p>`.
- `<ul>` and `<ol>`.
- `<table>`, `<tr>`, `<th>`, `<td>`.
- `<a>`.
- `<pre>` and `<code>`.

Do not generate unnecessary CSS or JavaScript.

## 6.8 YAML exporter

Generate a YAML representation of the canonical document model.

Do not implement a separate parsing model for YAML.

## 6.9 Multiple output formats

Support multiple `--to` arguments.

Example:

```bash
extract convert document.pdf \
    --to md \
    --to json \
    --to text \
    --to chunks
```

Each output must be generated from the same canonical document representation.

---

# 7. GGUF Tokenizer and Chunking

This is a core feature and must not be removed or replaced with character-based chunking.

The existing implementation in:

- `chunker.cpp`
- `chunker.h`

must be examined and reused.

The tokenizer must be loaded from a local GGUF file.

The purpose is to generate chunks whose token counts correspond to the tokenizer used by the downstream llama.cpp/llama.xpp pipeline.

Do not substitute:

- Character counts.
- Word counts.
- Generic whitespace tokenization.
- A different model tokenizer.
- Hugging Face remote tokenizer downloads.

## 7.1 Tokenizer loading

Example:

```bash
extract convert document.pdf \
    --to chunks \
    --chunks-tokenizer ./models/model.gguf
```

Requirements:

- Load the tokenizer vocabulary from GGUF.
- Do not load model weights unnecessarily.
- Avoid initializing inference backends when only tokenization is needed.
- Support Windows x64 and macOS arm64/x86_64.
- Provide clear errors for invalid or unsupported GGUF files.
- Release tokenizer resources correctly.
- Support reuse of an initialized tokenizer across multiple documents.

The developer must verify that the existing llama.cpp integration uses the correct vocabulary-only/model-loading path for the pinned llama.cpp version.

Do not assume old llama.cpp API names remain valid.

Pin the dependency version and test the actual APIs against its headers.

## 7.2 Chunking modes

Implement three modes.

### Fixed

Preserve the existing fixed token-window behavior.

- Tokenize document text.
- Split according to target token count.
- Apply requested overlap.
- Apply configured padding behavior.
- Handle final partial chunks.

### Hierarchical

Prefer structural boundaries.

- Document section.
- Heading.
- Paragraph.
- List item.
- Table.

Use token limits to prevent oversized chunks.

### Hybrid

Combine structural chunking with token-window fallback.

This should be the recommended mode for RAG preprocessing.

## 7.3 Chunk configuration

Support:

| Option | Description |
|---|---|
| `--chunks-tokenizer` | Local GGUF tokenizer file |
| `--chunks-max-tokens` | Maximum chunk token count |
| `--chunks-overlap` | Overlapping token count |
| `--chunks-mode` | fixed, hierarchical or hybrid |
| `--chunks-min-tokens` | Minimum final chunk size |
| `--chunks-padding` | Padding reserve |
| `--chunks-keep-short` | Keep short final chunks |
| `--chunks-include-heading` | Include heading context |
| `--chunks-include-metadata` | Include source metadata |
| `--chunks-include-token-ids` | Include token IDs where practical |

Support exact overlap token counts as the primary configuration.

The existing ratio-based configuration may remain as a backward-compatible option.

## 7.4 Chunk correctness

The implementation must guarantee:

- Token counts are measured using the requested tokenizer.
- No chunk exceeds the configured maximum.
- Overlap is correctly calculated.
- No unintended token loss occurs at boundaries.
- UTF-8 is preserved.
- Paragraph and heading boundaries are respected when using hierarchical modes.
- Empty chunks are not emitted.
- Chunk ordering is stable.

The developer must explicitly document the interaction between padding, overlap and the maximum token count.

Padding must not cause the actual text payload to exceed the maximum.

## 7.5 Chunk JSONL schema

Output one JSON object per line.

Example:

```json
{
  "schema_version": "1.0",
  "id": "sha256:...",
  "document": "document.pdf",
  "document_hash": "sha256:...",
  "format": "pdf",
  "chunk_index": 0,
  "text": "Extracted document text...",
  "token_count": 487,
  "metadata": {
    "page": 1,
    "heading": "Introduction",
    "section_path": ["Introduction"]
  },
  "source": {
    "page": 1,
    "paragraph": 2
  },
  "tokenizer": {
    "type": "gguf",
    "model": "model.gguf"
  }
}
```

The final schema should be documented and versioned.

Chunk IDs must be deterministic.

Do not use random identifiers.

The ID should be derived from a documented combination of document identity, source position and chunk content.

## 7.6 Chunk context

Provide optional heading context.

Example:

Source:

```text
Chapter 1
  Section 1.1
    Paragraph A
    Paragraph B
```

Chunk:

```text
Chapter 1 > Section 1.1

Paragraph B...
```

Allow the heading context to be included in the token budget.

Do not silently append heading text after token counting.

---

# 8. CLI Specification

The CLI should resemble Docling's command-line conventions.

Executable:

```text
extract
```

Primary command:

```text
extract convert
```

## 8.1 Basic conversion

```bash
extract convert document.pdf
```

Default output: Markdown.

```bash
extract convert document.pdf --to json
```

```bash
extract convert document.docx --to md
```

## 8.2 Multiple output formats

```bash
extract convert document.pdf \
    --to md \
    --to json \
    --to text
```

## 8.3 Directory processing

```bash
extract convert ./documents \
    --recursive \
    --to md \
    --output ./output
```

Requirements:

- Process supported files.
- Preserve relative directory structure.
- Do not overwrite input files.
- Handle duplicate filenames safely.
- Report individual failures.
- Continue processing after an individual file failure unless explicitly configured otherwise.

## 8.4 Format restrictions

```bash
extract convert ./documents \
    --from pdf \
    --from docx \
    --to json
```

Support multiple input format restrictions.

## 8.5 Explicit output

```bash
extract convert document.pdf \
    --to md \
    --output ./output/document.md
```

## 8.6 Stdin

```bash
cat document.txt | extract convert - --from txt --to md
```

## 8.7 Stdout

```bash
extract convert document.pdf --to json --output -
```

When stdout is used:

- Do not print progress messages to stdout.
- Send diagnostics to stderr.
- Do not mix multiple formats into one output stream.
- Require a single output format unless an explicit archive/container format is selected.

## 8.8 Chunking

```bash
extract convert document.pdf \
    --to chunks \
    --chunks-tokenizer ./models/embedding.gguf \
    --chunks-max-tokens 512 \
    --chunks-overlap 48 \
    --chunks-mode hybrid
```

## 8.9 Utility commands

Implement:

```bash
extract --version
extract --help
extract formats
extract info document.pdf
extract validate document.pdf
extract models
```

`formats` should display supported input and output formats.

`info` should display detected format, metadata and basic document statistics without requiring a full export.

`validate` should perform document integrity checks where supported.

`models` should report local GGUF tokenizer resources and relevant capabilities.

---

# 9. Batch Processing and Exit Codes

Batch processing is mandatory.

The application should distinguish:

- Fatal invocation errors.
- Individual document failures.
- Partial batch success.
- Complete success.

Suggested exit codes:

| Code | Meaning |
|---|---|
| 0 | All requested operations succeeded |
| 1 | General failure |
| 2 | Invalid arguments |
| 3 | Unsupported format |
| 4 | Invalid or corrupted document |
| 5 | Password required or invalid |
| 6 | Resource limit exceeded |
| 7 | Tokenizer failure |
| 8 | Output failure |
| 9 | Partial batch failure |

For batch operations, return code 9 if at least one document fails but others succeed.

Provide optional machine-readable batch summaries.

---

# 10. Error Handling

Do not expose only a generic boolean success/failure result.

Introduce structured error objects.

Example:

```json
{
  "success": false,
  "error": {
    "code": "PASSWORD_REQUIRED",
    "message": "The document requires a password.",
    "format": "pdf",
    "stage": "parse"
  }
}
```

Support error categories including:

- Unsupported format.
- Invalid document.
- Corrupted archive.
- Password required.
- Invalid password.
- Unsupported encryption.
- Parser initialization failure.
- Resource limit exceeded.
- File read failure.
- Serialization failure.
- Tokenizer initialization failure.

Warnings must be separate from fatal errors.

A parser should be able to return successful extraction together with warnings.

For batch processing, one failed file must not invalidate successful results from other files.

---

# 11. Resource Management and Security

All document inputs must be treated as untrusted.

Implement configurable limits.

Suggested options:

```bash
--max-file-size 500MB
--max-memory 2GB
--max-pages 10000
--max-archive-depth 10
--timeout 120
```

These are configurable defaults, not necessarily hardcoded limits.

Requirements:

## 11.1 Archive safety

- Reject path traversal.
- Reject malformed ZIP archives.
- Limit archive nesting.
- Limit decompressed size.
- Prevent decompression bombs.
- Validate entry sizes.
- Do not extract arbitrary paths to the filesystem.

## 11.2 XML safety

- Disable external entity resolution.
- Disable unnecessary network access.
- Limit XML nesting.
- Limit entity expansion.
- Handle malformed XML safely.

## 11.3 Binary parser safety

- Validate all offsets.
- Validate lengths.
- Check integer overflow.
- Avoid unchecked memory allocations.
- Handle truncated files.
- Handle corrupted streams.

## 11.4 PDFium lifecycle

PDFium must be initialized and shut down correctly.

Use a controlled lifecycle:

1. Initialize once.
2. Open individual documents.
3. Close individual document handles.
4. Shut down after all documents have been processed.

Do not assume PDFium is safe for unrestricted concurrent calls.

Initially, implement sequential processing.

Only introduce parallel parsing after individual parsers have been verified as thread-safe.

## 11.5 Resource cleanup

Every parser must clean up:

- File handles.
- Memory buffers.
- Parser contexts.
- Temporary files.
- Archive handles.
- PDFium handles.
- GGUF tokenizer resources.

No parser may leak resources when returning an error.

---

# 12. Dependencies and Static Linking

Use CMake.

The objective is to produce self-contained executables without requiring users to install third-party runtime libraries.

All third-party dependencies should be statically linked where technically and legally possible.

Operating-system-provided APIs and frameworks may be used where necessary.

## 12.1 Existing dependencies

Audit and retain existing dependencies where practical:

- PDFium.
- libopc.
- libolecf.
- GMime.
- GLib.
- Tidy.
- libxlsreader.
- cmark-gfm.
- llama.cpp.
- ggml.
- JSONCPP, if still needed during transition.

## 12.2 Proposed additions

Evaluate:

| Library | Purpose | License target |
|---|---|---|
| yyjson | JSON serialization | MIT |
| libxml2 | XML parsing | MIT-style |
| libarchive | Archive processing | BSD-style |
| simdutf | Unicode conversion | Apache-2.0/MIT |

Do not add libraries merely because they are available.

Prefer existing functionality when it is reliable and appropriate.

## 12.3 Dependency audit

The developer must produce:

- Complete dependency inventory.
- Exact dependency versions.
- License inventory.
- Static-linking verification.
- Architecture verification.
- Build configuration documentation.
- Third-party notices.
- SBOM.

Pay particular attention to LGPL dependencies.

Static linking and redistribution obligations must be reviewed before release.

Do not assume that an MIT-licensed main project automatically permits unrestricted static redistribution of all dependencies.

## 12.4 No dynamic third-party dependencies

The release executables must not require:

- External DLLs.
- External dylibs.
- Python.
- Java.
- Node.js.
- LibreOffice.
- External document converters.
- Internet access.

Verify actual binary dependencies rather than assuming that the build configuration guarantees static linking.

---

# 13. Build System

Use CMake as the single build system.

Suggested structure:

```text
extract/
    CMakeLists.txt

    cli/
        main.c
        arguments.c
        commands.c
        convert.c
        batch.c
        diagnostics.c

    include/
        extract.h
        document.h
        parser.h
        chunker.h
        error.h

    core/
        document.cpp
        document_builder.cpp
        registry.cpp
        dispatcher.cpp
        normalization.cpp

    parsers/
        pdf/
        opc/
        olecf/
        xls/
        mime/
        html/
        markdown/
        text/
        rtf/
        csv/
        epub/
        odf/

    exporters/
        json.c
        markdown.c
        text.c
        html.c
        yaml.c
        chunks.c

    chunker/
        gguf_tokenizer.cpp
        fixed.cpp
        hierarchical.cpp
        hybrid.cpp

    third_party/

    tests/
        fixtures/
        golden/
        malformed/
        chunking/
        integration/
```

## 13.1 Windows

Target:

```text
Windows x64
```

Compiler:

```text
MSVC
```

Use the static C/C++ runtime for Release builds where compatible.

Verify that third-party dependencies do not introduce unexpected dynamic runtime requirements.

Output:

```text
extract.exe
```

## 13.2 macOS

Target architectures:

```text
arm64
x86_64
```

Build both architectures independently and combine them into a Universal executable.

Output:

```text
extract
```

Use the appropriate system frameworks only when required.

Do not require Homebrew installations on the user's machine.

## 13.3 Reproducibility

Pin all third-party dependencies.

Avoid floating Git branches and unpinned dependency downloads.

Provide reproducible build scripts.

The build should not require network access once dependencies have been acquired.

---

# 14. Testing

Testing must cover parsing accuracy, document structure, output consistency, tokenizer behavior and cross-platform operation.

## 14.1 Regression corpus

Create fixtures covering:

- Simple PDF.
- Multi-page PDF.
- PDF with tables.
- PDF with images.
- DOCX with headings.
- DOCX with nested lists.
- XLSX with multiple worksheets.
- XLSX with formulas.
- PPTX with multiple slides.
- Legacy DOC.
- Legacy XLS.
- Legacy PPT.
- MSG with attachments.
- EML with HTML body.
- HTML with nested elements.
- Markdown with tables and code blocks.
- Japanese text.
- Mixed Japanese and English.
- Non-UTF-8 text.
- Corrupted documents.
- Password-protected documents.
- Large documents.

## 14.2 Golden tests

For each fixture:

1. Parse the input.
2. Generate canonical JSON.
3. Compare against expected JSON.
4. Generate Markdown.
5. Compare against expected Markdown.
6. Generate text.
7. Verify expected content.

Do not compare only whether the process exits successfully.

## 14.3 Chunking tests

Use real GGUF tokenizer files.

Test:

- Exact token counts.
- Maximum chunk size.
- Overlap.
- Boundary behavior.
- Final chunk handling.
- Empty input.
- Unicode.
- Japanese text.
- Different tokenizers.
- Deterministic results.
- Tokenizer initialization failures.

## 14.4 Cross-platform tests

Run the same fixture corpus on:

- Windows x64.
- macOS arm64.
- macOS x86_64.

The outputs should be semantically equivalent.

Where byte-for-byte output is expected, ensure deterministic serialization.

## 14.5 Sanitizers and fuzzing

Use supported development configurations for:

- AddressSanitizer.
- UndefinedBehaviorSanitizer.
- Fuzz testing.

Prioritize:

- ZIP parsing.
- XML parsing.
- OLECF.
- MIME.
- RTF.
- PDF.

---

# 15. Performance

The application should be efficient for large-scale preprocessing.

Requirements:

- Avoid loading entire files into memory when streaming is practical.
- Avoid unnecessary document copies.
- Reuse tokenizer instances across files.
- Reuse parser initialization where safe.
- Avoid loading inference model weights.
- Avoid unnecessary temporary files.
- Provide progress reporting for batch operations.
- Support sequential processing reliably.

Parallel processing is a later optimization.

Correctness and resource safety take precedence over concurrency.

---

# 16. Logging and Diagnostics

Normal output must be suitable for shell pipelines.

Use stderr for:

- Progress.
- Warnings.
- Errors.
- Diagnostic information.

Support:

```bash
--quiet
--verbose
--debug
--log-level error
--log-level warning
--log-level info
--log-level debug
```

Provide optional JSON diagnostic output.

Do not contaminate Markdown, JSON or JSONL written to stdout with log messages.

---

# 17. Implementation Milestones

Development must proceed in the following order.

## Milestone 1 — Parser decoupling

Deliver:

- Full source assessment.
- Dependency inventory.
- Removal of 4D API dependencies from parser interfaces.
- Canonical document representation.
- C public API.
- Parser registry.
- Successful compilation of existing parsers.

Acceptance criteria:

- Existing formats still parse.
- Parser code does not reference 4D objects.
- No C++ exception crosses the C API.
- Memory ownership is documented.
- Existing plugin functionality can be adapted to the new core.

## Milestone 2 — Initial CLI

Deliver:

- C CLI frontend.
- CMake build.
- `convert` command.
- File input.
- Directory input.
- Format detection.
- Markdown exporter.
- JSON exporter.
- Plain-text exporter.
- Batch processing.
- Error reporting.

Acceptance criteria:

```bash
extract convert document.pdf
extract convert document.docx --to json
extract convert ./documents --recursive --to md
```

All existing parser formats must work.

## Milestone 3 — GGUF chunking

Deliver:

- Existing GGUF tokenizer integration.
- Fixed token chunking.
- Overlap.
- Hierarchical chunking.
- Hybrid chunking.
- JSONL exporter.
- Chunk metadata.

Acceptance criteria:

- Correct tokenizer.
- Exact token counting.
- Maximum token limit enforced.
- Correct overlap.
- Stable IDs.
- Japanese text tests pass.

## Milestone 4 — Additional formats and exporters

Deliver:

- RTF.
- CSV.
- EPUB.
- ODT.
- ODS.
- ODP.
- XHTML.
- MHTML.
- HTML exporter.
- YAML exporter.

Acceptance criteria:

- Each newly supported format has fixtures.
- No external conversion application is required.
- Document structure is preserved as far as the parser permits.

## Milestone 5 — Release engineering

Deliver:

- Windows x64 executable.
- macOS Universal executable.
- Static dependency verification.
- License inventory.
- SBOM.
- Regression test results.
- Build documentation.
- User documentation.

Acceptance criteria:

A clean Windows x64 machine and clean supported macOS environments can execute the release binaries without installing third-party runtime dependencies.

---

# 18. Deliverables

The developer must provide:

1. Complete source code.
2. CMake build configuration.
3. Windows x64 release executable.
4. macOS Universal release executable.
5. Public C API headers.
6. Canonical document schema documentation.
7. CLI reference documentation.
8. Supported input format list.
9. Supported output format list.
10. GGUF tokenizer and chunking documentation.
11. Dependency and license inventory.
12. SBOM.
13. Regression test corpus.
14. Automated test results.
15. Build instructions.
16. Release packaging scripts.

Do not deliver only a proof of concept.

The project must have a usable, documented CLI.

---

# 19. Explicit Non-Goals

The initial project is not intended to implement:

- Full Docling internal compatibility.
- AI-based document layout recognition.
- OCR model inference.
- Image understanding.
- Automatic document summarization.
- Embedding generation.
- Vector database integration.
- LLM inference.
- Remote document conversion.
- Cloud processing.
- GUI.

These can be considered separately.

The application is a document extraction, normalization and chunking utility.

It should prepare reliable input for downstream LLM and vector database systems.

---

# 20. Final Architectural Principles

The following principles must guide all implementation decisions.

**1. Reuse before replacement.**

The existing parser code represents substantial development effort. Preserve it unless there is a demonstrated technical reason to replace a particular implementation.

**2. Separate parsing from serialization.**

Parsers populate the canonical document model. Exporters serialize that model.

**3. Separate document extraction from tokenization.**

Ordinary conversion must work without a GGUF file.

GGUF tokenization is an optional subsequent processing stage.

**4. Token counts must be real token counts.**

Never substitute character counts or approximate token estimates.

**5. Structure matters.**

Do not reduce every document to an undifferentiated string. Preserve headings, paragraphs, tables, lists, pages and provenance where available.

**6. C frontend, reusable core.**

The CLI and public interface must be C. Existing C++ parsers can remain C++.

**7. No unnecessary runtime dependencies.**

The release should be self-contained and offline.

**8. Do not fabricate compatibility.**

A supported extension does not imply full semantic extraction. Document actual capabilities and limitations.

**9. Deterministic processing.**

The same document, parser version, options and tokenizer should produce reproducible output.

**10. Retrieval-oriented output is a first-class feature.**

The project should produce clean Markdown, structured JSON and useful token-limited chunks, not merely extract raw text.

---

# Final Instruction to Developer

Implement the project in milestones, beginning with parser decoupling and the canonical document representation.

Do not start by adding new input formats or building the CLI around the current 4D-specific parser interfaces.

First make the existing parsing functionality independently usable through a clean C API.

Then implement the CLI and exporters.

Finally integrate the GGUF tokenizer and chunking subsystem.

The priority is a reliable, maintainable, statically distributable document processing engine that preserves the strengths of `4d-plugin-extract` while providing a modern command-line workflow comparable to Docling.

Any proposed deviation from the architecture or mandatory requirements must be documented with its technical justification before implementation.