/* libFuzzer harness: every parser and every writer on arbitrary input.
 * clang -g -O1 -fsanitize=fuzzer,address,undefined -Iinclude \
 *   test/fuzz/fuzz_parse.c src/util/X.c src/core/X.c ... (all core sources) -o fuzz_parse
 * The first byte selects the parser so each one is reached directly. */
#include <stddef.h>
#include <stdint.h>

#include "extract/extract.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static const char *const fmts[] = {"txt", "md", "html", "csv", NULL};
    const ux_serializer *s;
    const ux_format *f = NULL;
    ux_parse_opts o;
    ux_doc doc;
    ux_err err;
    if (size < 1) return 0;
    if (data[0] < 4) f = ux_format_by_name(fmts[data[0]]); /* else: detection */
    ux_parse_opts_default(&o);
    o.max_bytes = 1 << 20;
    ux_doc_init(&doc, (size_t)64 << 20);
    if (ux_parse(data + 1, size - 1, NULL, f, &o, &doc, &err) == 0) {
        for (s = ux_serializers(); s->name; s++) {
            ux_ser_opts so = {"fuzz", "fuzz", 0, 0, 0};
            ux_buf out;
            ux_buf_init(&out);
            s->fn(&doc, &so, &out);
            ux_buf_free(&out);
        }
    }
    ux_doc_free(&doc);
    return 0;
}
