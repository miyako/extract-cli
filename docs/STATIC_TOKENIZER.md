# Static llama.cpp tokenizer backend

`-DEXTRACT_USE_LLAMA_CPP=ON` fetches and builds the tokenizer backend from
[`ggml-org/llama.cpp`](https://github.com/ggml-org/llama.cpp) at the immutable
revision `1579b02545274244eb159d204218d8dfab37baf0` (llama.cpp 1.1.1,
2026-12-04). The upstream source is MIT-licensed; its `LICENSE` file is
included in the fetched source tree. No prebuilt archives or copied
third-party source files are used. The pinned source contains both llama.cpp
and ggml, so the build does not separately fetch or version a ggml dependency.

CMake builds static libraries (`BUILD_SHARED_LIBS=OFF`) with the CPU backend
only. Metal, Accelerate, BLAS, OpenMP, CUDA, HIP, Vulkan, WebGPU, RPC and
dynamic backend loading are disabled. Upstream tests, tools, examples, server,
common utilities and network-dependent features are also disabled. The
`llama` unity build is disabled so the linker can omit unrelated inference
translation units when possible. The CLI's ordinary build remains C-only and
does not fetch llama.cpp.

The `ci.yml` and release `build.yml` workflows build this dependency on each
target rather than downloading a prebuilt archive:

- Linux/musl: statically linked executable with no ELF dynamic section.
- Windows: static llama.cpp/ggml archives and `/MT`; Windows system DLLs are
  allowed, but llama.cpp, ggml and dynamic MSVC CRT imports are rejected.
- macOS: universal `arm64` + `x86_64` executable with static llama.cpp/ggml
  archives. Apple's system libraries, including `libSystem` and `libc++`,
  remain dynamically linked as required by macOS.

`scripts/check_static_linkage.py` checks the resulting executable on every
workflow target. It rejects dynamic llama.cpp/ggml dependencies everywhere,
and the Linux/musl release job additionally requires a fully static ELF.
