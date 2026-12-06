/* mail.h - output shared by the e-mail parsers (eml, msg); internal
 *
 * docling's email backend writes a message as: the subject as the title,
 * then "From: ...", "To: ...", "Cc: ...", "Date: <ISO 8601>" lines, then
 * the body split into paragraphs at blank lines. A plain-text body wins
 * over an HTML one; an HTML body is converted to Markdown and that is
 * split the same way. Attachments are not listed.
 */
#ifndef EXTRACT_PARSERS_MAIL_H
#define EXTRACT_PARSERS_MAIL_H

#include <stddef.h>
#include <stdint.h>
#include "extract/buf.h"
#include "extract/doc.h"
#include "extract/parser.h"

/* Collapse white space runs (line breaks included) to one space, trim,
 * drop NULs. Appends to out. */
void ux_mail_single_line(ux_buf *out, const char *s, size_t n);
/* Append a display name, quoted (with \ escapes) when it holds RFC 5322
 * specials other than '.'. */
void ux_mail_put_name(ux_buf *out, const char *name, size_t n);
/* Append "name <addr>", "addr" or the quoted name alone. */
void ux_mail_put_mailbox(ux_buf *out, const char *name, size_t nn, const char *addr, size_t an);
/* ISO 8601 date with offset: 2026-05-20T10:30:00+00:00 */
void ux_mail_iso_date(char *out, size_t cap, int64_t unix_secs, int offset_minutes);

void ux_mail_title(ux_doc *d, const char *s, size_t n);
/* Adds "Label: value" when value is not empty. */
void ux_mail_field(ux_doc *d, const char *label, const char *s, size_t n);
/* Body paragraphs from plain text (UTF-8). Returns the number added. */
size_t ux_mail_text_body(ux_doc *d, const char *s, size_t n);
/* Body paragraphs from HTML already decoded to UTF-8. */
size_t ux_mail_html_body(ux_doc *d, const char *html, size_t n, const ux_parse_opts *o);

/* Body from an RTF document (an HTML body encapsulated in RTF is
 * converted as HTML). Returns the number of paragraphs added. */
size_t ux_mail_rtf_body(ux_doc *d, const char *rtf, size_t n, const ux_parse_opts *o);

/* RFC 2047 encoded-words decoded to UTF-8; other bytes are taken as
 * UTF-8 when valid, else as fallback_cp. Appends to out. */
void ux_mail_decode_words(ux_buf *out, const char *s, size_t n, int fallback_cp);
/* An RFC 5322 address list (groups, comments, quoted names, encoded
 * words) written as "Name <addr>, addr". Mailboxes without an '@' are
 * dropped, as mailparser does. Returns the number written. */
size_t ux_mail_addresses(ux_buf *out, const char *s, size_t n, int fallback_cp);
/* Value of header `name` in an RFC 822 header block (unfolded, raw);
 * 1 if found. */
int ux_mail_header(const char *hdr, size_t n, const char *name, ux_buf *out);
/* Base64 (bad characters skipped) and quoted-printable decoders; q_mode
 * also turns '_' into a space (RFC 2047 "Q"). Append to out. */
void ux_b64_decode(ux_buf *out, const char *s, size_t n);
void ux_qp_decode(ux_buf *out, const char *s, size_t n, int q_mode);
#endif
