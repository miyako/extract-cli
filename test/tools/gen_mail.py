#!/usr/bin/env python3
"""Write the e-mail samples of test/corpus.

  msg_html.msg     Unicode properties, a Japanese subject and sender, To,
                   Cc and Bcc recipients, an HTML-only body (UTF-8)
  msg_cp932.msg    8-bit properties in codepage 932, transport headers
                   whose From line is an ISO-2022-JP encoded word
  msg_rtf.msg      only a compressed RTF body (LZFu)
  msg_rtfhtml.msg  an HTML body encapsulated in compressed RTF (\\fromhtml)
  mail_multipart.eml  multipart/mixed: alternative plain (quoted-printable)
                   and HTML parts, an attachment, encoded-word headers,
                   groups and comments in the address lists
  mail_html.eml    an HTML-only body, base64 in ISO-8859-1
  mail_jis.eml     ISO-2022-JP subject and body
  mail_flowed.eml  format=flowed; delsp=yes
  page.mhtml       a saved web page (multipart/related)

usage: python3 test/tools/gen_mail.py test/corpus
"""
import base64
import os
import quopri
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cfbwrite  # noqa: E402

# ---------------------------------------------------------------- msg

PT_LONG, PT_BOOL, PT_TIME, PT_STR8, PT_UNI, PT_BIN = 0x0003, 0x000B, 0x0040, 0x001E, 0x001F, 0x0102


def filetime(y, mo, d, h, mi, s):
    import datetime
    t = datetime.datetime(y, mo, d, h, mi, s, tzinfo=datetime.timezone.utc)
    return int((t.timestamp() + 11644473600) * 10000000)


def props_storage(props, header):
    """props: list of (id, type, value). Returns {stream name: bytes}."""
    out = {}
    entries = b""
    for pid, ptype, val in props:
        tag = (pid << 16) | ptype
        if ptype in (PT_STR8, PT_UNI, PT_BIN):
            if ptype == PT_UNI:
                data = val.encode("utf-16le")
            else:
                data = val
            out["__substg1.0_%04X%04X" % (pid, ptype)] = data
            size = len(data) + (2 if ptype == PT_UNI else 1 if ptype == PT_STR8 else 0)
            entries += struct.pack("<IIII", tag, 6, size, 0)
        elif ptype == PT_TIME:
            entries += struct.pack("<IIQ", tag, 6, val)
        else:
            entries += struct.pack("<IIII", tag, 6, val, 0)
    out["__properties_version1.0"] = header + entries
    return out


def msg(props, recips=(), attachments=()):
    tree = props_storage(props, struct.pack("<8xIIII8x", len(recips), len(attachments), len(recips), len(attachments)))
    tree["__nameid_version1.0"] = {"__substg1.0_00020102": b"", "__substg1.0_00030102": b"",
                                   "__substg1.0_00040102": b""}
    for i, r in enumerate(recips):
        tree["__recip_version1.0_#%08X" % i] = props_storage(r, b"\0" * 8)
    for i, a in enumerate(attachments):
        tree["__attach_version1.0_#%08X" % i] = props_storage(a, b"\0" * 8)
    return cfbwrite.write(tree)


def recip(name, addr, rtype, uni=True, cp="utf-16le"):
    t = PT_UNI if uni else PT_STR8
    enc = (lambda s: s) if uni else (lambda s: s.encode(cp))
    return [(0x3001, t, enc(name)), (0x3003, t, enc(addr)), (0x3002, t, enc("SMTP")),
            (0x39FE, t, enc(addr)), (0x0C15, PT_LONG, rtype)]


def lzfu(rtf):
    """Compressed RTF: literals only, then the end marker."""
    out = bytearray()
    toks = list(rtf) + [None]
    wp = 207  # length of the dictionary prime
    for g in range(0, len(toks), 8):
        group = toks[g:g + 8]
        flags = 0
        body = bytearray()
        for k, t in enumerate(group):
            if t is None:
                flags |= 1 << k
                body += struct.pack(">H", (wp & 0xFFF) << 4)
            else:
                body.append(t)
                wp += 1
        out.append(flags)
        out += body
    crc = zlib.crc32(bytes(out), 0xFFFFFFFF) ^ 0xFFFFFFFF
    return struct.pack("<IIII", len(out) + 12, len(rtf), 0x75465A4C, crc) + bytes(out)


HTML_BODY = """<html><head><meta charset="utf-8"><title>ignored</title></head><body>
<h1>Q3 review</h1>
<p>Hello <b>Bob</b>, the meeting moves to <i>Friday</i> &amp; room 5.</p>
<ul><li>Agenda: budget</li><li>Notes: snake_case names</li></ul>
<table><tr><th>Item</th><th>Owner</th></tr><tr><td>Slides</td><td>Ann</td></tr></table>
<p>よろしくお願いします。</p>
</body></html>"""


def msg_html():
    p = [(0x0037, PT_UNI, "会議のお知らせ – Q3 review"),
         (0x0C1A, PT_UNI, "山田 太郎"), (0x0C1F, PT_UNI, "taro@example.jp"), (0x0C1E, PT_UNI, "SMTP"),
         (0x5D01, PT_UNI, "taro@example.jp"), (0x0042, PT_UNI, "山田 太郎"),
         (0x0039, PT_TIME, filetime(2026, 6, 2, 1, 30, 0)), (0x3FDE, PT_LONG, 65001),
         (0x1013, PT_BIN, HTML_BODY.encode("utf-8")), (0x001A, PT_UNI, "IPM.Note")]
    r = [recip("Bob Example", "bob@example.com", 1), recip("Smith, Ann", "ann@example.com", 1),
         recip("Carol", "carol@example.com", 2), recip("Dave", "dave@example.com", 3)]
    a = [[(0x3707, PT_UNI, "agenda.txt"), (0x370E, PT_UNI, "text/plain"), (0x3705, PT_LONG, 1),
          (0x3701, PT_BIN, b"agenda body that must not appear")]]
    return msg(p, r, a)


def msg_cp932():
    j = lambda s: s.encode("cp932")  # noqa: E731
    subj = "予定表の送付"
    hdrs = ("Received: from mx.example.jp\r\nFrom: =?ISO-2022-JP?B?%s?= <hanako@example.jp>\r\n"
            "Subject: x\r\nMIME-Version: 1.0\r\n\r\n") % base64.b64encode("佐藤 花子".encode("iso-2022-jp")).decode()
    body = "各位\r\n\r\n来週の予定表を送ります。\r\nご確認ください。\r\n\r\n佐藤"
    p = [(0x0037, PT_STR8, j(subj)), (0x0C1A, PT_STR8, j("佐藤 花子")), (0x0C1F, PT_STR8, b"hanako@example.jp"),
         (0x007D, PT_STR8, hdrs.encode("ascii")), (0x3FFD, PT_LONG, 932), (0x3FDE, PT_LONG, 932),
         (0x0039, PT_TIME, filetime(2026, 6, 3, 23, 5, 9)), (0x1000, PT_STR8, j(body) + b"\0")]
    r = [recip("鈴木 一郎", "ichiro@example.jp", 1, uni=False, cp="cp932")]
    return msg(p, r)


RTF_BODY = (rb"{\rtf1\ansi\ansicpg1252\deff0{\fonttbl{\f0\fswiss Arial;}}"
            rb"{\colortbl;\red0\green0\blue0;}\f0\fs20 Hello from RTF.\par\par "
            rb"A second paragraph with caf\'e9 and \b bold\b0  text.\par}")


RTF_HTML = (rb"{\rtf1\ansi\ansicpg1252\fromhtml1 \deff0{\fonttbl{\f0\fswiss Arial;}}"
            rb"{\*\htmltag19 <html>}{\*\htmltag34 <head>}{\*\htmltag161 <title>}T{\*\htmltag169 </title>}"
            rb"{\*\htmltag41 </head>}{\*\htmltag50 <body>}\htmlrtf {\f0\htmlrtf0 "
            rb"{\*\htmltag64 <h2>}Status update{\*\htmltag72 </h2>}\htmlrtf\par\htmlrtf0 "
            rb"{\*\htmltag64 <p>}Caf\'e9 is open\htmlrtf\par\htmlrtf0  today.{\*\htmltag72 </p>}"
            rb"{\*\htmltag64 <ul>}{\*\htmltag64 <li>}One{\*\htmltag72 </li>}"
            rb"{\*\htmltag64 <li>}Two{\*\htmltag72 </li>}{\*\htmltag72 </ul>}"
            rb"\htmlrtf }\htmlrtf0 {\*\htmltag58 </body>}{\*\htmltag27 </html>}}")


def msg_rtfhtml():
    p = [(0x0037, PT_UNI, "HTML in RTF"), (0x0C1A, PT_UNI, "Alice Example"), (0x0C1F, PT_UNI, "alice@example.com"),
         (0x0039, PT_TIME, filetime(2026, 5, 21, 8, 0, 0)), (0x1009, PT_BIN, lzfu(RTF_HTML))]
    return msg(p, [recip("Bob Example", "bob@example.com", 1)])


def msg_rtf():
    p = [(0x0037, PT_UNI, "RTF only"), (0x0C1A, PT_UNI, "Alice Example"), (0x0C1F, PT_UNI, "alice@example.com"),
         (0x0039, PT_TIME, filetime(2026, 5, 20, 10, 30, 0)), (0x1009, PT_BIN, lzfu(RTF_BODY))]
    return msg(p, [recip("Bob Example", "bob@example.com", 1)])


# ---------------------------------------------------------------- eml

def qp(s):
    return quopri.encodestring(s.encode("utf-8")).decode("ascii")


def b64_lines(b):
    e = base64.b64encode(b).decode()
    return "\n".join(e[i:i + 76] for i in range(0, len(e), 76))


def mail_multipart():
    plain = ("Bonjour Bob,\n\nVoici le résumé de la réunion. Les décisions sont listées ci-dessous et "
             "les actions suivront demain.\n\n-- \nAnna")
    html = "<p>Bonjour <b>Bob</b>,</p><p>Voici le résumé.</p>"
    subj = "=?UTF-8?B?%s?=" % base64.b64encode("Résumé et suivi".encode()).decode()
    return ("From: =?utf-8?Q?M=C3=BCller=2C_Anna?= <anna@example.de>\n"
            "To: Bob Example <bob@example.com>, carol@example.com (Carol C)\n"
            "Cc: Team: dave@example.com, Erin <erin@example.com>;\n"
            "Subject: %s\n"
            "Date: Thu, 21 May 2026 09:15:00 +0900\n"
            "Message-ID: <abc@example.de>\n"
            "MIME-Version: 1.0\n"
            "Content-Type: multipart/mixed; boundary=\"mix\"\n\n"
            "This is a multi-part message in MIME format.\n"
            "--mix\nContent-Type: multipart/alternative; boundary=\"alt\"\n\n"
            "--alt\nContent-Type: text/plain; charset=utf-8\nContent-Transfer-Encoding: quoted-printable\n\n%s\n"
            "--alt\nContent-Type: text/html; charset=utf-8\nContent-Transfer-Encoding: quoted-printable\n\n%s\n"
            "--alt--\n"
            "--mix\nContent-Type: application/pdf; name=\"report.pdf\"\n"
            "Content-Disposition: attachment; filename=\"report.pdf\"\nContent-Transfer-Encoding: base64\n\n%s\n"
            "--mix--\n") % (subj, qp(plain), qp(html), b64_lines(b"%PDF-1.4 secret attachment text"))


def mail_html():
    html = ("<html><body><h2>Newsletter</h2><p>Caf\xe9 &amp; cr\xe8me</p>"
            "<ol><li>First</li><li>Second</li></ol><p>See my_file.txt &lt;soon&gt;.</p></body></html>")
    return ("From: news@example.org\nTo: reader@example.com\nSubject: Newsletter\n"
            "Date: Mon, 01 Jun 2026 18:00:00 -0400\nMIME-Version: 1.0\n"
            "Content-Type: text/html; charset=\"iso-8859-1\"\nContent-Transfer-Encoding: base64\n\n%s\n"
            ) % b64_lines(html.encode("latin-1"))


def mail_jis():
    subj = "=?ISO-2022-JP?B?%s?=" % base64.b64encode("会議の件".encode("iso-2022-jp")).decode()
    body = "田中様\n\n明日の会議は10時からです。\nよろしくお願いします。\n"
    return ("From: =?ISO-2022-JP?B?%s?= <sato@example.jp>\nTo: tanaka@example.jp\nSubject: %s\n"
            "Date: Tue, 2 Jun 2026 08:00:00 +0900\nMIME-Version: 1.0\n"
            "Content-Type: text/plain; charset=ISO-2022-JP\nContent-Transfer-Encoding: 7bit\n\n"
            ) % (base64.b64encode("佐藤".encode("iso-2022-jp")).decode(), subj) + body.encode("iso-2022-jp").decode("ascii")


def mail_flowed():
    body = ("This is a long line that was soft \r\nwrapped by the client.\r\n\r\n"
            "> quoted text that also \r\n> flows on.\r\n\r\n-- \r\nSig")
    return ("From: Flow <flow@example.com>\r\nTo: you@example.com\r\nSubject: Flowed\r\n"
            "Date: Wed, 3 Jun 2026 12:00:00 +0000\r\nMIME-Version: 1.0\r\n"
            "Content-Type: text/plain; charset=utf-8; format=flowed; delsp=no\r\n\r\n" + body)


def page_mhtml():
    html = ("<!DOCTYPE html><html><head><meta charset=\"windows-1252\"><title>Saved page</title></head>"
            "<body><h1>Saved \x93page\x94</h1><p>Text with an image: <img src=\"cid:img1\"></p>"
            "<ul><li>one</li><li>two</li></ul></body></html>")
    return ("From: <Saved by Blink>\nSnapshot-Content-Location: https://example.com/\nSubject: Saved page\n"
            "Date: Wed, 1 Jul 2026 14:03:05 +0200\nMIME-Version: 1.0\n"
            "Content-Type: multipart/related;\n\ttype=\"text/html\";\n\tboundary=\"----B\"\n\n\n"
            "------B\nContent-Type: text/html\nContent-Transfer-Encoding: quoted-printable\n"
            "Content-Location: https://example.com/\n\n%s\n"
            "------B\nContent-Type: image/png\nContent-Transfer-Encoding: base64\nContent-ID: <img1>\n\n"
            "iVBORw0KGgo=\n------B--\n") % quopri.encodestring(html.encode("latin-1")).decode("ascii")


def main():
    d = sys.argv[1]
    for name, data in (("msg_html.msg", msg_html()), ("msg_cp932.msg", msg_cp932()), ("msg_rtf.msg", msg_rtf()), ("msg_rtfhtml.msg", msg_rtfhtml())):
        open(os.path.join(d, name), "wb").write(data)
    for name, text in (("mail_multipart.eml", mail_multipart()), ("mail_html.eml", mail_html()),
                       ("mail_jis.eml", mail_jis()), ("mail_flowed.eml", mail_flowed()),
                       ("page.mhtml", page_mhtml())):
        open(os.path.join(d, name), "wb").write(text.encode("latin-1"))


main()
