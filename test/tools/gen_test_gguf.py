#!/usr/bin/env python3
"""Write a tiny, deterministic ASCII GPT-2 BPE vocabulary for CLI tests."""
import struct
import sys


def u32(value):
    return struct.pack("<I", value)


def u64(value):
    return struct.pack("<Q", value)


def string(value):
    data = value.encode("utf-8")
    return u64(len(data)) + data


def kv_string(key, value):
    return string(key) + u32(8) + string(value)


def kv_strings(key, values):
    return string(key) + u32(9) + u32(8) + u64(len(values)) + b"".join(string(v) for v in values)

def kv_u32(key, value):
    return string(key) + u32(4) + u32(value)

def kv_i32s(key, values):
    return string(key) + u32(9) + u32(5) + u64(len(values)) + b"".join(u32(v) for v in values)

def kv_f32s(key, values):
    return string(key) + u32(9) + u32(6) + u64(len(values)) + b"".join(struct.pack("<f", v) for v in values)

def kv_bool(key, value):
    return string(key) + u32(7) + bytes([value])


def main(path, model="gpt2", pre="gpt2", family=None):
    if family in ("spm", "ugm"):
        tokens = ["<unk>", "<s>", "</s>", "▁", "H", "e", "l", "o",
                  "▁hello", "<|endoftext|>"]
        token_types = [2, 3, 3, 1, 1, 1, 1, 1, 1, 3]
        if family == "spm":
            tokens.extend(f"<0x{i:02X}>" for i in range(256))
            token_types.extend([6] * 256)
            model = model if model in ("llama", "llama-spm") else "llama"
            pre = "llama-spm"
        else:
            model, pre = "t5", "t5"
        metadata = [
            kv_string("general.architecture", "llama"),
            kv_string("tokenizer.ggml.model", model),
            kv_string("tokenizer.ggml.pre", pre),
            kv_strings("tokenizer.ggml.tokens", tokens),
            kv_f32s("tokenizer.ggml.scores", [0.0] * len(tokens)),
            kv_i32s("tokenizer.ggml.token_type", token_types),
            kv_u32("tokenizer.ggml.unknown_token_id", 0),
            kv_u32("tokenizer.ggml.bos_token_id", 1),
            kv_u32("tokenizer.ggml.eos_token_id", 2),
            kv_bool("tokenizer.ggml.add_bos_token", 0),
        ]
    else:
        tokens = list("Helo wrd.")
        tokens.append("\u0120")
        tokens.extend(["He", "Hel", "Hell", "Hello", "\u0120w", "\u0120wo", "\u0120wor", "\u0120worl", "\u0120world"])
        tokens.extend(["<pad>", "<|endoftext|>", "<|beginoftext|>"])
        token_types = [1] * len(tokens)
        token_types[-3] = 5
        token_types[-2] = 3
        token_types[-1] = 3
        tokens.append("\u010a")
        token_types.append(1)
        merges = ["H e", "He l", "Hel l", "Hell o", "\u0120 w", "\u0120w o", "\u0120wo r",
                  "\u0120wor l", "\u0120worl d"]
        metadata = [
            kv_string("general.architecture", "llama"),
            kv_string("tokenizer.ggml.model", model),
            kv_string("tokenizer.ggml.pre", pre),
            kv_strings("tokenizer.ggml.tokens", tokens),
            kv_strings("tokenizer.ggml.merges", merges),
            kv_i32s("tokenizer.ggml.token_type", token_types),
            kv_u32("tokenizer.ggml.pad_token_id", tokens.index("<pad>")),
            kv_u32("tokenizer.ggml.eos_token_id", tokens.index("<|endoftext|>")),
            kv_u32("tokenizer.ggml.bos_token_id", tokens.index("<|beginoftext|>")),
            kv_bool("tokenizer.ggml.add_bos_token", 0),
        ]
    with open(path, "wb") as stream:
        stream.write(b"GGUF" + u32(3) + u64(0) + u64(len(metadata)))
        stream.write(b"".join(metadata))


if __name__ == "__main__":
    main(sys.argv[1], *(sys.argv[2:5]))
