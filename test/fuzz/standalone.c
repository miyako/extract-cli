/* Minimal mutation fuzzer driving LLVMFuzzerTestOneInput where libFuzzer is
 * unavailable. Build with any compiler plus -fsanitize=address,undefined:
 *   cc -g -O1 -fsanitize=address,undefined -Iinclude test/fuzz/fuzz_parse.c \
 *      test/fuzz/standalone.c <all files of src/util src/core src/parsers
 *      src/serializers src/tokenizer> -lm -o fuzz_standalone
 *   FUZZ_SEED=7 ./fuzz_standalone ITERATIONS SEED_FILE...
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static uint64_t rng = 0x9E3779B97F4A7C15ULL;
static uint64_t next(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static const char *const tokens[] = {"<", ">", "</", "<table>", "<td colspan=99>", "<tr>", "<li>", "<ul>",
                                     "<pre>", "<script>", "&#x1F600;", "&amp", "|", "---", "```", "\n",
                                     "\n\n", "# ", "- ", "1. ", "> ", "\"", ",", "\t", "\\", "`", "*", "_",
                                     "\xEF\xBB\xBF", "\xFF\xFE", "\xED\xA0\xBD", "\0", "    "};

int main(int argc, char **argv)
{
    uint8_t *seeds[256];
    size_t lens[256], ns = 0, i;
    long iters;
    uint8_t *buf;
    if (argc < 3) {
        fprintf(stderr, "usage: %s ITERATIONS SEED...\n", argv[0]);
        return 2;
    }
    iters = atol(argv[1]);
    if (getenv("FUZZ_SEED")) rng ^= (uint64_t)strtoull(getenv("FUZZ_SEED"), NULL, 10) * 0x2545F4914F6CDD1DULL;
    if (!rng) rng = 1;
    for (i = 2; i < (size_t)argc && ns < 256; i++) {
        FILE *f = fopen(argv[i], "rb");
        long n;
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n < 0 || n > 65536) { fclose(f); continue; }
        seeds[ns] = (uint8_t *)malloc((size_t)n + 1);
        lens[ns] = fread(seeds[ns], 1, (size_t)n, f);
        fclose(f);
        LLVMFuzzerTestOneInput(seeds[ns], lens[ns]);
        ns++;
    }
    if (!ns) return 2;
    buf = (uint8_t *)malloc(1 << 17);
    for (; iters > 0; iters--) {
        size_t s = next() % ns, n = lens[s], m, k;
        memcpy(buf, seeds[s], n);
        m = 1 + next() % 8;
        for (k = 0; k < m; k++) {
            size_t pos = n ? next() % (n + 1) : 0;
            switch (next() % 5) {
            case 0: if (n) buf[next() % n] ^= (uint8_t)(1u << (next() % 8)); break;
            case 1: if (n) buf[next() % n] = (uint8_t)next(); break;
            case 2: /* delete a range */
                if (n > 1) {
                    size_t len = 1 + next() % (n / 2 + 1);
                    if (pos + len > n) len = n - pos;
                    memmove(buf + pos, buf + pos + len, n - pos - len);
                    n -= len;
                }
                break;
            default: { /* insert a token or a slice of another seed */
                const char *t = tokens[next() % (sizeof tokens / sizeof tokens[0])];
                size_t tl = strlen(t) ? strlen(t) : 1;
                if (n + tl > (1 << 16)) break;
                memmove(buf + pos + tl, buf + pos, n - pos);
                memcpy(buf + pos, t, tl);
                n += tl;
            }
            }
        }
        LLVMFuzzerTestOneInput(buf, n);
    }
    free(buf);
    for (i = 0; i < ns; i++) free(seeds[i]);
    printf("fuzz: done\n");
    return 0;
}
