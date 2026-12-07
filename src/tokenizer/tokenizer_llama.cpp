#include "llama_abi.h"

#include "extract/tokenizer.h"
#include <llama.h>

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <vector>

namespace {

struct llama_tokenizer {
    llama_model *model;
    const llama_vocab *vocab;
    std::string model_name;
    std::string pre;
};

std::once_flag logger_once;

void llama_log_filtered(enum ggml_log_level level, const char *text, void *)
{
    if (level >= GGML_LOG_LEVEL_WARN && text) std::fputs(text, stderr);
}

void set_message(char *out, size_t cap, const char *text)
{
    if (out && cap) std::snprintf(out, cap, "%s", text);
}

bool metadata_string(const llama_model *model, const char *key, std::string &value)
{
    char buffer[256] = {};
    int32_t n = llama_model_meta_val_str(model, key, buffer, sizeof buffer);
    if (n < 0 || static_cast<size_t>(n) >= sizeof buffer) return false;
    value.assign(buffer, static_cast<size_t>(n));
    return true;
}

bool supported_tokenizer(const std::string &model, const std::string &pre,
                         enum llama_vocab_type type)
{
    if (type == LLAMA_VOCAB_TYPE_BPE) {
        return model == "gpt2" &&
               (pre == "gpt-2" || pre == "llama-bpe" || pre == "llama3");
    }
    if (type == LLAMA_VOCAB_TYPE_SPM) {
        return model == "llama" &&
               (pre == "llama-spm" || pre == "llama" || pre == "spm");
    }
    if (type == LLAMA_VOCAB_TYPE_UGM) {
        return model == "t5" && pre == "t5";
    }
    return false;
}

} // namespace

extern "C" int ux_llama_open(const char *path, void **backend,
                             char *message, size_t message_cap)
{
    if (backend) *backend = nullptr;
    if (!path || !backend) {
        set_message(message, message_cap, "tokenizer path is missing");
        return UX_E_TOKENIZER;
    }
    try {
        std::call_once(logger_once, [] { llama_log_set(llama_log_filtered, nullptr); });
        std::unique_ptr<llama_tokenizer> t(new llama_tokenizer{});
        llama_model_params params = llama_model_default_params();
        params.vocab_only = true;
        params.n_gpu_layers = 0;
        // Vocabulary-only loading needs no compute backend or accelerator plugins.
        t->model = llama_model_load_from_file(path, params);
        if (!t->model) {
            set_message(message, message_cap, "llama.cpp could not load the GGUF vocabulary");
            return UX_E_TOKENIZER;
        }
        t->vocab = llama_model_get_vocab(t->model);
        if (!t->vocab ||
            !metadata_string(t->model, "tokenizer.ggml.model", t->model_name) ||
            !metadata_string(t->model, "tokenizer.ggml.pre", t->pre) ||
            !supported_tokenizer(t->model_name, t->pre, llama_vocab_type(t->vocab))) {
            set_message(message, message_cap,
                        "unsupported or incomplete GGUF tokenizer family/pre-tokenizer");
            llama_model_free(t->model);
            return UX_E_TOKENIZER;
        }
        *backend = t.release();
        return UX_OK;
    } catch (const std::bad_alloc &) {
        set_message(message, message_cap, "cannot allocate llama.cpp tokenizer state");
        return UX_E_NOMEM;
    } catch (const std::system_error &) {
        set_message(message, message_cap, "cannot initialize llama.cpp tokenizer state");
        return UX_E_INTERNAL;
    }
}

extern "C" void ux_llama_close(void *backend)
{
    llama_tokenizer *t = static_cast<llama_tokenizer *>(backend);
    if (!t) return;
    llama_model_free(t->model);
    delete t;
}

extern "C" int ux_llama_encode(void *backend, const char *text, size_t len,
                               int add_special, int32_t *ids, size_t cap,
                               size_t *n_ids, char *message, size_t message_cap)
{
    llama_tokenizer *t = static_cast<llama_tokenizer *>(backend);
    if (n_ids) *n_ids = 0;
    if (!t || !ids || !n_ids || (!text && len) ||
        len > INT32_MAX || cap > INT32_MAX) {
        set_message(message, message_cap, "invalid or oversized tokenizer input");
        return UX_E_CAP;
    }
    int32_t n = llama_tokenize(t->vocab, text ? text : "", static_cast<int32_t>(len),
                               reinterpret_cast<llama_token *>(ids),
                               static_cast<int32_t>(cap), add_special != 0, true);
    if (n < 0) {
        set_message(message, message_cap, "token output buffer is too small");
        return UX_E_CAP;
    }
    *n_ids = static_cast<size_t>(n);
    return UX_OK;
}

extern "C" int ux_llama_decode(void *backend, const int32_t *ids, size_t n_ids,
                               char **text, size_t *len, char *message,
                               size_t message_cap)
{
    llama_tokenizer *t = static_cast<llama_tokenizer *>(backend);
    if (!text || !len) {
        set_message(message, message_cap, "invalid tokenizer decode output");
        return UX_E_TOKENIZER;
    }
    *text = nullptr;
    *len = 0;
    if (!t || (!ids && n_ids) || n_ids > INT32_MAX ||
        n_ids > (static_cast<size_t>(INT32_MAX) - 32) / 16) {
        set_message(message, message_cap, "invalid or oversized token sequence");
        return UX_E_CAP;
    }
    try {
        std::vector<char> buffer(std::max<size_t>(32, n_ids * 16 + 32));
        int32_t n = llama_detokenize(t->vocab,
                                     reinterpret_cast<const llama_token *>(ids),
                                     static_cast<int32_t>(n_ids), buffer.data(),
                                     static_cast<int32_t>(buffer.size()), false, true);
        if (n < 0) {
            if (n == INT32_MIN) {
                set_message(message, message_cap, "decoded text exceeds supported size");
                return UX_E_CAP;
            }
            buffer.resize(static_cast<size_t>(-n));
            n = llama_detokenize(t->vocab,
                                 reinterpret_cast<const llama_token *>(ids),
                                 static_cast<int32_t>(n_ids), buffer.data(),
                                 static_cast<int32_t>(buffer.size()), false, true);
        }
        if (n < 0) {
            set_message(message, message_cap, "llama.cpp could not decode token sequence");
            return UX_E_TOKENIZER;
        }
        char *result = static_cast<char *>(std::malloc(static_cast<size_t>(n) + 1));
        if (!result) {
            set_message(message, message_cap, "cannot allocate decoded text");
            return UX_E_NOMEM;
        }
        if (n) std::memcpy(result, buffer.data(), static_cast<size_t>(n));
        result[n] = 0;
        *text = result;
        *len = static_cast<size_t>(n);
        return UX_OK;
    } catch (const std::bad_alloc &) {
        set_message(message, message_cap, "cannot allocate decoded text");
        return UX_E_NOMEM;
    }
}

extern "C" uint32_t ux_llama_pad_id(const void *backend)
{
    const llama_tokenizer *t = static_cast<const llama_tokenizer *>(backend);
    if (!t) return UX_TOK_NO_ID;
    llama_token id = llama_vocab_pad(t->vocab);
    return id < 0 ? UX_TOK_NO_ID : static_cast<uint32_t>(id);
}

extern "C" const char *ux_llama_model(const void *backend)
{
    const llama_tokenizer *t = static_cast<const llama_tokenizer *>(backend);
    return t ? t->model_name.c_str() : nullptr;
}

extern "C" const char *ux_llama_pre(const void *backend)
{
    const llama_tokenizer *t = static_cast<const llama_tokenizer *>(backend);
    return t ? t->pre.c_str() : nullptr;
}
