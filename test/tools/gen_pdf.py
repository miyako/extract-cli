#!/usr/bin/env python3
"""Write the PDF samples of test/corpus by hand (no PDF library needed,
except pypdf for the encrypted copy).

  report.pdf      classic xref table, Helvetica/Times (standard 14, no
                  /Widths), title, headings, bullets, numbered list, a
                  two-column page, footers with page numbers, an image
  compressed.pdf  PDF 1.5: xref stream, object stream, FlateDecode, a
                  Type0 Identity-H font with a ToUnicode CMap, a
                  hyphenated line break
  encrypted.pdf   compressed.pdf under RC4-128, user password "secret"

usage: python3 test/tools/gen_pdf.py test/corpus
"""
import os
import sys
import zlib


def esc(s):
    return s.replace("\\", "\\\\").replace("(", "\\(").replace(")", "\\)")


class Page:
    def __init__(self):
        self.ops = []

    def text(self, x, y, font, size, s):
        self.ops.append("BT /%s %g Tf %g %g Td (%s) Tj ET" % (font, size, x, y, esc(s)))

    def image(self, x, y, w, h):
        self.ops.append("q %g 0 0 %g %g %g cm /Im1 Do Q" % (w, h, x, y))

    def data(self):
        return "\n".join(self.ops).encode("latin-1")


def classic(objs, root):
    """objs: list of bytes bodies, object n = index + 1"""
    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offs = []
    for i, body in enumerate(objs):
        offs.append(len(out))
        out += b"%d 0 obj\n" % (i + 1) + body + b"\nendobj\n"
    x = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objs) + 1)
    for o in offs:
        out += b"%010d 00000 n \n" % o
    out += b"trailer\n<< /Size %d /Root %d 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objs) + 1, root, x)
    return bytes(out)


def stream(data, extra=b"", compress=False):
    if compress:
        data = zlib.compress(data)
        extra += b" /Filter /FlateDecode"
    return b"<< /Length %d%s >>\nstream\n" % (len(data), extra) + data + b"\nendstream"


def report():
    W = 612
    pages = [Page(), Page(), Page()]
    p = pages[0]
    p.text(72, 720, "F2", 22, "Quarterly Report")
    p.text(72, 680, "F2", 14, "1 Introduction")
    y = 660
    for line in ["This report summarises the quarter. Revenue grew in every",
                 "region, and costs stayed flat. The sections below give the",
                 "details by region and product line."]:
        p.text(72, y, "F1", 11, line)
        y -= 14
    y -= 10
    for line in ["A second paragraph follows after a blank line, with",
                 "special characters: 5 < 6 & snake_case."]:
        p.text(72, y, "F1", 11, line)
        y -= 14
    y -= 10
    p.text(72, y, "F2", 14, "2 Highlights"); y -= 22
    for item in ["North grew by 12 percent", "South opened two offices"]:
        p.text(72, y, "F1", 11, "\x95 " + item); y -= 14
    y -= 8
    for n, item in enumerate(["Hire staff", "Ship the product"], 1):
        p.text(72, y, "F1", 11, "%d. %s" % (n, item)); y -= 14
    p.image(72, y - 130, 200, 120)
    # page 2: two columns
    p = pages[1]
    p.text(72, 720, "F2", 14, "3 Regions")
    left = ["The left column talks about", "the northern region and its", "customers in some detail."]
    right = ["The right column covers the", "southern region, which is", "read after the left one."]
    for i, (a, b) in enumerate(zip(left, right)):
        p.text(72, 690 - 14 * i, "F3", 11, a)
        p.text(330, 690 - 14 * i, "F3", 11, b)
    p = pages[2]
    p.text(72, 720, "F2", 14, "4 Outlook")
    p.text(72, 700, "F1", 11, "Next quarter looks similar.")
    for i, pg in enumerate(pages, 1):  # running footer + page number
        pg.text(72, 40, "F1", 9, "ACME Corp confidential")
        pg.text(W - 90, 40, "F1", 9, "%d" % i)

    objs = [None] * 4
    objs[0] = b"<< /Type /Catalog /Pages 2 0 R >>"
    fonts = b"<< /F1 4 0 R /F2 5 0 R /F3 6 0 R >>"
    objs[2] = b"<< /Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray " \
              b"/BitsPerComponent 8 /Length 4 >>\nstream\n\x00\xff\xff\x00\nendstream"
    objs[2] = None
    objs = [b"<< /Type /Catalog /Pages 2 0 R >>", None,
            b"<< /Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray "
            b"/BitsPerComponent 8 /Length 4 >>\nstream\n\x00\xff\xff\x00\nendstream",
            b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
            b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold /Encoding /WinAnsiEncoding >>",
            b"<< /Type /Font /Subtype /Type1 /BaseFont /Times-Roman >>"]
    kids = []
    for pg in pages:
        objs.append(stream(pg.data()))
        cnum = len(objs)
        objs.append(b"<< /Type /Page /Parent 2 0 R /Contents %d 0 R >>" % cnum)
        kids.append(len(objs))
    objs[1] = (b"<< /Type /Pages /Count %d /MediaBox [0 0 612 792] /Resources << /Font %s "
               b"/XObject << /Im1 3 0 R >> >> /Kids [%s] >>"
               % (len(kids), fonts, b" ".join(b"%d 0 R" % k for k in kids)))
    return classic(objs, 1)


def compressed():
    # Type0 font: two-byte glyph ids 1.. mapped to text through ToUnicode
    text_lines = ["Compressed objects", "Text through a ToUnicode map: café, naïve,",
                  "and a hyphen-", "ated word across lines."]
    chars = sorted(set("".join(text_lines)))
    gid = {c: i + 1 for i, c in enumerate(chars)}

    def enc(s):
        return "<" + "".join("%04X" % gid[c] for c in s) + ">"

    ops = ["BT /F1 18 Tf 72 720 Td %s Tj ET" % enc(text_lines[0])]
    y = 690
    for s in text_lines[1:]:
        ops.append("BT /F1 11 Tf 72 %d Td %s Tj ET" % (y, enc(s)))
        y -= 14
    content = "\n".join(ops).encode()
    cmap = ["/CIDInit /ProcSet findresource begin 12 dict begin begincmap",
            "/CMapName /Test-UCS def 1 begincodespacerange <0000> <FFFF> endcodespacerange",
            "%d beginbfchar" % len(chars)]
    for c in chars:
        cmap.append("<%04X> <%04X>" % (gid[c], ord(c)))
    cmap += ["endbfchar endcmap CMapName currentdict /CMap defineresource pop end end"]
    cmap = "\n".join(cmap).encode()
    widths = b"[1 [" + b" ".join(b"500" for _ in chars) + b"]]"
    # objects: 1 catalog, 2 pages, 3 page, 4 content, 5 font, 6 cidfont, 7 tounicode, 8 objstm, 9 xref
    inobjstm = {
        1: b"<< /Type /Catalog /Pages 2 0 R >>",
        2: b"<< /Type /Pages /Count 1 /Kids [3 0 R] >>",
        3: b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R "
           b"/Resources << /Font << /F1 5 0 R >> >> >>",
        5: b"<< /Type /Font /Subtype /Type0 /BaseFont /TestSans /Encoding /Identity-H "
           b"/DescendantFonts [6 0 R] /ToUnicode 7 0 R >>",
        6: b"<< /Type /Font /Subtype /CIDFontType2 /BaseFont /TestSans /CIDSystemInfo "
           b"<< /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> /DW 500 /W " + widths + b" >>",
    }
    header, body = b"", b""
    for num, data in inobjstm.items():
        header += b"%d %d " % (num, len(body))
        body += data + b"\n"
    objstm = header + body
    out = bytearray(b"%PDF-1.5\n%\xe2\xe3\xcf\xd3\n")
    offs = {}
    offs[4] = len(out)
    out += b"4 0 obj\n" + stream(content, compress=True) + b"\nendobj\n"
    offs[7] = len(out)
    out += b"7 0 obj\n" + stream(cmap, compress=True) + b"\nendobj\n"
    offs[8] = len(out)
    out += b"8 0 obj\n" + stream(objstm, b" /Type /ObjStm /N %d /First %d" % (len(inobjstm), len(header)),
                                 compress=True) + b"\nendobj\n"
    xoff = len(out)
    rows = [(0, 0, 255)]
    idx = {n: i for i, n in enumerate(inobjstm)}
    for n in range(1, 10):
        if n in inobjstm:
            rows.append((2, 8, idx[n]))
        elif n in offs:
            rows.append((1, offs[n], 0))
        else:
            rows.append((1, xoff, 0))  # the xref stream itself
    xdata = b"".join(bytes([t]) + o.to_bytes(4, "big") + bytes([g]) for t, o, g in rows)
    out += b"9 0 obj\n" + stream(xdata, b" /Type /XRef /Size 10 /W [1 4 1] /Root 1 0 R"
                                 b" /ID [<0123456789ABCDEF0123456789ABCDEF> <0123456789ABCDEF0123456789ABCDEF>]",
                                 compress=True) + b"\nendobj\n"
    out += b"startxref\n%d\n%%%%EOF\n" % xoff
    return bytes(out)


def main():
    d = sys.argv[1]
    open(os.path.join(d, "report.pdf"), "wb").write(report())
    open(os.path.join(d, "compressed.pdf"), "wb").write(compressed())
    try:
        import pypdf
        r = pypdf.PdfReader(os.path.join(d, "compressed.pdf"))
        w = pypdf.PdfWriter(clone_from=r)
        w.encrypt(user_password="secret", owner_password="owner-secret", algorithm="RC4-128")
        # a fixed /ID keeps the encrypted bytes reproducible
        w.write(os.path.join(d, "encrypted.pdf"))
    except ImportError:
        print("pypdf not installed: encrypted.pdf not regenerated", file=sys.stderr)


main()
