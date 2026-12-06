"""Inspect / create DUET's EFIVAR.BIN variable store.

EFIVAR.BIN is a raw dump of DUET's NV variable store:
  VARIABLE_STORE_HEADER (28 bytes, packed) followed by VARIABLE_HEADER entries
  written from the front, rest 0xFF.

  typedef struct {
    EFI_GUID  Signature;     // 16  gEfiVariableGuid (ddcf3616-3275-4164-8537-...)
    UINT32    Size;          // 4   0x4000
    UINT8     Format;        // 1   0x5a  VARIABLE_STORE_FORMATTED
    UINT8     State;         // 1   0xfe  VARIABLE_STORE_HEALTHY
    UINT16    Reserved;      // 2
    UINT32    Reserved1;     // 4   -> total 28
  } VARIABLE_STORE_HEADER;

  typedef struct {
    UINT16    StartId;       // 0x55aa VARIABLE_DATA
    UINT8     State;         // 0x3f  VAR_ADDED
    UINT8     Reserved;
    UINT32    Attributes;
    UINT32    NameSize;      // bytes incl. NUL
    UINT32    DataSize;
    EFI_GUID  VendorGuid;
  } VARIABLE_HEADER;         // 32 bytes

Usage:
  nvtool.py new    <out.bin>       write an empty 16 KiB store
  nvtool.py dump   <EFIVAR.BIN>    list variables
  nvtool.py lba    <disk.img>      find EFIVAR.BIN in the FAT32 image and print
                                   its start LBA + size + a dump
"""
import struct
import sys

NV_STORAGE_SIZE = 0x4000
VAR_STORE_GUID = struct.pack("<IHH", 0xDDCF3616, 0x3275, 0x4164) + bytes(
    [0x98, 0xB6, 0xFE, 0x85, 0x70, 0x7F, 0xFE, 0x7D]
)
FORMATTED = 0x5A
HEALTHY = 0xFE
VARIABLE_DATA = 0x55AA
VAR_ADDED = 0x3F


def header():
    return VAR_STORE_GUID + struct.pack("<IBBHI", NV_STORAGE_SIZE, FORMATTED,
                                        HEALTHY, 0, 0)


def empty_store():
    h = header()
    assert len(h) == 28, len(h)
    return h + b"\xff" * (NV_STORAGE_SIZE - len(h))


def guid_str(b):
    d1, d2, d3 = struct.unpack("<IHH", b[0:8])
    return "%08X-%04X-%04X-%s-%s" % (d1, d2, d3, b[8:10].hex().upper(),
                                     b[10:16].hex().upper())


def dump(path):
    data = open(path, "rb").read()
    print("file %s  size %d (0x%x)" % (path, len(data), len(data)))
    sig = data[0:16]
    size, fmt, state, _r, _r1 = struct.unpack_from("<IBBHI", data, 16)
    ok = sig == VAR_STORE_GUID
    print("  store signature %s (%s)" % (guid_str(sig), "VALID" if ok else "BAD"))
    print("  store Size=0x%x Format=0x%02x State=0x%02x %s" %
          (size, fmt, state,
           "(formatted+healthy)" if fmt == FORMATTED and state == HEALTHY else "(NOT formatted/healthy)"))
    off = 28
    n = 0
    deleted = 0
    while off + 32 <= len(data):
        start_id, vstate, _res, attrs, nsize, dsize = struct.unpack_from(
            "<HBBIII", data, off)
        #
        # The driver's IsValidVariableHeader() only checks StartId: entries
        # that were updated or deleted in place keep their StartId and just
        # have VAR_ADDED cleared from State, so they must still be walked.
        #
        if start_id != VARIABLE_DATA:
            break
        if nsize > len(data) or dsize > len(data) or 32 + nsize + dsize > len(data):
            break
        name = data[off + 32:off + 32 + nsize].decode("utf-16-le", "replace")
        name = name.split("\x00")[0]
        vg = guid_str(data[off + 16:off + 32])
        doff = off + 32 + nsize
        dval = data[doff:doff + dsize]
        live = (vstate == VAR_ADDED)
        if live:
            n += 1
        else:
            deleted += 1
        show = dval.hex() if dsize <= 48 else dval[:48].hex() + "..."
        print("  [%s] off=0x%04x  %s  {%s}  attr=0x%08x  size=%d  data=%s" %
              ("live" if live else "stale", off, name, vg, attrs, dsize, show))
        off += 32 + nsize + dsize
    print("  %d live variable(s), %d superseded entry(ies); first free offset 0x%x, capacity 0x%x" %
          (n, deleted, off, NV_STORAGE_SIZE - off))


def find_in_fat(img_path):
    """Locate EFIVAR.BIN in the FAT32 volume at LBA 2048 and report its LBA."""
    f = open(img_path, "rb")
    part = 2048 * 512
    f.seek(part)
    b = f.read(512)
    bps = struct.unpack_from("<H", b, 11)[0]
    spc = b[13]
    rsvd = struct.unpack_from("<H", b, 14)[0]
    nfats = b[16]
    fatsz = struct.unpack_from("<I", b, 36)[0]
    rootclus = struct.unpack_from("<I", b, 44)[0]
    data_start = rsvd + nfats * fatsz
    fat_off = part + rsvd * bps
    clbytes = spc * bps

    def clust_off(c):
        return part + data_start * bps + (c - 2) * clbytes

    def nextc(c):
        f.seek(fat_off + c * 4)
        v = struct.unpack("<I", f.read(4))[0] & 0x0FFFFFFF
        return None if v >= 0x0FFFFFF8 else v

    c = rootclus
    entries = []
    while c:
        f.seek(clust_off(c))
        blk = f.read(clbytes)
        for i in range(0, len(blk), 32):
            e = blk[i:i + 32]
            if e[0] == 0:
                break
            if e[0] == 0xE5 or e[11] == 0x0F:
                continue
            nm = e[0:11]
            base = nm[0:8].decode("ascii", "replace").rstrip()
            ext = nm[8:11].decode("ascii", "replace").rstrip()
            full = base + ("." + ext if ext else "")
            cl = (struct.unpack_from("<H", e, 20)[0] << 16) | struct.unpack_from("<H", e, 26)[0]
            sz = struct.unpack_from("<I", e, 28)[0]
            entries.append((full, cl, sz, e[11]))
        c = nextc(c)
    print("root dir of %s:" % img_path)
    for full, cl, sz, attr in entries:
        lba = (data_start * bps + (cl - 2) * clbytes) // bps + 2048 if cl else 0
        print("  %-14s attr=0x%02x size=%-10d cluster=%-6d LBA=%d" %
              (full, attr, sz, cl, lba))
    hit = [e for e in entries if e[0] == "EFIVAR.BIN"]
    if not hit:
        print("  ** EFIVAR.BIN NOT PRESENT **")
        return None
    full, cl, sz, attr = hit[0]
    chain = []
    c = cl
    while c:
        chain.append(c)
        c = nextc(c)
    contiguous = chain == list(range(cl, cl + len(chain)))
    print("  EFIVAR.BIN size=%d clusters=%s contiguous=%s" % (sz, chain, contiguous))
    tmp = "work\\duet\\tmp_efivar_dump.bin"
    f.seek(clust_off(cl))
    data = f.read(sz)
    open(tmp, "wb").write(data)
    print("  extracted -> %s" % tmp)
    return tmp


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(2)
    cmd, path = sys.argv[1], sys.argv[2]
    if cmd == "new":
        open(path, "wb").write(empty_store())
        print("wrote empty store %s (%d bytes)" % (path, NV_STORAGE_SIZE))
    elif cmd == "dump":
        dump(path)
    elif cmd == "lba":
        tmp = find_in_fat(path)
        if tmp:
            dump(tmp)
    else:
        print(__doc__)
        sys.exit(2)
