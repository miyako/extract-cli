/* Unit tests: no framework, one binary, non-zero exit on failure. */
#include <stdio.h>
#include <string.h>

#include "extract/extract.h"
#include "extract/codepage.h"
#include "extract/crypto.h"
#include "extract/xml.h"
#include "extract/zip.h"
#include "../../src/parsers/mail.h"

static int failures = 0, checks = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        checks++;                                                       \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

#define CHECK_STR(buf, lit) CHECK((buf).n == sizeof(lit) - 1 && memcmp((buf).p, lit, sizeof(lit) - 1) == 0)

static void test_utf8(void)
{
    uint32_t cp;
    CHECK(ux_utf8_next((const uint8_t *)"\xF0\x9F\x98\x80", 4, &cp) == 4 && cp == 0x1F600);
    CHECK(ux_utf8_next((const uint8_t *)"\xC0\xAF", 2, &cp) == 1 && cp == UX_REPLACEMENT); /* overlong */
    CHECK(ux_utf8_next((const uint8_t *)"\xED\xA0\xBD", 3, &cp) == 1 && cp == UX_REPLACEMENT); /* CESU-8 */
    CHECK(ux_utf8_next((const uint8_t *)"\xE3\x81", 2, &cp) == 1 && cp == UX_REPLACEMENT); /* truncated */
    CHECK(ux_utf8_valid((const uint8_t *)"caf\xC3\xA9", 5));
    CHECK(!ux_utf8_valid((const uint8_t *)"caf\xE9", 4));
    CHECK(!ux_utf8_valid((const uint8_t *)"\xED\xA0\xBD\xED\xB8\x80", 6));
    {
        ux_buf b;
        ux_buf_init(&b);
        ux_utf8_sanitize(&b, (const uint8_t *)"a\xFF" "b\0c", 5);
        CHECK_STR(b, "a\xEF\xBF\xBD" "bc");
        ux_buf_free(&b);
    }
}

static void test_utf16(void)
{
    ux_buf b;
    /* U+1F600 as a surrogate pair must become 4-byte UTF-8 (the plugin's
     * CESU-8 bug produced ED A0 BD ED B8 80). */
    static const uint8_t le[] = {0x3D, 0xD8, 0x00, 0xDE, 'A', 0};
    static const uint8_t be[] = {0xD8, 0x3D, 0xDE, 0x00};
    static const uint8_t lone[] = {0x3D, 0xD8, 'A', 0};
    ux_buf_init(&b);
    ux_utf16_to_utf8(&b, le, sizeof le, 0);
    CHECK_STR(b, "\xF0\x9F\x98\x80" "A");
    ux_buf_reset(&b);
    ux_utf16_to_utf8(&b, be, sizeof be, 1);
    CHECK_STR(b, "\xF0\x9F\x98\x80");
    ux_buf_reset(&b);
    ux_utf16_to_utf8(&b, lone, sizeof lone, 0);
    CHECK_STR(b, "\xEF\xBF\xBD" "A");
    ux_buf_free(&b);
}

static void test_charsets(void)
{
    ux_buf b;
    ux_charset used;
    size_t bom;
    ux_buf_init(&b);
    ux_decode_text(&b, (const uint8_t *)"\x93hi\x94 \x80", 6, UX_CS_UNKNOWN, &used);
    CHECK(used == UX_CS_CP1252);
    CHECK_STR(b, "\xE2\x80\x9Chi\xE2\x80\x9D \xE2\x82\xAC");
    ux_buf_reset(&b);
    ux_decode_text(&b, (const uint8_t *)"\x93", 1, UX_CS_LATIN1, &used);
    CHECK_STR(b, "\xC2\x93");
    ux_buf_reset(&b);
    ux_decode_text(&b, (const uint8_t *)"\xEF\xBB\xBFok", 5, UX_CS_CP1252, &used);
    CHECK(used == UX_CS_UTF8); /* BOM wins over the hint */
    CHECK_STR(b, "ok");
    ux_buf_reset(&b);
    ux_decode_text(&b, (const uint8_t *)"h\0i\0", 4, UX_CS_UNKNOWN, &used);
    CHECK(used == UX_CS_UTF16LE);
    CHECK_STR(b, "hi");
    ux_buf_free(&b);
    CHECK(ux_charset_from_name("UTF-8", 5) == UX_CS_UTF8);
    CHECK(ux_charset_from_name("\"Windows-1252\"", 14) == UX_CS_CP1252);
    CHECK(ux_charset_from_name("iso_8859-1", 10) == UX_CS_LATIN1);
    CHECK(ux_charset_from_name("shift_jis", 9) == UX_CS_UNKNOWN);
    CHECK(ux_sniff_bom((const uint8_t *)"\xFF\xFE\0\0", 4, &bom) == UX_CS_UTF32LE && bom == 4);
}

static void test_json(void)
{
    ux_buf b;
    ux_jw w;
    ux_buf_init(&b);
    ux_json_escape(&b, "a\"b\\c\n\x01\xFF", 8);
    CHECK_STR(b, "\"a\\\"b\\\\c\\n\\u0001\xEF\xBF\xBD\"");
    ux_buf_reset(&b);
    ux_jw_init(&w, &b, 0);
    ux_jw_obj(&w);
    ux_jw_key(&w, "a");
    ux_jw_arr(&w);
    ux_jw_int(&w, -1);
    ux_jw_null(&w);
    ux_jw_bool(&w, 1);
    ux_jw_arr_end(&w);
    ux_jw_key(&w, "r");
    ux_jw_ref(&w, "#/body");
    ux_jw_key(&w, "e");
    ux_jw_arr(&w);
    ux_jw_arr_end(&w);
    ux_jw_obj_end(&w);
    CHECK_STR(b, "{\"a\":[-1,null,true],\"r\":{\"$ref\":\"#/body\"},\"e\":[]}");
    ux_buf_reset(&b);
    ux_jw_init(&w, &b, 2);
    ux_jw_obj(&w);
    ux_jw_key(&w, "k");
    ux_jw_arr(&w);
    ux_jw_arr_end(&w);
    ux_jw_obj_end(&w);
    CHECK_STR(b, "{\n  \"k\": []\n}");
    ux_buf_free(&b);
}

static void test_sha256(void)
{
    uint8_t d[32];
    static const uint8_t abc[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
                                    0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
                                    0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    char big[1000];
    ux_sha256((const uint8_t *)"abc", 3, d);
    CHECK(memcmp(d, abc, 32) == 0);
    CHECK(ux_binary_hash((const uint8_t *)"abc", 3) == 0xb410ff61f20015adULL);
    /* 56-byte message exercises the two-block padding path */
    ux_sha256((const uint8_t *)"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56, d);
    CHECK(d[0] == 0x24 && d[1] == 0x8d && d[31] == 0xc1);
    memset(big, 'a', sizeof big);
    ux_sha256((const uint8_t *)big, sizeof big, d);
    CHECK(d[0] == 0x41 && d[1] == 0xed && d[31] == 0xa3);
}

static void test_arena(void)
{
    ux_arena a;
    char *s;
    void *p, *q;
    ux_arena_init(&a, 0);
    s = ux_arena_strndup(&a, "hello", 5);
    CHECK(s && strcmp(s, "hello") == 0);
    p = ux_arena_alloc(&a, 200000); /* larger than a chunk */
    CHECK(p != NULL && ((uintptr_t)p % 16) == 0);
    q = ux_arena_realloc(&a, s, 6, 12);
    CHECK(q && strcmp((char *)q, "hello") == 0);
    ux_arena_free(&a);
    ux_arena_init(&a, 1024);
    CHECK(ux_arena_alloc(&a, 512) != NULL);
    CHECK(ux_arena_alloc(&a, 1024) == NULL); /* over the cap */
    ux_arena_free(&a);
}

static const char *detect(const char *data, size_t n, const char *ext)
{
    const ux_format *f = ux_detect((const uint8_t *)data, n, ext);
    return f ? f->name : "(null)";
}

static void test_detect(void)
{
    CHECK(!strcmp(detect("%PDF-1.7\n", 9, "txt"), "pdf"));
    CHECK(!strcmp(detect("<!DOCTYPE html><p>x", 19, "doc"), "html")); /* .doc that is HTML */
    CHECK(!strcmp(detect("{\\rtf1\\ansi x}", 14, "doc"), "rtf"));     /* .doc that is RTF */
    CHECK(!strcmp(detect("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8, "xls"), "xls"));
    CHECK(!strcmp(detect("# Title\n", 8, "md"), "md"));
    CHECK(!strcmp(detect("# Title\n", 8, NULL), "txt"));
    CHECK(!strcmp(detect("a,b\n1,2\n", 8, "CSV"), "csv"));
    CHECK(!strcmp(detect("From: a@b\nTo: c@d\nSubject: x\n\nbody", 34, "txt"), "email"));
    CHECK(!strcmp(detect("From: a@b\nTo: c@d\nSubject: x\n\nbody", 34, "mhtml"), "mhtml"));
    CHECK(!strcmp(detect("Subject: x\nContent-Type: multipart/related; boundary=b\n\n", 55, NULL), "mhtml"));
    CHECK(!strcmp(detect("Subject: x\nTo: c@d\nContent-Type: multipart/related; boundary=b\n\n", 63, NULL), "email"));
    CHECK(!strcmp(detect("Subject: x\nContent-Type: multipart/related; boundary=b\n\n", 55, "eml"), "email"));
    CHECK(!strcmp(detect("\x7f" "ELF\x02\x01\x01\0\0\0\0\0\0\0\0\0", 16, NULL), "(null)"));
}


static void w16(uint8_t *out, size_t *pos, uint32_t v)
{
    out[(*pos)++] = (uint8_t)v;
    out[(*pos)++] = (uint8_t)(v >> 8);
}

static void w32(uint8_t *out, size_t *pos, uint32_t v)
{
    w16(out, pos, v & 0xFFFF);
    w16(out, pos, v >> 16);
}

/* Build a stored (uncompressed) zip with the given members. */
static size_t make_zip(uint8_t *out, const char *const *names, const char *const *bodies, int n)
{
    size_t pos = 0, cd, offs[8];
    int i;
#define W16(v) w16(out, &pos, (uint32_t)(v))
#define W32(v) w32(out, &pos, (uint32_t)(v))
    for (i = 0; i < n; i++) {
        size_t nl = strlen(names[i]), bl = strlen(bodies[i]);
        offs[i] = pos;
        W32(0x04034b50); W16(20); W16(0); W16(0); W16(0); W16(0); W32(0);
        W32(bl); W32(bl); W16(nl); W16(0);
        memcpy(out + pos, names[i], nl); pos += nl;
        memcpy(out + pos, bodies[i], bl); pos += bl;
    }
    cd = pos;
    for (i = 0; i < n; i++) {
        size_t nl = strlen(names[i]), bl = strlen(bodies[i]);
        W32(0x02014b50); W16(20); W16(20); W16(0); W16(0); W16(0); W16(0); W32(0);
        W32(bl); W32(bl); W16(nl); W16(0); W16(0); W16(0); W16(0); W32(0); W32(offs[i]);
        memcpy(out + pos, names[i], nl); pos += nl;
    }
    W32(0x06054b50); W16(0); W16(0); W16(n); W16(n); W32(pos - cd); W32(cd); W16(0);
#undef W16
#undef W32
    return pos;
}

static void test_zip_inflate(void)
{
    static const uint8_t z[] = {0x78,0xda,0xcb,0x48,0xcd,0xc9,0xc9,0x57,0xc8,0x40,0x22,0x53,0x52,0xd3,0x72,0x12,
                                0x4b,0x52,0x51,0xc4,0x46,0x65,0x86,0xbb,0x0c,0x00,0xf2,0xea,0xbf,0x55};
    static const char *const names[] = {"[Content_Types].xml", "word/document.xml"};
    static const char *const bodies[] = {"<Types/>", "<w:document/>"};
    uint8_t zipbuf[1024];
    size_t zl;
    ux_buf b;
    ux_zip zip;
    ux_err e;
    const ux_zip_entry *ent;
    ux_buf_init(&b);
    CHECK(ux_zlib_inflate(z, sizeof z, &b, 0) == 0);
    CHECK(b.n == 520 && memcmp(b.p, "hello hello hello deflate hello", 31) == 0);
    ux_buf_reset(&b);
    CHECK(ux_zlib_inflate(z, sizeof z, &b, 100) == UX_E_CAP); /* expansion cap */
    ux_buf_reset(&b);
    CHECK(ux_zlib_inflate(z, 12, &b, 0) == UX_E_FMT);          /* truncated */
    zl = make_zip(zipbuf, names, bodies, 2);
    CHECK(!strcmp(detect((const char *)zipbuf, zl, NULL), "docx"));
    CHECK(ux_zip_open(&zip, zipbuf, zl, &e) == 0 && zip.n_entries == 2);
    ent = ux_zip_find(&zip, "/WORD/Document.xml");
    CHECK(ent && ux_zip_read(&zip, ent, &b, 0, &e) == 0);
    CHECK_STR(b, "<w:document/>");
    ux_zip_close(&zip);
    CHECK(ux_zip_open(&zip, zipbuf, 30, &e) != 0);
    ux_buf_free(&b);
}

static void test_xml(void)
{
    const char *src = "<?xml version=\"1.0\"?><!DOCTYPE x [<!ENTITY e \"boom\">]>"
                      "<a:root xmlns:a=\"u\" r:id=\"rId1\" id=\"7\"><a:t>x &amp; &#x1F600;&e;</a:t><b/>"
                      "<![CDATA[<raw>]]><!-- c --></a:root>";
    ux_xml x;
    ux_buf v;
    ux_buf_init(&v);
    ux_xml_init(&x, src, strlen(src), 16);
    CHECK(ux_xml_next(&x) == UX_XML_START && ux_xml_is(&x, "root"));
    CHECK(ux_xml_pattr(&x, "id", &v) && !strcmp(v.p, "rId1"));
    CHECK(ux_xml_attr(&x, "id", &v));
    CHECK(ux_xml_next(&x) == UX_XML_START && ux_xml_is(&x, "t"));
    CHECK(ux_xml_next(&x) == UX_XML_TEXT);
    CHECK_STR(x.text, "x & \xF0\x9F\x98\x80&e;"); /* custom entities are never expanded */
    CHECK(ux_xml_next(&x) == UX_XML_END);
    CHECK(ux_xml_next(&x) == UX_XML_START && x.empty && ux_xml_is(&x, "b"));
    CHECK(ux_xml_next(&x) == UX_XML_END);
    CHECK(ux_xml_next(&x) == UX_XML_TEXT);
    CHECK_STR(x.text, "<raw>");
    CHECK(ux_xml_next(&x) == UX_XML_END && x.depth == 0);
    CHECK(ux_xml_next(&x) == UX_XML_EOF);
    ux_xml_free(&x);
    ux_buf_free(&v);
}

static ux_block *nth(ux_doc *d, size_t i)
{
    ux_block *b = d->head;
    while (b && i--) b = b->next;
    return b;
}

static int parse(const char *fmt, const char *src, ux_doc *d)
{
    ux_parse_opts o;
    ux_err e;
    ux_parse_opts_default(&o);
    ux_doc_init(d, 0);
    return ux_parse((const uint8_t *)src, strlen(src), NULL, ux_format_by_name(fmt), &o, d, &e);
}

static int hex_eq(const uint8_t *p, size_t n, const char *hex)
{
    size_t i;
    char tmp[3];
    for (i = 0; i < n; i++) {
        snprintf(tmp, sizeof tmp, "%02x", p[i]);
        if (memcmp(tmp, hex + 2 * i, 2)) return 0;
    }
    return hex[2 * n] == 0;
}

static void test_crypto(void)
{
    uint8_t o[64], k[32], pt[16], ct[16], bk[16], iv[16], buf[32];
    ux_aes a;
    ux_rc4 r;
    int i;
    ux_md5((const uint8_t *)"abc", 3, o);
    CHECK(hex_eq(o, 16, "900150983cd24fb0d6963f7d28e17f72"));
    ux_md5((const uint8_t *)"", 0, o);
    CHECK(hex_eq(o, 16, "d41d8cd98f00b204e9800998ecf8427e"));
    ux_sha384((const uint8_t *)"abc", 3, o);
    CHECK(hex_eq(o, 48, "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7"));
    ux_sha512((const uint8_t *)"abc", 3, o);
    CHECK(hex_eq(o, 64, "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                        "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"));
    /* FIPS-197 appendix C */
    for (i = 0; i < 32; i++) k[i] = (uint8_t)i;
    for (i = 0; i < 16; i++) pt[i] = (uint8_t)(i * 0x11);
    CHECK(ux_aes_init(&a, k, 16) == 0);
    ux_aes_encrypt_block(&a, pt, ct);
    CHECK(hex_eq(ct, 16, "69c4e0d86a7b0430d8cdb78070b4c55a"));
    ux_aes_decrypt_block(&a, ct, bk);
    CHECK(!memcmp(bk, pt, 16));
    CHECK(ux_aes_init(&a, k, 32) == 0);
    ux_aes_encrypt_block(&a, pt, ct);
    CHECK(hex_eq(ct, 16, "8ea2b7ca516745bfeafc49904b496089"));
    CHECK(ux_aes_init(&a, k, 15) != 0);
    /* CBC round trip */
    for (i = 0; i < 32; i++) buf[i] = (uint8_t)(i * 7);
    memset(iv, 9, 16);
    ux_aes_cbc_encrypt(&a, iv, buf, 32);
    memset(iv, 9, 16);
    ux_aes_cbc_decrypt(&a, iv, buf, 32);
    for (i = 0; i < 32 && buf[i] == (uint8_t)(i * 7); i++) {}
    CHECK(i == 32);
    memcpy(buf, "Plaintext", 9);
    ux_rc4_init(&r, (const uint8_t *)"Key", 3);
    ux_rc4_crypt(&r, buf, 9);
    CHECK(hex_eq(buf, 9, "bbf316e8d940af0ad3"));
}

static void test_pdf(void)
{
    /* no xref table and no startxref: the parser rebuilds it by scanning */
    static const char src[] =
        "%PDF-1.4\n"
        "1 0 obj << /Type /Catalog /Pages 2 0 R >> endobj\n"
        "2 0 obj << /Type /Pages /Kids [3 0 R] /Count 1 >> endobj\n"
        "3 0 obj << /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R "
        "/Resources << /Font << /F1 5 0 R /F2 6 0 R >> >> >> endobj\n"
        "4 0 obj << /Length 9999 >> stream\n"
        "BT /F2 20 Tf 50 700 Td (Big Title) Tj ET\n"
        "BT /F1 10 Tf 50 650 Td (First line of text that is long enough to be body) Tj "
        "0 -12 Td (second line with a hyphen-) Tj 0 -12 Td (ated word.) Tj ET\n"
        "BT /F1 10 Tf 50 600 Td <95> Tj 12 0 Td (bullet item) Tj ET\n"
        "BT /F1 10 Tf 50 585 Td [(caf) 20 (\\351)] TJ ET\n"
        "endstream endobj\n"
        "5 0 obj << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >> endobj\n"
        "6 0 obj << /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold >> endobj\n"
        "trailer << /Root 1 0 R >>\n";
    ux_doc d;
    ux_block *b;
    CHECK(parse("pdf", src, &d) == 0);
    CHECK(d.n_pages == 1 && d.page_w && d.page_w[0] == 600 && d.page_h[0] == 800);
    b = nth(&d, 0);
    CHECK(b && b->kind == UX_HEADING && !strcmp(b->text.p, "Big Title"));
    CHECK(b && b->prov.page == 1 && b->prov.has_bbox && b->prov.l == 50 && b->prov.t > b->prov.b);
    b = nth(&d, 1);
    CHECK(b && b->kind == UX_PARAGRAPH &&
          !strcmp(b->text.p, "First line of text that is long enough to be body second line with a hyphenated word."));
    b = nth(&d, 2);
    CHECK(b && b->kind == UX_LIST_ITEM && !b->ordered && !strcmp(b->text.p, "bullet item"));
    b = nth(&d, 3);
    CHECK(b && b->kind == UX_PARAGRAPH && !strcmp(b->text.p, "caf\xc3\xa9"));
    ux_doc_free(&d);
    /* encrypted without a password, and garbage */
    CHECK(parse("pdf", "%PDF-1.4\ntrailer << /Root 1 0 R /Encrypt << /Filter /Standard /V 1 /R 2 "
                       "/O (aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa) /U (bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb) /P -4 >> >>\n"
                       "1 0 obj << /Type /Catalog >> endobj\n", &d) == UX_E_PASSWORD);
    ux_doc_free(&d);
    CHECK(parse("pdf", "%PDF-1.7\n%%EOF\n", &d) == UX_E_FMT);
    ux_doc_free(&d);
}

static void test_md(void)
{
    ux_doc d;
    ux_block *b;
    CHECK(parse("md", "# H1\n\ntext *em* `c|d`\n\n- a\n  - b\n\n```js\nx\n```\n", &d) == 0);
    CHECK(d.n_blocks == 5);
    b = nth(&d, 0);
    CHECK(b && b->kind == UX_HEADING && b->level == 1 && !strcmp(b->text.p, "H1"));
    b = nth(&d, 1);
    CHECK(b && b->kind == UX_PARAGRAPH && !strcmp(b->text.p, "text em c|d"));
    b = nth(&d, 3);
    CHECK(b && b->kind == UX_LIST_ITEM && b->level == 1 && !strcmp(b->text.p, "b"));
    b = nth(&d, 4);
    CHECK(b && b->kind == UX_CODE && !strcmp(b->text.p, "x") && !strcmp(b->lang.p, "js"));
    ux_doc_free(&d);

    CHECK(parse("md", "| a | b |\n|---|:-:|\n| 1 | x \\| y |\n", &d) == 0);
    b = d.head;
    CHECK(b && b->kind == UX_TABLE && b->rows == 2 && b->cols == 2 && b->header_rows == 1);
    CHECK(b && !strcmp(b->cells[3].p, "x | y"));
    ux_doc_free(&d);
}

static void test_html(void)
{
    ux_doc d;
    ux_block *b;
    CHECK(parse("html", "<h2>T&amp;C</h2><script>x<y</script><p>a<br>b</p>"
                        "<table><tr><th>h</th></tr><tr><td colspan=2>w</td></tr></table>", &d) == 0);
    b = nth(&d, 0); /* docling's tree: a header-1 group holds the heading, which holds the rest */
    CHECK(b && b->kind == UX_GROUP && !strcmp(b->text.p, "header-1"));
    b = nth(&d, 1);
    CHECK(b && b->kind == UX_HEADING && b->level == 2 && !strcmp(b->text.p, "T&C") && b->parent == nth(&d, 0));
    b = nth(&d, 2);
    CHECK(b && b->kind == UX_PARAGRAPH && !strcmp(b->text.p, "a\nb") && b->parent == nth(&d, 1)); /* <br> breaks the line, as in docling */
    b = nth(&d, 3);
    CHECK(b && b->kind == UX_TABLE && b->rows == 2 && b->cols == 1); /* docling: the width of the first row */
    CHECK(b && !strcmp(b->cells[0].p, "h") && !strcmp(b->cells[1].p, "w"));
    CHECK(b && !b->rich);
    ux_doc_free(&d);

    /* rich cells: a cell with more than plain text keeps its blocks */
    CHECK(parse("html", "<table><caption>Cap <b>x</b></caption><tr><td>plain</td><td><b>bold</b></td></tr>"
                        "<tr><td><ul><li>i1</li><li>i2</li></ul></td>"
                        "<td>t<table><tr><td>n1</td><td><i>n2</i></td></tr></table></td></tr></table><p>after</p>",
                &d) == 0);
    b = nth(&d, 0); /* the caption, a text of its own as in docling */
    CHECK(b && b->kind == UX_PARAGRAPH && b->level == 5 && !strcmp(b->text.p, "Cap x"));
    b = nth(&d, 1);
    CHECK(b && b->kind == UX_TABLE && b->rows == 2 && b->cols == 2 && b->rich && b->caption == nth(&d, 0));
    if (b && b->rich) {
        const ux_block *c;
        CHECK(!b->rich[0]);
        c = b->rich[1];
        CHECK(c && c->kind == UX_PARAGRAPH && !strcmp(c->text.p, "bold") && c->n_spans == 1 && !c->next);
        c = b->rich[2];
        CHECK(c && c->kind == UX_GROUP && c->next && c->next->kind == UX_LIST_ITEM && c->next->parent == c &&
              c->next->next && c->next->next->kind == UX_LIST_ITEM && !c->next->next->next); /* a list group and its items */
        CHECK(!strcmp(b->cells[2].p, "i1 i2"));
        c = b->rich[3];
        CHECK(c && c->kind == UX_PARAGRAPH && c->next && c->next->kind == UX_TABLE && c->next->rich &&
              c->next->rich[1] && !c->next->rich[0]);
        CHECK(!strcmp(b->cells[3].p, "tn1 n2")); /* docling joins the texts as they are */
    }
    b = nth(&d, 2);
    CHECK(b && b->kind == UX_PARAGRAPH && !strcmp(b->text.p, "after") && !b->next);
    CHECK(d.n_blocks == 3);
    ux_doc_free(&d);
}

static void test_csv_txt(void)
{
    ux_doc d;
    ux_block *b;
    CHECK(parse("csv", "a,b\n\"x,\"\"y\"\"\",2\n", &d) == 0);
    b = d.head;
    CHECK(b && b->kind == UX_TABLE && b->rows == 2 && b->cols == 2);
    CHECK(b && !strcmp(b->cells[2].p, "x,\"y\""));
    ux_doc_free(&d);
    CHECK(parse("txt", "  \n\none\ntwo  \n \n\nthree", &d) == 0);
    CHECK(d.n_blocks == 2);
    CHECK(d.head && !strcmp(d.head->text.p, "one\ntwo") && d.head->prov.char_start == 4);
    ux_doc_free(&d);
    CHECK(parse("txt", "   ", &d) == 0 && d.n_blocks == 0); /* whitespace only */
    ux_doc_free(&d);
}

static void test_serializers(void)
{
    ux_doc d;
    ux_buf out;
    ux_ser_opts so;
    memset(&so, 0, sizeof so);
    so.name = "t";
    so.json_indent = 0;
    ux_buf_init(&out);
    CHECK(parse("md", "# T\n\n## S_1\n\n1. a\n2. b\n", &d) == 0);
    CHECK(ux_ser_md(&d, &so, &out) == 0);
    CHECK_STR(out, "# T\n\n## S\\_1\n\n1. a\n2. b\n");
    ux_buf_reset(&out);
    CHECK(ux_ser_json(&d, &so, &out) == 0);
    CHECK(strstr(out.p, "\"label\":\"section_header\"") != NULL);
    CHECK(strstr(out.p, "\"level\":1") != NULL);
    CHECK(strstr(out.p, "\"marker\":\"2.\"") != NULL);
    CHECK(strstr(out.p, "\"parent\":{\"$ref\":\"#/groups/0\"}") != NULL);
    ux_buf_reset(&out);
    CHECK(ux_ser_yaml(&d, &so, &out) == 0);
    CHECK(strstr(out.p, "\"schema_name\": \"DoclingDocument\"") != NULL);
    CHECK(strstr(out.p, "  - \"self_ref\":") != NULL);
    CHECK(strstr(out.p, "\"marker\": \"2.\"") != NULL);
    ux_doc_add_text(&d, UX_PARAGRAPH, 0, "<&", 2);
    ux_buf_reset(&out);
    CHECK(ux_ser_doctags(&d, &so, &out) == 0);
    CHECK(strstr(out.p, "<section_header_level_1>S_1</section_header_level_1>") != NULL);
    CHECK(strstr(out.p, "<text>&lt;&amp;</text>") != NULL);
    ux_buf_free(&out);
    ux_doc_free(&d);
}

static int cp_is(int cp, const char *in, size_t n, const char *want)
{
    ux_buf b;
    int r;
    ux_buf_init(&b);
    ux_cp_decode(&b, (const uint8_t *)in, n, cp);
    r = b.n == strlen(want) && memcmp(b.p, want, b.n) == 0;
    if (!r) fprintf(stderr, "  cp %d: got '%.*s'\n", cp, (int)b.n, b.p ? b.p : "");
    ux_buf_free(&b);
    return r;
}

static void test_codepage(void)
{
    CHECK(cp_is(932, "\x93\xfa\x96\x7b\xb1", 5, "日本ｱ"));
    CHECK(cp_is(51932, "\xc6\xfc\xcb\xdc\x8e\xb1", 6, "日本ｱ"));
    CHECK(cp_is(50220, "a\x1b$BF|K\\\x1b(Bb", 12, "a日本b"));
    CHECK(cp_is(936, "\xd6\xd0\xce\xc4", 4, "中文"));
    CHECK(cp_is(950, "\xa4\xa4\xa4\xe5", 4, "中文"));
    CHECK(cp_is(949, "\xc7\xd1\xb1\xb9", 4, "한국"));
    CHECK(cp_is(1251, "\xcf\xf0\xe8", 3, "При"));
    CHECK(cp_is(1252, "\x80\x93x\x94", 4, "€“x”"));
    CHECK(cp_is(20866, "\xf0\xd2\xc9", 3, "При"));
    CHECK(cp_is(932, "\x93", 1, "\xef\xbf\xbd"));     /* truncated lead byte */
    CHECK(cp_is(932, "\x93\x0a", 2, "\xef\xbf\xbd\n")); /* invalid trail keeps the newline */
    CHECK(cp_is(65001, "ok\xff", 3, "ok\xef\xbf\xbd"));
    CHECK(ux_cp_from_name("Shift_JIS", 9) == 932);
    CHECK(ux_cp_from_name("\"windows-1250\"", 14) == 1250);
    CHECK(ux_cp_from_name("ISO-8859-15", 11) == 28605);
    CHECK(ux_cp_from_name("iso-2022-jp", 11) == 50220);
    CHECK(ux_cp_from_name("ks_c_5601-1987", 14) == 949);
    CHECK(ux_cp_from_name("x-unknown", 9) == 0);
    CHECK(ux_cp_from_charset(128) == 932 && ux_cp_from_charset(204) == 1251);
    CHECK(ux_cp_from_lcid(0x0411) == 932 && ux_cp_from_lcid(0x0404) == 950 && ux_cp_from_lcid(0x0409) == 1252);
    CHECK(ux_cp_is_lead(932, 0x82) && !ux_cp_is_lead(932, 0xB1));
}

#define L_(lit) lit, sizeof(lit) - 1
#define MAIL_IS(call, lit) do { ux_buf b_; ux_buf_init(&b_); call; CHECK_STR(b_, lit); ux_buf_free(&b_); } while (0)

static void test_mail(void)
{
    char d[40];
    MAIL_IS(ux_mail_decode_words(&b_, L_("=?UTF-8?B?UsOpc3Vtw6k=?= =?utf-8?q?_et_suivi?="), 1252), "Résumé et suivi");
    MAIL_IS(ux_mail_decode_words(&b_, L_("=?ISO-2022-JP?B?GyRCOjRGIxsoQg==?="), 1252), "佐藤");
    MAIL_IS(ux_mail_decode_words(&b_, L_("caf\xe9"), 1252), "café");
    MAIL_IS(ux_mail_addresses(&b_, L_("Bob <bob@x.com>, carol@x.com (Carol C)"), 1252),
            "Bob <bob@x.com>, Carol C <carol@x.com>");
    MAIL_IS(ux_mail_addresses(&b_, L_("Team: dave@x.com, Erin <erin@x.com>;, undisclosed-recipients:;"), 1252),
            "dave@x.com, Erin <erin@x.com>");
    MAIL_IS(ux_mail_addresses(&b_, L_("\"Smith, Ann\" <ann@x.com>, nobody"), 1252), "\"Smith, Ann\" <ann@x.com>");
    MAIL_IS(ux_mail_header(L_("Subject: a\r\n b\r\nTo: x\r\n\r\n"), "subject", &b_), "a b");
    MAIL_IS(ux_qp_decode(&b_, L_("caf=C3=A9=\r\nx=3D"), 0), "café" "x=");
    MAIL_IS(ux_b64_decode(&b_, L_("aGkh\nIQ==")), "hi!!");
    ux_mail_iso_date(d, sizeof d, 1779322500, 540);
    CHECK(strcmp(d, "2026-05-21T09:15:00+09:00") == 0);
    ux_mail_iso_date(d, sizeof d, 0, -270);
    CHECK(strcmp(d, "1969-12-31T19:30:00-04:30") == 0);
}

#define URL_IS(in, lit) MAIL_IS(ux_url_normalize(&b_, L_(in)), lit)

static void test_rich(void)
{
    ux_doc d;
    ux_rich r;
    ux_block *b;
    /* the docling-style (pydantic) normalisation of link targets */
    URL_IS("HTTP://Example.COM:80/a/./b/../c?x=1 2#f g", "http://example.com/a/c?x=1%202#f%20g");
    URL_IS("https://example.com", "https://example.com/");
    URL_IS("https://bücher.de/", "https://xn--bcher-kva.de/");
    URL_IS("mailto:Me@Example.com", "mailto:Me@Example.com");
    URL_IS("docs//./page.html", "docs/page.html");
    URL_IS("#anchor", "#anchor");
    URL_IS("", ".");

    ux_doc_init(&d, 0);
    ux_rich_init(&r);
    ux_rich_put(&r, L_("  plain "), 0, NULL, 0);
    ux_rich_put(&r, L_("bold"), UX_F_BOLD, NULL, 0);
    ux_rich_put(&r, L_(" more"), UX_F_BOLD, NULL, 0); /* same formatting: one run */
    ux_rich_put(&r, L_("   link  "), 0, L_("http://X.org"));
    CHECK(r.n_runs == 3);
    b = ux_doc_add_rich(&d, UX_PARAGRAPH, 0, &r, UX_RICH_COLLAPSE);
    CHECK(b && !strcmp(b->text.p, "plain bold more link") && b->n_spans == 3);
    /* the space between runs stays with the left one */
    CHECK(b && b->spans[0].start == 0 && b->spans[0].len == 6 && b->spans[0].fmt == 0);
    CHECK(b && b->spans[1].len == 10 && b->spans[1].fmt == UX_F_BOLD);
    CHECK(b && b->spans[2].len == 4 && b->spans[2].href.n == 13 && !memcmp(b->spans[2].href.p, "http://x.org/", 13));
    ux_rich_reset(&r);
    ux_rich_put(&r, L_("all"), UX_F_ITALIC, NULL, 0);
    ux_rich_put(&r, L_(" "), 0, NULL, 0);
    ux_rich_put(&r, L_("italic"), UX_F_ITALIC, NULL, 0);
    b = ux_doc_add_rich(&d, UX_HEADING, 2, &r, UX_RICH_COLLAPSE | UX_RICH_UNIFORM);
    CHECK(b && b->n_spans == 1 && b->spans[0].len == 10 && b->spans[0].fmt == UX_F_ITALIC);
    ux_rich_reset(&r);
    ux_rich_put(&r, L_("no"), 0, NULL, 0);
    ux_rich_put(&r, L_("yes"), UX_F_BOLD, NULL, 0);
    b = ux_doc_add_rich(&d, UX_HEADING, 2, &r, UX_RICH_UNIFORM);
    CHECK(b && b->n_spans == 0 && b->spans == NULL);
    ux_rich_reset(&r);
    ux_rich_put(&r, L_(" \t "), UX_F_BOLD, NULL, 0);
    CHECK(ux_doc_add_rich(&d, UX_PARAGRAPH, 0, &r, UX_RICH_TRIM) == NULL); /* nothing left */
    ux_rich_free(&r);
    ux_doc_free(&d);

    /* Markdown emphasis, links and line breaks */
    CHECK(parse("md", "a **b *c* d** [e](/f) `g`  \nh\n", &d) == 0);
    b = d.head;
    CHECK(b && !strcmp(b->text.p, "a b c d e g\nh") && b->n_spans == 7);
    CHECK(b && b->spans[1].fmt == UX_F_BOLD && b->spans[2].fmt == (UX_F_BOLD | UX_F_ITALIC));
    CHECK(b && b->spans[4].href.n == 2 && b->spans[5].fmt == UX_F_CODE);
    ux_doc_free(&d);
    CHECK(parse("html", "<p>x <b>y</b> <b>z</b> <a href='javascript:q'>w</a></p>", &d) == 0);
    b = d.head; /* docling: an inline group of four texts, two of them bold */
    CHECK(b && b->kind == UX_GROUP && !strcmp(b->text.p, "group"));
    b = nth(&d, 2);
    CHECK(b && !strcmp(b->text.p, "y ") && b->n_spans == 1 && (b->spans[0].fmt & UX_F_BOLD));
    b = nth(&d, 4);
    CHECK(b && !strcmp(b->text.p, "w") && b->n_spans == 1 && b->spans[0].href.n == 12);
    ux_doc_free(&d);
}

int main(void)
{
    test_utf8();
    test_utf16();
    test_charsets();
    test_json();
    test_sha256();
    test_arena();
    test_detect();
    test_zip_inflate();
    test_xml();
    test_crypto();
    test_codepage();
    test_mail();
    test_rich();
    test_pdf();
    test_md();
    test_html();
    test_csv_txt();
    test_serializers();
    if (failures) {
        fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
