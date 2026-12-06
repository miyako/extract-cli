#include "extract/diag.h"

#include <stdarg.h>
#include <stdio.h>

int ux_fail(ux_err *err, ux_code code, size_t offset, const char *fmt, ...)
{
    if (err) {
        va_list ap;
        err->code = code;
        err->offset = offset;
        va_start(ap, fmt);
        vsnprintf(err->detail, sizeof err->detail, fmt, ap);
        va_end(ap);
    }
    return (int)code;
}

const char *ux_code_name(ux_code code)
{
    switch (code) {
    case UX_OK: return "OK";
    case UX_E_IO: return "E_IO";
    case UX_E_FMT: return "E_FMT";
    case UX_E_CAP: return "E_CAP";
    case UX_E_PASSWORD: return "E_PASSWORD";
    case UX_E_CHARSET: return "E_CHARSET";
    case UX_E_TOKENIZER: return "E_TOKENIZER";
    case UX_E_NOMEM: return "E_NOMEM";
    case UX_E_ARGS: return "E_ARGS";
    case UX_E_INTERNAL: return "E_INTERNAL";
    }
    return "E_INTERNAL";
}
