#!/usr/bin/env python3
"""Write the legacy Office samples.

  test/corpus/report.doc, sales.xls, deck.ppt
      LibreOffice conversions of the OOXML samples (soffice must be on PATH)
  test/corpus/cyrillic95.xls
      a hand-written Excel 5/95 (BIFF5) workbook, codepage 1251
  test/data/encrypted.doc, encrypted.xls, encrypted.ppt
      copies of the samples with their encryption markers set (FIB
      fEncrypted, a FILEPASS record, the encrypted Current User token):
      enough to test that each parser reports E_PASSWORD

usage: python3 test/tools/gen_legacy.py test/corpus test/data
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ENDOFCHAIN, FREESECT, FATSECT = 0xFFFFFFFE, 0xFFFFFFFF, 0xFFFFFFFD


def cfb(streams):
    """Minimal compound file: 512-byte sectors, streams padded to 4096 bytes
    so the mini stream is never needed. streams: list of (name, bytes)."""
    sectors = []  # list of 512-byte blocks after the header
    fat = []
    starts = []
    for _, data in streams:
        data = data + b"\0" * (max(4096, (len(data) + 511) // 512 * 512) - len(data))
        start = len(sectors)
        n = len(data) // 512
        for i in range(n):
            sectors.append(data[512 * i:512 * i + 512])
            fat.append(start + i + 1 if i + 1 < n else ENDOFCHAIN)
        starts.append(start)
    # directory: root + one entry per stream, a right-leaning chain
    def entry(name, typ, left, right, child, start, size):
        n = (name + "\0").encode("utf-16le")
        return (n + b"\0" * (64 - len(n)) + struct.pack("<HBB", len(n), typ, 1) +
                struct.pack("<III", left, right, child) + b"\0" * 16 + b"\0" * 4 + b"\0" * 16 +
                struct.pack("<III", start, size, 0))
    ents = [entry("Root Entry", 5, FREESECT, FREESECT, 1 if streams else FREESECT, ENDOFCHAIN, 0)]
    for i, (name, data) in enumerate(streams):
        right = i + 2 if i + 1 < len(streams) else FREESECT
        ents.append(entry(name, 2, FREESECT, right, FREESECT, starts[i], len(data)))
    while len(ents) % 4:
        ents.append(b"\0" * 64 + struct.pack("<HBB", 0, 0, 0) + struct.pack("<III", FREESECT, FREESECT, FREESECT) + b"\0" * 52)
    dir_start = len(sectors)
    dirdata = b"".join(ents)
    for i in range(len(dirdata) // 512):
        sectors.append(dirdata[512 * i:512 * i + 512])
        fat.append(dir_start + i + 1 if i + 1 < len(dirdata) // 512 else ENDOFCHAIN)
    fat_start = len(sectors)
    nfat = (len(fat) + 1 + 127) // 128
    fat += [FATSECT] * nfat
    fat += [FREESECT] * (nfat * 128 - len(fat))
    for i in range(nfat):
        sectors.append(struct.pack("<128I", *fat[128 * i:128 * i + 128]))
    difat = [fat_start + i for i in range(nfat)] + [FREESECT] * (109 - nfat)
    hdr = (b"\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1" + b"\0" * 16 + struct.pack("<HHHHH", 0x3E, 3, 0xFFFE, 9, 6) +
           b"\0" * 6 + struct.pack("<IIIIIIIII", 0, nfat, dir_start, 0, 4096, ENDOFCHAIN, 0, ENDOFCHAIN, 0) +
           struct.pack("<109I", *difat))
    return hdr + b"".join(sectors)


def rec(t, data):
    return struct.pack("<HH", t, len(data)) + data


def biff5():
    cp = "cp1251"
    def label(r, c, s):
        b = s.encode(cp)
        return rec(0x0204, struct.pack("<HHHH", r, c, 0, len(b)) + b)
    def number(r, c, v):
        return rec(0x0203, struct.pack("<HHHd", r, c, 0, v))
    def rk(r, c, i):
        return rec(0x027E, struct.pack("<HHHI", r, c, 0, (i << 2) | 2))
    sheet = (rec(0x0809, struct.pack("<HHHH", 0x0500, 0x0010, 0x0DBB, 0x07CC)) +
             label(0, 0, "Город") + label(0, 1, "Население") +
             label(1, 0, "Москва") + rk(1, 1, 13010112) +
             label(2, 0, "Санкт-Петербург") + number(2, 1, 5601911.5) +
             rec(0x000A, b""))
    name = "Города".encode(cp)
    def globals_(off):
        return (rec(0x0809, struct.pack("<HHHH", 0x0500, 0x0005, 0x0DBB, 0x07CC)) +
                rec(0x0042, struct.pack("<H", 1251)) +
                rec(0x0022, struct.pack("<H", 0)) +
                rec(0x0085, struct.pack("<IHB", off, 0, len(name)) + name) +
                rec(0x000A, b""))
    g = globals_(0)
    g = globals_(len(g))
    return cfb([("Book", g + sheet)])


def soffice(src, fmt, outdir):
    subprocess.run(["soffice", "--headless", "--convert-to", fmt, "--outdir", outdir, src],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=300)


def patch_stream(src, dst, name, pos, new):
    """Copy src to dst with bytes of stream `name` overwritten at pos."""
    import olefile
    shutil.copy(src, dst)
    ole = olefile.OleFileIO(dst, write_mode=True)
    data = bytearray(ole.openstream(name).read())
    data[pos:pos + len(new)] = new
    ole.write_stream(name, bytes(data))
    ole.close()


def main():
    corpus, tdata = sys.argv[1], sys.argv[2]
    with tempfile.TemporaryDirectory() as tmp:
        soffice(os.path.join(corpus, "report.docx"), "doc", tmp)
        soffice(os.path.join(corpus, "sales.xlsx"), "xls", tmp)
        soffice(os.path.join(corpus, "deck.pptx"), "ppt", tmp)
        for f in ("report.doc", "sales.xls", "deck.ppt"):
            shutil.copy(os.path.join(tmp, f), os.path.join(corpus, f))
    open(os.path.join(corpus, "cyrillic95.xls"), "wb").write(biff5())

    import olefile
    # doc: FIB flags at 0x0A, bit 0x0100 fEncrypted
    src = os.path.join(corpus, "report.doc")
    wd = olefile.OleFileIO(src).openstream("WordDocument").read()
    flags = struct.unpack("<H", wd[0x0A:0x0C])[0] | 0x0100
    patch_stream(src, os.path.join(tdata, "encrypted.doc"), "WordDocument", 0x0A, struct.pack("<H", flags))
    # xls: turn the first WINDOW1 (0x003D) record of the globals into FILEPASS
    src = os.path.join(corpus, "sales.xls")
    wb = olefile.OleFileIO(src).openstream("Workbook").read()
    p = 0
    while p + 4 <= len(wb):
        t, n = struct.unpack_from("<HH", wb, p)
        if t == 0x003D:
            break
        p += 4 + n
    patch_stream(src, os.path.join(tdata, "encrypted.xls"), "Workbook", p, struct.pack("<H", 0x002F))
    # ppt: Current User headerToken (offset 12) = encrypted
    patch_stream(os.path.join(corpus, "deck.ppt"), os.path.join(tdata, "encrypted.ppt"), "Current User", 12,
                 struct.pack("<I", 0xF3D1C4DF))


main()
