### 1. Code & Domain Study (`4d-plugin-extract` vs. Docling)

`miyako/4d-plugin-extract` (internally structured around **Universal Document Parser**, with `4DPlugin-Universal-Document-Parser.cpp`, an Xcode project `Universal Document Parser.xcodeproj`, and a Visual Studio solution `Universal Document Parser.sln`) wraps multi-format document extraction behind a 4D plugin entry point.

* **What `4d-plugin-extract` optimizes for:** Turning diverse binary/markup files into extracted text and lightweight metadata for downstream search or vector indexing inside 4D environments, using native C/C++ or platform parser libraries behind a plugin bridge (`4DPlugin-Universal-Document-Parser.cpp`).
* **What Docling provides:** A unified document model (`DoclingDocument`) that preserves layout, reading order, tables, and provenance, and exports to formats including `md`, `json`, `yaml`, `html`, `html_split_page`, `text`, `doctags`, `vtt`, `doclang`, `dclx`, `chunks` (JSONL), and `latex` via a CLI supporting `--from` and `--to`.
* **Where your requirements diverge:**
* **Runtime & linkage:** Moving from a dynamic 4D host plugin to a standalone, statically linked C CLI with zero external runtime dependencies.
* **Chunking:** Token-aware overlap chunking driven directly by a `.gguf` model's embedded vocabulary/tokenizer rather than character counts or external Python tokenizers, targeting a `llama.cpp` ingestion pipeline.
* **Output fidelity:** Replacing crude JSON output with structured, valid JSON/JSONL and Docling-compatible output formats.



> **Repo inspection note:** Because full source files of `4d-plugin-extract` aren't expanded in search snippets beyond the project layout (`4DPlugin-Universal-Document-Parser.cpp`, `.xcodeproj`, `.sln`, `constants.xlf`), treat the parser internals below as architectural findings to verify directly against your local clone of the repo.

---

### 2. Technology Research for a Static C + GGUF Pipeline

* **GGUF Tokenization (`llama.cpp` / `ggml`):**
* A `.gguf` file stores model metadata and tokenizer vocabulary directly in its header/KV section. Using `llama.cpp`'s C/C++ headers (`llama.h` / `common` tokenizer helpers) lets you load only what is needed to tokenize extracted text using the exact BPE/SentencePiece/SPM rules of the target `.gguf` model.
* *Trade-off:* Pure ISO C (`-std=c11`) vs. C++ (`llama.cpp` is C++). Keep the CLI entry point (`main.c`), argument parser, and JSON/format writers in clean C, and isolate `llama.cpp` + parser bindings behind an `extern "C"` boundary (`docparse.h`).


* **JSON & JSONL Serialization in C:**
* Hand-rolled `snprintf` JSON strings easily break on unescaped control characters, quotes, or invalid UTF-8 from messy documents.
* **yyjson** or **cJSON** (vendored as single-file/amalgamated C sources) provides strict RFC 8259 escaping, predictable memory arenas, and fast streaming JSONL output for `--to chunks`.


* **Static Linking & Zero-Dependency Distribution:**
* **Linux:** `musl` (`x86_64-linux-musl` / `aarch64-linux-musl`) produces clean static binaries (`-static`), avoiding `glibc` symbol mismatches.
* **macOS:** Apple's linker discourages fully static binaries against `libSystem.B.dylib`, so "static link, no external dependencies" on macOS practically means **statically archiving all third-party/parser libraries (`*.a`) into one self-contained binary** with zero Homebrew/dylib runtime dependencies.
* **Windows:** MSVC `/MT` (static CRT) or MinGW-w64 `-static` bundles runtime libraries into the `.exe`.



---

### 3. Flaws & Risks in the Current Approach

1. **4D Plugin Coupling:** Code inside `4DPlugin-Universal-Document-Parser.cpp` typically expects 4D plugin callbacks, string/BLOB marshaling types, or 4D build macros. Compiling it directly into a standalone CLI without separating the core parser will fail or pull in unwanted host assumptions.
2. **Crude JSON Serialization:** Ad-hoc string concatenation in legacy extraction tools often produces malformed JSON when documents contain raw newlines, tabs, backslashes, or non-UTF-8 bytes, or lacks schema consistency across document types.
3. **Loss of Structure Before Chunking:** If the underlying parser flattens everything into a single unsegmented string too early, overlap chunking cuts blindly across headings, paragraphs, and tables—hurting retrieval quality in vector databases.
4. **Heavy or Transitive Dependencies in Static Builds:** Document parsers for PDF, Office formats, or archives often pull in zlib, iconv, libxml2, ICU, or C++ runtimes. Static linking requires auditing every transitive dependency and its license (e.g., LGPL/GPL vs. MIT/Apache/BSD) before shipping a static binary.
5. **Tokenizer Mismatch:** Chunking by characters or words (`len(text) // 4`) drifts from actual `.gguf` token counts—especially for CJK, code, or special tokens—causing silent context overflows or under-utilized context windows in `llama.cpp`.

---

### 4. Suggested Improvements

* **Decouple Core Extraction from 4D:** Extract a standalone C/C++ library layer (`libdocparse`) that takes a file path or memory buffer and returns a structured document tree (sections, blocks/paragraphs, tables, metadata, page/source info). Keep 4D plugin glue as a thin adapter if you still maintain the 4D plugin.
* **Adopt a Unified Internal Document IR:** Parse every input format into one common in-memory representation first. Every Docling-style exporter (`md`, `json`, `text`, `doctags`, `html`, `chunks`, etc.) reads from this same IR instead of inventing per-format hacks.
* **Implement Token-Exact Sliding-Window Overlap Chunking:**
* Tokenize block/section text with the `.gguf` tokenizer.
* Pack tokens up to `max_tokens` (respecting structural boundaries when possible), then step forward by `max_tokens - overlap_tokens` so adjacent chunks share exact token overlap.
* Emit each chunk as a JSONL record with `chunk_id`, `text`, `token_count`, `token_start`, `token_end`, and source metadata (`source`, `page`/`section`).


* **Mirror Docling's CLI Ergonomics:** Support familiar flags so scripts and muscle memory transfer easily:
* Input/output selection: `--from <fmt>` (repeatable), `--to <md|json|text|doctags|html|chunks>` (repeatable), `-o, --output <dir|file>`
* GGUF & chunking: `--gguf <path.gguf>`, `--chunks-max-tokens <N>`, `--chunks-overlap <M>`
* Formatting & diagnostics: `--pretty`, `--quiet`, `--version`, `--help`



---

### 5. Design Sketch

```text
docling-c/
├── Makefile / CMakeLists.txt
├── include/
│   ├── docparse.h          # extern "C" core parser & document IR API
│   ├── gguf_chunker.h      # GGUF tokenizer & token-overlap chunker API
│   └── exporters.h         # md, json, text, doctags, html, chunks writers
├── src/
│   ├── main.c              # CLI flag parser, input walker, pipeline driver
│   ├── ir.c                # Unified document node/block/table structures
│   ├── parser_bridge.cpp   # Adapted parser logic from 4d-plugin-extract
│   ├── gguf_chunker.cpp    # GGUF vocab load + tokenize + overlap windowing
│   ├── export_json.c       # Clean JSON & JSONL (chunks) via yyjson/cJSON
│   └── export_formats.c    # md, text, doctags, html formatters
└── third_party/            # Vendored static libs (.a / single-header C)

```

#### Core Execution Flow

1. **Parse CLI flags** (`--from`, `--to`, `--gguf`, `--chunks-max-tokens`, `--chunks-overlap`, input paths).
2. **Load `.gguf` tokenizer** once at startup if `chunks` output or token-aware chunking is requested.
3. **For each input file:**
* Detect/validate format (`--from` or extension/magic bytes) and build the **Document IR**.
* Run requested **exporters** (`md`, `json`, `text`, `doctags`, `html`, `latex`/`yaml` as implemented) and write outputs deterministically.
* If `chunks` is requested, run **token-overlap chunking** over the IR and write one JSON object per line (`.jsonl`).