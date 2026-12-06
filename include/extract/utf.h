/* utf.h - UTF-8/16/32 and single-byte codepage conversion */
#ifndef EXTRACT_UTF_H
#define EXTRACT_UTF_H

#include <stddef.h>
#include <stdint.h>
#include "buf.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UX_REPLACEMENT 0xFFFDu

typedef enum {
    UX_CS_UNKNOWN = 0,
    UX_CS_UTF8,
    UX_CS_UTF16LE,
    UX_CS_UTF16BE,
    UX_CS_UTF32LE,
    UX_CS_UTF32BE,
    UX_CS_LATIN1,  /* ISO-8859-1 */
    UX_CS_CP1252,  /* Windows-1252 */
    UX_CS_ASCII
} ux_charset;

/* Decode one code point from s[0..n). Returns bytes consumed (>=1).
 * Invalid / overlong / surrogate / truncated sequences yield *cp = U+FFFD
 * and consume 1 byte. */
size_t ux_utf8_next(const uint8_t *s, size_t n, uint32_t *cp);

/* 1 if s[0..n) is well-formed UTF-8 (no overlongs, no surrogates). */
int ux_utf8_valid(const uint8_t *s, size_t n);

/* Append code point as UTF-8; invalid code points become U+FFFD. */
void ux_utf8_put(ux_buf *b, uint32_t cp);
/* Python's str.isalnum() for one code point */
int  ux_u_isalnum(uint32_t cp);
/* Python's re \d (a decimal digit, category Nd) */
int  ux_u_isdigit(uint32_t cp);

/* Copy, replacing malformed sequences with U+FFFD and dropping NUL. */
void ux_utf8_sanitize(ux_buf *out, const uint8_t *s, size_t n);

/* UTF-16 to UTF-8 with correct surrogate pairing. Unpaired surrogates
 * become U+FFFD. U+FEFF/U+FFFE noncharacters at position 0 are dropped. */
void ux_utf16_to_utf8(ux_buf *out, const uint8_t *s, size_t n, int big_endian);
void ux_utf32_to_utf8(ux_buf *out, const uint8_t *s, size_t n, int big_endian);
void ux_sbcs_to_utf8(ux_buf *out, const uint8_t *s, size_t n, ux_charset cs);

/* Parse a charset label ("utf-8", "Shift_JIS", "windows-1252", ...).
 * Returns UX_CS_UNKNOWN for unsupported labels. */
ux_charset ux_charset_from_name(const char *name, size_t n);
const char *ux_charset_name(ux_charset cs);

/* Detect a byte-order mark. Returns the charset and sets *bom_len. */
ux_charset ux_sniff_bom(const uint8_t *s, size_t n, size_t *bom_len);

/* Convert bytes in charset cs (UNKNOWN = BOM sniff, then UTF-8 if valid,
 * else CP1252) to sanitized UTF-8. *used receives the charset applied. */
void ux_decode_text(ux_buf *out, const uint8_t *s, size_t n, ux_charset cs,
                    ux_charset *used);

/* Number of code points (display width approximation for tables). */
size_t ux_utf8_width(const char *s, size_t n);

#ifdef __cplusplus
}
#endif
#endif
