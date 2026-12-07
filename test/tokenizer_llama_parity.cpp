#include "extract/tokenizer.h"

#include <llama.h>

#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static bool compare_case(const llama_vocab *vocab, const ux_tok *tokenizer,
                         const std::string &text, bool add_special)
{
    std::vector<llama_token> expected(4096);
    int32_t expected_n = llama_tokenize(vocab, text.data(),
                                       static_cast<int32_t>(text.size()),
                                       expected.data(),
                                       static_cast<int32_t>(expected.size()),
                                       add_special, true);
    if (expected_n < 0) {
        expected.resize(static_cast<size_t>(-expected_n));
        expected_n = llama_tokenize(vocab, text.data(),
                                    static_cast<int32_t>(text.size()),
                                    expected.data(),
                                    static_cast<int32_t>(expected.size()),
                                    add_special, true);
    }
    if (expected_n < 0) return false;
    expected.resize(static_cast<size_t>(expected_n));

    std::vector<int32_t> actual(expected.size() + 8);
    size_t actual_n = 0;
    if (ux_tok_encode(tokenizer, text.data(), text.size(), add_special, actual.data(),
                      actual.size(), &actual_n, nullptr) != UX_OK ||
        actual_n != expected.size()) return false;
    for (size_t i = 0; i < actual_n; ++i) {
        if (actual[i] != expected[i]) return false;
    }

    std::vector<char> expected_text(65536);
    int32_t expected_text_n = llama_detokenize(
        vocab, expected.data(), static_cast<int32_t>(expected.size()),
        expected_text.data(), static_cast<int32_t>(expected_text.size()),
        false, true);
    if (expected_text_n < 0) {
        expected_text.resize(static_cast<size_t>(-expected_text_n));
        expected_text_n = llama_detokenize(
            vocab, expected.data(), static_cast<int32_t>(expected.size()),
            expected_text.data(), static_cast<int32_t>(expected_text.size()),
            false, true);
    }
    if (expected_text_n < 0) return false;

    char *actual_text = nullptr;
    size_t actual_text_n = 0;
    if (ux_tok_decode(tokenizer, actual.data(), actual_n, &actual_text,
                      &actual_text_n) != UX_OK) return false;
    bool same = actual_text_n == static_cast<size_t>(expected_text_n) &&
                std::memcmp(actual_text, expected_text.data(), actual_text_n) == 0;
    std::free(actual_text);
    return same;
}

static bool compare_case(const llama_vocab *vocab, const ux_tok *tokenizer,
                         const std::string &text)
{
    for (int add_special = 0; add_special <= 1; ++add_special) {
        if (!compare_case(vocab, tokenizer, text, add_special != 0)) return false;
    }
    return true;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    llama_log_set([](enum ggml_log_level level, const char *text, void *) {
        if (level >= GGML_LOG_LEVEL_WARN && text) std::fputs(text, stderr);
    }, nullptr);
    llama_model_params params = llama_model_default_params();
    params.vocab_only = true;
    params.n_gpu_layers = 0;
    llama_model *model = llama_model_load_from_file(argv[1], params);
    if (!model) {
        std::fprintf(stderr, "llama.cpp could not load test vocabulary\n");
        return 1;
    }
    const llama_vocab *vocab = llama_model_get_vocab(model);
    ux_tok *tokenizer = nullptr;
    ux_err err = {};
    if (ux_tok_open(argv[1], &tokenizer, &err) != UX_OK) {
        std::fprintf(stderr, "extract tokenizer open failed: %s\n", err.detail);
        llama_model_free(model);
        return 1;
    }

    std::vector<std::string> cases = {
        "",
        "日本語の文章。",
        "简体中文，标点。",
        "한국어 테스트.",
        "مرحبا بالعالم",
        "🙂👩‍💻",
        "e\xCC\x81 combining marks",
        "Punctuation... -- !!",
        "  whitespace\tand\nnewlines ",
        "const int x = 1; // code",
        "# Markdown **bold** and `code`",
        "12345678901234567890",
        "https://example.com/a?b=c&d=e",
        "<|endoftext|> special-token spelling",
        std::string(12000, 'a')
    };
    const std::string variations[] = {
        "ASCII text",
        "日本語",
        "中文🙂",
        "e\xCC\x81",
        "punctuation,;:!?",
        "  white\tspace\n",
        "def f(x): return x",
        "https://example.com/path?q=1",
        "<|special_token|>"
    };
    for (int i = 0; i < 90; ++i) {
        cases.push_back(variations[i % 9] + " " + std::to_string(i));
    }
    bool ok = true;
    for (const std::string &text : cases) {
        if (!compare_case(vocab, tokenizer, text)) {
            std::fprintf(stderr, "llama.cpp parity failed for a test case\n");
            ok = false;
            break;
        }
    }
    ux_tok_close(tokenizer);
    llama_model_free(model);
    if (ok) std::puts("llama.cpp tokenization and detokenization parity passed");
    return ok ? 0 : 1;
}
