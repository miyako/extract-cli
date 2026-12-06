"""Small compound file (MS-CFB) writer for test samples: version 3,
512-byte sectors, streams under 4096 bytes in the mini stream, nested
storages. A storage is a dict {name: bytes | dict}."""
import struct

ENDOFCHAIN, FREESECT, FATSECT, NOSTREAM = 0xFFFFFFFE, 0xFFFFFFFF, 0xFFFFFFFD, 0xFFFFFFFF


def _key(name):
    # CFB order: shorter names first, then upper-case comparison
    return (len(name), name.upper())


def write(tree):
    entries = []  # [name, type, data, children(list of idx)]

    def add(name, node):
        idx = len(entries)
        if isinstance(node, dict):
            entries.append([name, 1, None, []])
            kids = [add(k, v) for k, v in sorted(node.items(), key=lambda kv: _key(kv[0]))]
            entries[idx][3] = kids
        else:
            entries.append([name, 2, bytes(node), []])
        return idx

    root = add("Root Entry", tree)
    entries[root][1] = 5

    # mini stream and regular streams
    mini = bytearray()
    minifat = []
    sectors = []
    fat = []
    start = {}
    for i, e in enumerate(entries):
        if e[1] != 2:
            continue
        data = e[2]
        if len(data) < 4096:
            if not data:
                start[i] = ENDOFCHAIN
                continue
            s = len(mini) // 64
            n = (len(data) + 63) // 64
            mini += data + b"\0" * (n * 64 - len(data))
            for k in range(n):
                minifat.append(s + k + 1 if k + 1 < n else ENDOFCHAIN)
            start[i] = s
        else:
            s = len(sectors)
            n = (len(data) + 511) // 512
            padded = data + b"\0" * (n * 512 - len(data))
            for k in range(n):
                sectors.append(padded[512 * k:512 * k + 512])
                fat.append(s + k + 1 if k + 1 < n else ENDOFCHAIN)
            start[i] = s

    def chain(blob):
        if not blob:
            return ENDOFCHAIN
        s = len(sectors)
        n = (len(blob) + 511) // 512
        padded = bytes(blob) + b"\0" * (n * 512 - len(blob))
        for k in range(n):
            sectors.append(padded[512 * k:512 * k + 512])
            fat.append(s + k + 1 if k + 1 < n else ENDOFCHAIN)
        return s

    mini_start = chain(mini)
    minifat_blob = struct.pack("<%dI" % len(minifat), *minifat) if minifat else b""
    if minifat_blob:
        minifat_blob += struct.pack("<I", FREESECT) * ((512 - len(minifat_blob) % 512) % 512 // 4)
    minifat_start = chain(minifat_blob)
    n_minifat = len(minifat_blob) // 512

    # directory: each storage's children as a right-leaning chain
    left = [NOSTREAM] * len(entries)
    right = [NOSTREAM] * len(entries)
    child = [NOSTREAM] * len(entries)
    for i, e in enumerate(entries):
        kids = e[3]
        if kids:
            child[i] = kids[0]
            for a, b in zip(kids, kids[1:]):
                right[a] = b
    dirblob = bytearray()
    for i, e in enumerate(entries):
        nm = (e[0] + "\0").encode("utf-16le")
        if e[1] == 5:
            st, size = mini_start, len(mini)
        elif e[1] == 2:
            st, size = start[i], len(e[2])
        else:
            st, size = 0, 0
        dirblob += (nm + b"\0" * (64 - len(nm)) + struct.pack("<HBB", len(nm), e[1], 1) +
                    struct.pack("<III", left[i], right[i], child[i]) + b"\0" * 16 + b"\0" * 4 +
                    b"\0" * 16 + struct.pack("<III", st, size, 0))
    while len(dirblob) % 512:
        dirblob += b"\0" * 64 + struct.pack("<HBB", 0, 0, 0) + struct.pack("<III", NOSTREAM, NOSTREAM, NOSTREAM) + b"\0" * 52
    dir_start = chain(dirblob)

    # FAT sectors (they describe themselves too)
    nfat = 1
    while (len(fat) + nfat + 127) // 128 > nfat:
        nfat += 1
    fat_start = len(sectors)
    fat += [FATSECT] * nfat
    fat += [FREESECT] * (nfat * 128 - len(fat))
    for k in range(nfat):
        sectors.append(struct.pack("<128I", *fat[128 * k:128 * k + 128]))
    assert nfat <= 109
    difat = [fat_start + k for k in range(nfat)] + [FREESECT] * (109 - nfat)
    hdr = (b"\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1" + b"\0" * 16 + struct.pack("<HHHHH", 0x3E, 3, 0xFFFE, 9, 6) +
           b"\0" * 6 + struct.pack("<IIIIIIIII", 0, nfat, dir_start, 0, 4096, minifat_start, n_minifat,
                                   ENDOFCHAIN, 0) + struct.pack("<109I", *difat))
    return hdr + b"".join(sectors)
