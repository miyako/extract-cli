/* msg.c - Outlook messages (MS-OXMSG)
 *
 * A .msg is a compound file. Variable-length properties are streams named
 * __substg1.0_<id><type> (001F UTF-16, 001E 8-bit in the message
 * codepage, 0102 binary); fixed-size ones (integers, times) are 16-byte
 * entries of the __properties_version1.0 stream. Recipients and
 * attachments are sub-storages with the same layout.
 *
 * Output follows docling's email backend: subject as the title, From,
 * To, Cc and Date lines, then the plain-text body split into paragraphs,
 * else the HTML body, else (beyond docling) the compressed RTF body.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "mail.h"
#include "extract/cfb.h"
#include "extract/codepage.h"
#include "extract/utf.h"

#define PID_SUBJECT          0x0037
#define PID_SENT_REPR_NAME   0x0042
#define PID_TRANSPORT_HDRS   0x007D
#define PID_SENDER_NAME      0x0C1A
#define PID_SENDER_EMAIL     0x0C1F
#define PID_RECIPIENT_TYPE   0x0C15
#define PID_CLIENT_SUBMIT    0x0039
#define PID_BODY             0x1000
#define PID_RTF_COMPRESSED   0x1009
#define PID_HTML             0x1013
#define PID_DISPLAY_NAME     0x3001
#define PID_EMAIL_ADDRESS    0x3003
#define PID_SMTP_ADDRESS     0x39FE
#define PID_INTERNET_CPID    0x3FDE
#define PID_MESSAGE_CODEPAGE 0x3FFD
#define PID_SENDER_SMTP      0x5D01

#define MSG_MAX_PROP (64u << 20)

typedef struct {
    const ux_cfb *cfb;
    uint32_t      storage; /* directory index of the object's storage */
    size_t        hdr;     /* size of the properties stream header */
    int           cp;      /* codepage of 8-bit strings */
} msg_obj;

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static int read_prop_stream(const msg_obj *m, unsigned id, unsigned type, ux_buf *out)
{
    char name[40];
    uint32_t idx;
    snprintf(name, sizeof name, "__substg1.0_%04X%04X", id, type);
    idx = ux_cfb_find(m->cfb, m->storage, name);
    if (idx == UX_CFB_NONE) return 0;
    return ux_cfb_read(m->cfb, idx, out, MSG_MAX_PROP) == 0;
}

/* String property as UTF-8 (trailing NULs dropped). 1 if present. */
static int get_str(const msg_obj *m, unsigned id, ux_buf *out)
{
    ux_buf raw;
    int found = 0;
    ux_buf_init(&raw);
    ux_buf_reset(out);
    if (read_prop_stream(m, id, 0x001F, &raw)) {
        ux_utf16_to_utf8(out, (const uint8_t *)(raw.p ? raw.p : ""), raw.n & ~(size_t)1, 0);
        found = 1;
    } else if (read_prop_stream(m, id, 0x001E, &raw)) {
        ux_cp_decode(out, (const uint8_t *)(raw.p ? raw.p : ""), raw.n, m->cp);
        found = 1;
    }
    ux_buf_free(&raw);
    while (out->n && out->p[out->n - 1] == '\0') out->n--;
    return found && out->n > 0;
}

/* Fixed-size property from the properties stream. */
static int get_fixed(const msg_obj *m, unsigned id, unsigned type, uint64_t *v)
{
    uint32_t idx = ux_cfb_find(m->cfb, m->storage, "__properties_version1.0");
    ux_buf b;
    size_t off;
    int found = 0;
    if (idx == UX_CFB_NONE) return 0;
    ux_buf_init(&b);
    if (ux_cfb_read(m->cfb, idx, &b, MSG_MAX_PROP) == 0) {
        for (off = m->hdr; off + 16 <= b.n; off += 16) {
            const uint8_t *e = (const uint8_t *)b.p + off;
            uint32_t tag = rd32(e);
            if ((tag >> 16) == id && (tag & 0xFFFF) == type) {
                *v = (uint64_t)rd32(e + 8) | (uint64_t)rd32(e + 12) << 32;
                found = 1;
                break;
            }
        }
    }
    ux_buf_free(&b);
    return found;
}

static int has_at(const ux_buf *b) { return b->n && memchr(b->p, '@', b->n) != NULL; }

/* ---------------------------------------------------- compressed RTF */

/* MS-OXRTFCP: LZ77 with a 4 KiB dictionary primed with common RTF. */
static int lzfu_decompress(const uint8_t *s, size_t n, ux_buf *out)
{
    static const char prime[] =
        "{\\rtf1\\ansi\\mac\\deff0\\deftab720{\\fonttbl;}{\\f0\\fnil \\froman \\fswiss \\fmodern \\fscript "
        "\\fdecor MS Sans SerifSymbolArialTimes New RomanCourier{\\colortbl\\red0\\green0\\blue0\r\n\\par "
        "\\pard\\plain\\f0\\fs20\\b\\i\\u\\tab\\tx";
    uint8_t dict[4096];
    size_t wp, i = 16, raw;
    uint32_t type;
    if (n < 16) return UX_E_FMT;
    raw = rd32(s + 4);
    type = rd32(s + 8);
    if (type == 0x414C454Du) { /* "MELA": stored */
        size_t take = n - 16 < raw ? n - 16 : raw;
        ux_buf_put(out, s + 16, take);
        return 0;
    }
    if (type != 0x75465A4Cu) return UX_E_FMT; /* "LZFu" */
    memset(dict, 0, sizeof dict);
    memcpy(dict, prime, sizeof prime - 1);
    wp = sizeof prime - 1;
    if (raw > MSG_MAX_PROP) raw = MSG_MAX_PROP;
    while (i < n && out->n < raw) {
        unsigned flags = s[i++], bit;
        for (bit = 0; bit < 8 && out->n < raw; bit++) {
            if (flags & (1u << bit)) {
                size_t ref, len, k;
                if (i + 2 > n) return 0;
                ref = (size_t)(s[i] << 4 | s[i + 1] >> 4);
                len = (size_t)(s[i + 1] & 0xF) + 2;
                i += 2;
                if (ref == wp) return 0; /* end marker */
                for (k = 0; k < len; k++) {
                    uint8_t c = dict[(ref + k) & 0xFFF];
                    ux_buf_putc(out, (char)c);
                    dict[wp] = c;
                    wp = (wp + 1) & 0xFFF;
                }
            } else {
                if (i >= n) return 0;
                ux_buf_putc(out, (char)s[i]);
                dict[wp] = s[i++];
                wp = (wp + 1) & 0xFFF;
            }
        }
    }
    return 0;
}

/* ---------------------------------------------------------- parsing */

static void add_sender(ux_doc *d, const msg_obj *m)
{
    ux_buf hdrs, from, name, email, smtp, out;
    ux_buf_init(&hdrs);
    ux_buf_init(&from);
    ux_buf_init(&name);
    ux_buf_init(&email);
    ux_buf_init(&smtp);
    ux_buf_init(&out);
    /* python-oxmsg prefers the From line of the transport headers */
    if (get_str(m, PID_TRANSPORT_HDRS, &hdrs) && ux_mail_header(hdrs.p, hdrs.n, "From", &from) && from.n) {
        ux_mail_addresses(&out, from.p, from.n, m->cp);
    } else {
        int have_name = get_str(m, PID_SENDER_NAME, &name);
        int have_email = get_str(m, PID_SENDER_EMAIL, &email) || get_str(m, PID_SENDER_SMTP, &email);
        get_str(m, PID_SENDER_SMTP, &smtp);
        if (have_email && has_at(&email)) {
            ux_buf nm;
            ux_buf_init(&nm);
            ux_mail_single_line(&nm, name.p ? name.p : "", name.n);
            ux_mail_put_mailbox(&out, nm.p, nm.n, email.p, email.n);
            ux_buf_free(&nm);
        } else {
            /* an Exchange sender has no SMTP address: show the name */
            ux_buf nm;
            ux_buf_init(&nm);
            if (!have_email && !have_name) get_str(m, PID_SENT_REPR_NAME, &name);
            ux_mail_single_line(&nm, name.p ? name.p : "", name.n);
            if (has_at(&smtp)) ux_mail_put_mailbox(&out, nm.p, nm.n, smtp.p, smtp.n);
            else if (nm.n) ux_mail_put_name(&out, nm.p, nm.n);
            ux_buf_free(&nm);
        }
    }
    ux_mail_field(d, "From", out.p ? out.p : "", out.n);
    ux_buf_free(&hdrs);
    ux_buf_free(&from);
    ux_buf_free(&name);
    ux_buf_free(&email);
    ux_buf_free(&smtp);
    ux_buf_free(&out);
}

static void add_recipients(ux_doc *d, const msg_obj *m)
{
    uint32_t *kids;
    size_t n, i, k;
    ux_buf to, cc, name, addr;
    if (m->cfb->n_dir == 0) return;
    kids = (uint32_t *)malloc(m->cfb->n_dir * sizeof(uint32_t));
    if (!kids) return;
    n = ux_cfb_children(m->cfb, m->storage, kids, m->cfb->n_dir);
    if (n > m->cfb->n_dir) n = m->cfb->n_dir;
    ux_buf_init(&to);
    ux_buf_init(&cc);
    ux_buf_init(&name);
    ux_buf_init(&addr);
    /* recipient storages in name order (#00000000, #00000001, ...) */
    for (k = 1; k < n; k++) {
        uint32_t t = kids[k];
        size_t j = k;
        while (j > 0 && strcmp(m->cfb->dir[kids[j - 1]].name, m->cfb->dir[t].name) > 0) {
            kids[j] = kids[j - 1];
            j--;
        }
        kids[j] = t;
    }
    for (i = 0; i < n; i++) {
        const ux_cfb_entry *e = &m->cfb->dir[kids[i]];
        msg_obj r;
        uint64_t type = 1;
        ux_buf *dst;
        if (e->type != 1 || strncmp(e->name, "__recip_version1.0_", 19) != 0) continue;
        r = *m;
        r.storage = kids[i];
        r.hdr = 8;
        get_str(&r, PID_DISPLAY_NAME, &name);
        if (!get_str(&r, PID_SMTP_ADDRESS, &addr)) get_str(&r, PID_EMAIL_ADDRESS, &addr);
        if (!has_at(&addr)) continue; /* no SMTP address: mailparser drops it */
        get_fixed(&r, PID_RECIPIENT_TYPE, 0x0003, &type);
        if ((type & 0xFF) == 3) continue; /* Bcc is not shown */
        dst = (type & 0xFF) == 2 ? &cc : &to;
        {
            ux_buf a;
            ux_buf_init(&a);
            ux_mail_single_line(&a, addr.p, addr.n);
            if (dst->n) ux_buf_puts(dst, ", ");
            {
                ux_buf nm;
                ux_buf_init(&nm);
                ux_mail_single_line(&nm, name.p ? name.p : "", name.n);
                ux_mail_put_mailbox(dst, nm.p, nm.n, a.p, a.n);
                ux_buf_free(&nm);
            }
            ux_buf_free(&a);
        }
    }
    ux_mail_field(d, "To", to.p ? to.p : "", to.n);
    ux_mail_field(d, "Cc", cc.p ? cc.p : "", cc.n);
    ux_buf_free(&to);
    ux_buf_free(&cc);
    ux_buf_free(&name);
    ux_buf_free(&addr);
    free(kids);
}

static void add_body(ux_doc *d, const msg_obj *m, int html_cp, const ux_parse_opts *o)
{
    ux_buf b, raw;
    ux_buf_init(&b);
    ux_buf_init(&raw);
    if (get_str(m, PID_BODY, &b) && ux_mail_text_body(d, b.p, b.n)) goto done;
    ux_buf_reset(&b);
    if (read_prop_stream(m, PID_HTML, 0x0102, &raw) && raw.n) {
        ux_cp_decode(&b, (const uint8_t *)raw.p, raw.n, html_cp);
        if (ux_mail_html_body(d, b.p, b.n, o)) goto done;
    } else if (get_str(m, PID_HTML, &b) && ux_mail_html_body(d, b.p, b.n, o)) {
        goto done;
    }
    ux_buf_reset(&raw);
    if (read_prop_stream(m, PID_RTF_COMPRESSED, 0x0102, &raw) && raw.n >= 16) {
        ux_buf rtf;
        ux_buf_init(&rtf);
        if (lzfu_decompress((const uint8_t *)raw.p, raw.n, &rtf) == 0 && rtf.n)
            ux_mail_rtf_body(d, rtf.p, rtf.n, o);
        ux_buf_free(&rtf);
    }
done:
    ux_buf_free(&b);
    ux_buf_free(&raw);
}

int ux_parse_msg(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ux_cfb cfb;
    msg_obj m;
    ux_buf s;
    uint64_t v;
    int rc, html_cp;
    if ((rc = ux_cfb_open(&cfb, data, len, err)) != 0) return rc;
    if (ux_cfb_find(&cfb, 0, "__properties_version1.0") == UX_CFB_NONE &&
        ux_cfb_find(&cfb, 0, "__substg1.0_0037001F") == UX_CFB_NONE &&
        ux_cfb_find(&cfb, 0, "__substg1.0_0037001E") == UX_CFB_NONE) {
        ux_cfb_close(&cfb);
        return ux_fail(err, UX_E_FMT, UX_NOPOS, "msg: no message properties");
    }
    /* docling's DocumentOrigin accepts only registered MIME types, so
     * like docling the document says message/rfc822 */
    doc->mimetype = "message/rfc822";
    memset(&m, 0, sizeof m);
    m.cfb = &cfb;
    m.storage = 0;
    m.hdr = 32;
    m.cp = 1252;
    html_cp = 0;
    if (get_fixed(&m, PID_INTERNET_CPID, 0x0003, &v) && ux_cp_supported((int)(v & 0xFFFF))) html_cp = (int)(v & 0xFFFF);
    if (get_fixed(&m, PID_MESSAGE_CODEPAGE, 0x0003, &v) && ux_cp_supported((int)(v & 0xFFFF))) m.cp = (int)(v & 0xFFFF);
    else if (html_cp) m.cp = html_cp;
    if (!html_cp) html_cp = m.cp;
    ux_buf_init(&s);
    if (get_str(&m, PID_SUBJECT, &s)) ux_mail_title(doc, s.p, s.n);
    add_sender(doc, &m);
    add_recipients(doc, &m);
    if (get_fixed(&m, PID_CLIENT_SUBMIT, 0x0040, &v) && v) {
        char date[48];
        int64_t secs = (int64_t)(v / 10000000u) - 11644473600LL;
        ux_mail_iso_date(date, sizeof date, secs, 0);
        ux_mail_field(doc, "Date", date, strlen(date));
    }
    add_body(doc, &m, html_cp, o);
    ux_buf_free(&s);
    ux_cfb_close(&cfb);
    return 0;
}
