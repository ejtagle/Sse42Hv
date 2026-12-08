#!/usr/bin/env python3
"""Dump MMTool 3.26 resources: menu bar, dialogs (with item captions), string table.

All resource strings in this binary are UTF-16LE.  Parsers are written to the
Win32 structures:
  MENU     : WORD wVersion, WORD cbHeaderSize, then RT_MENUITEMTEMPLATE items
  DIALOG   : DLGTEMPLATE + DLGITEMTEMPLATE
  STRING   : 16 x {WORD len, WCHAR[len]}
"""
import os
import struct

PATH = os.environ.get("MMTOOL326", r"C:\bios\tt\MMTOOL326.exe")
d = open(PATH, "rb").read()

e_lfanew = struct.unpack_from("<I", d, 0x3C)[0]
coff = e_lfanew + 4
nsec = struct.unpack_from("<H", d, coff + 2)[0]
szopt = struct.unpack_from("<H", d, coff + 16)[0]
opt = coff + 20
sec = opt + szopt
sections = []
for i in range(nsec):
    o = sec + i * 40
    nm = d[o:o + 8].rstrip(b"\0").decode()
    vsz, va, rsz, rptr = struct.unpack_from("<IIII", d, o + 8)
    sections.append((nm, va, vsz, rptr, rsz))


def r2o(rva):
    for nm, va, vsz, rptr, rsz in sections:
        if va <= rva < va + max(vsz, rsz):
            return rptr + (rva - va)
    return None


rsrc_rva = struct.unpack_from("<I", d, opt + 96 + 2 * 8)[0]
base = r2o(rsrc_rva)


def entries(off):
    nnamed, nid = struct.unpack_from("<HH", d, base + off + 12)
    p = base + off + 16
    for i in range(nnamed + nid):
        name, ptr = struct.unpack_from("<II", d, p + i * 8)
        yield name, bool(ptr & 0x80000000), ptr & 0x7FFFFFFF


def wstr(blob, p):
    """read a NUL-terminated UTF-16LE string, return (text, new_offset)"""
    e = p
    while e + 1 < len(blob) and blob[e:e + 2] != b"\0\0":
        e += 2
    return blob[p:e].decode("utf-16le", "replace"), e + 2


TYPE_NAMES = {4: "MENU", 5: "DIALOG", 6: "STRING", 3: "ICON", 2: "BITMAP",
              14: "GROUP_ICON", 16: "VERSION", 24: "MANIFEST", 9: "ACCEL"}
by_type = {}
for tid, isdir, toff in entries(0):
    if not isdir:
        continue
    for rid, isdir2, toff2 in entries(toff):
        if not isdir2:
            continue
        for lid, isdir3, toff3 in entries(toff2):
            if isdir3:
                continue
            dataRVA, size = struct.unpack_from("<II", d, base + toff3)
            by_type.setdefault(tid, []).append((rid, d[r2o(dataRVA):r2o(dataRVA) + size]))
print("resource types present: %s" % {TYPE_NAMES.get(k, k): len(v) for k, v in by_type.items()})

print("\n================ MENU BAR ================")
for rid, blob in by_type.get(4, []):
    p = 4
    depth = 0
    while p + 4 <= len(blob):
        flags, mid = struct.unpack_from("<HH", blob, p)
        p += 4
        if flags & 0x10:                       # MF_POPUP
            txt, p = wstr(blob, p)
            print("  " * depth + "[%s]" % txt)
            depth += 1
            if flags & 0x80:
                depth = max(0, depth - 1)
            continue
        if mid == 0 and flags == 0:
            break
        txt, p = wstr(blob, p)
        if flags & 0x80:
            depth = max(0, depth - 1)
        print("  " * max(depth, 0) + "%-28r id=%d" % (txt, mid))

print("\n================ DIALOGS ================")
for rid, blob in by_type.get(5, []):
    style, exstyle, cdit = struct.unpack_from("<IIH", blob, 0)
    x, y, cx, cy = struct.unpack_from("<hhhh", blob, 12)
    # heuristic: every UTF-16LE run of >=3 printable chars is a caption/class name
    caps, i = [], 0
    while i < len(blob) - 6:
        j, s = i, []
        while j < len(blob) - 1:
            ch = struct.unpack_from("<H", blob, j)[0]
            if 32 <= ch < 127:
                s.append(chr(ch)); j += 2
            else:
                break
        if len(s) >= 3:
            caps.append("".join(s))
            i = j
        else:
            i += 2
    print("  dialog %-6d items=%-3d %dx%d  %s" % (rid, cdit, cx, cy, caps[:14]))

print("\n================ STRING TABLE ================")
seen = set()
for rid, blob in by_type.get(6, []):
    p = 0
    for i in range(16):
        if p + 2 > len(blob):
            break
        ln = struct.unpack_from("<H", blob, p)[0]
        p += 2
        s = blob[p:p + ln * 2].decode("utf-16le", "replace")
        p += ln * 2
        if s and s not in seen:
            seen.add(s)
            print("  %5d %r" % ((rid - 1) * 16 + i, s))
