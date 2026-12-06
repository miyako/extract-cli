/* codepage.h - Windows codepages and MIME charsets to UTF-8
 *
 * Codepages are named by their Windows numbers: 1252, 932 (Shift_JIS),
 * 936 (GBK), 949 (UHC), 950 (Big5), 65001 (UTF-8), 1200/1201 (UTF-16),
 * 28591-28606 (ISO-8859-x), 20866 (KOI8-R), 10000 (Mac Roman), and the
 * stateful or derived ones: 50220 (ISO-2022-JP), 51932 (EUC-JP),
 * 51936 (EUC-CN), 51949 (EUC-KR), 54936 (GB18030, two-byte part).
 */
#ifndef EXTRACT_CODEPAGE_H
#define EXTRACT_CODEPAGE_H

#include <stddef.h>
#include <stdint.h>
#include "buf.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 1 if ux_cp_decode knows cp. */
int ux_cp_supported(int cp);

/* Decode s[0..n) in codepage cp, appending sanitized UTF-8 (NUL dropped,
 * invalid bytes become U+FFFD). Unknown codepages decode as Windows-1252. */
void ux_cp_decode(ux_buf *out, const uint8_t *s, size_t n, int cp);

/* For DBCS codepages: 1 if byte b starts a two-byte character. */
int ux_cp_is_lead(int cp, uint8_t b);

/* Decode one character starting at s (n >= 1 bytes available) without
 * state: returns bytes used (1 or 2) and sets *u (U+FFFD if invalid).
 * Stateful codepages (ISO-2022-JP, UTF-16) are not handled here. */
size_t ux_cp_char(int cp, const uint8_t *s, size_t n, uint32_t *u);

/* MIME/IANA charset label to codepage number, 0 if unknown. */
int ux_cp_from_name(const char *name, size_t n);

/* Windows charset (RTF \fcharset, LOGFONT lfCharSet) to codepage, 0 if none. */
int ux_cp_from_charset(int charset);

/* Windows LCID (language id) to its ANSI codepage, 1252 if unknown. */
int ux_cp_from_lcid(unsigned lcid);

#ifdef __cplusplus
}
#endif
#endif
