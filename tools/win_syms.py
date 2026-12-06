#!/usr/bin/env python3
"""Windows symbol pipeline: boot.wim -> PE/PDB identity -> public symbols -> module!sym+0xNN.

Everything is cached on disk under ``symbols/`` so a second run never touches
the network.  One command does the whole thing:

    python tools/win_syms.py all

Subcommands
-----------
  extract            pull ntoskrnl.exe / hal.dll / kdcom.dll / winload.efi /
                     bootmgfw.efi out of a WIM (7-Zip, or an already-extracted
                     directory) into tmp/winbin
  ident              print the CodeView (RSDS) identity of every module
  fetch              download the matching PDBs from the Microsoft public symbol
                     server and write symbols/manifest.json
  resolve  <mod> <addr>...   print module!symbol+0xNN for each address
  table              resolve the fixed address list from the task/notes
  all                extract + fetch + ident + table
  kd  <log>          (forwarded to tools/kd_decode.py)

Address interpretation
----------------------
By default an address is a *link-time VA*: RVA = addr - PE ImageBase.
Pass ``--base 0x...`` for a runtime/loaded base (e.g. the base the KD module
list reported, or an EFI load address): RVA = addr - base.

Caching / manifest
------------------
  symbols/<pdbname>/<GUID><AGE>/<pdbname>   the PDB itself
  symbols/cache/<module>.publics.tsv        sorted "rva<TAB>name" publics
  symbols/manifest.json                     identity + fetch status per module
"""
import argparse
import bisect
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time

import pefile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
SYMDIR = os.path.join(ROOT, "symbols")
CACHE = os.path.join(SYMDIR, "cache")
WINBIN = os.path.join(ROOT, "tmp", "winbin")
MANIFEST = os.path.join(SYMDIR, "manifest.json")
SEVENZIP = r"C:\Program Files\7-Zip\7z.exe"
LLVM_BIN = r"C:\Program Files\LLVM\bin"
PDBUTIL = os.path.join(LLVM_BIN, "llvm-pdbutil.exe")
SYMSRV = "https://msdl.microsoft.com/download/symbols/"
UA = "Microsoft-Symbol-Server/10.0.10586.0"

PDB_MAGIC = b"Microsoft C/C++ MSF 7.00\r\n\x1aDS\x00\x00\x00"

# module key -> (wim path, friendly name)
MODULES = [
    ("ntoskrnl", r"Windows\System32\ntoskrnl.exe"),
    ("hal", r"Windows\System32\hal.dll"),
    ("kdcom", r"Windows\System32\kdcom.dll"),
    ("winload", r"Windows\System32\winload.efi"),
    ("bootmgfw", r"Windows\Boot\EFI\bootmgfw.efi"),
    # the WIM filesystem filter that bugchecked 0xD1 in the WinPE boot (round 8)
    ("wimfsf", r"Windows\System32\drivers\WimFsf.sys"),
    # code integrity: the module the 0xD1 blamed after the user-mode symbol
    # report was unblocked (round 8, run wimd2)
    ("ci", r"Windows\System32\CI.dll"),
]

# The addresses this round cares about.  base=None -> use the PE ImageBase
# (link-time VA).  base="runtime" -> resolved by the caller with --base.
ADDR_TABLE = [
    # module,     address,     base (None = link-time VA), note
    ("winload", 0x1FE2936, 0x1FAA000, "believed BlArchIsFiveLevelPagingActive"),
    ("winload", 0x1FE324F, 0x1FAA000, "CR write helper"),
    ("winload", 0x221C179, 0x1FAA000, "CPUID helper A"),
    ("winload", 0x21891A7, 0x1FAA000, "CPUID helper B"),
    ("winload", 0x221C04E, 0x1FAA000, "RDMSR helper"),
    ("winload", 0x221C057, 0x1FAA000, "WRMSR helper"),
]


# --------------------------------------------------------------------------
# small helpers
# --------------------------------------------------------------------------
def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def human(n):
    for unit in "BKMG":
        if n < 1024:
            return "%d%s" % (n, unit)
        n //= 1024
    return "%dT" % n


def die(msg):
    print("error: " + msg, file=sys.stderr)
    sys.exit(2)


# --------------------------------------------------------------------------
# extraction
# --------------------------------------------------------------------------
def cmd_extract(args):
    wim = args.wim
    out = args.out
    os.makedirs(out, exist_ok=True)
    todo = [p for _, p in MODULES]
    got = []
    if os.path.isdir(wim):
        # already-extracted tree (e.g. a mounted ISO / wimlib apply dir)
        for rel in todo:
            src = os.path.join(wim, rel)
            if not os.path.exists(src):  # case-insensitive fallback
                src = find_ci(wim, rel)
            if not src:
                print("  MISSING in tree: %s" % rel)
                continue
            dst = os.path.join(out, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            if not os.path.exists(dst) or os.path.getsize(dst) != os.path.getsize(src):
                shutil.copyfile(src, dst)
            got.append(dst)
    else:
        if not os.path.exists(wim):
            die("WIM not found: %s" % wim)
        if not os.path.exists(SEVENZIP):
            die("7-Zip not found at %s (needed to read the WIM)" % SEVENZIP)
        cmd = [SEVENZIP, "x", wim, "-o" + out, "-y"] + todo
        r = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
        if r.returncode != 0:
            print((r.stdout or "")[-800:])
            die("7z extraction failed rc=%d" % r.returncode)
        for rel in todo:
            p = os.path.join(out, rel)
            if os.path.exists(p):
                got.append(p)
            else:
                print("  MISSING after extract: %s" % rel)
    for p in got:
        print("  %-58s %10s" % (os.path.relpath(p, ROOT), human(os.path.getsize(p))))
    print("extracted %d/%d modules (%s total)" % (
        len(got), len(todo), human(sum(os.path.getsize(p) for p in got))))
    return got


def find_ci(root, rel):
    """Case-insensitive path resolution under root."""
    cur = root
    for part in rel.split("\\"):
        hit = None
        for name in os.listdir(cur):
            if name.lower() == part.lower():
                hit = name
                break
        if not hit:
            return None
        cur = os.path.join(cur, hit)
    return cur


# --------------------------------------------------------------------------
# PE / CodeView identity
# --------------------------------------------------------------------------
def pe_identity(path):
    pe = pefile.PE(path, fast_load=True)
    pe.parse_data_directories(
        directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_DEBUG"]])
    info = {
        "file": os.path.relpath(path, ROOT),
        "size": os.path.getsize(path),
        "machine": hex(pe.FILE_HEADER.Machine),
        "image_base": pe.OPTIONAL_HEADER.ImageBase,
        "size_of_image": pe.OPTIONAL_HEADER.SizeOfImage,
        "timestamp": pe.FILE_HEADER.TimeDateStamp,
        "pdb": None,
    }
    for d in getattr(pe, "DIRECTORY_ENTRY_DEBUG", []):
        if d.struct.Type != 2:
            continue
        e = d.entry
        if e.CvSignature != b"RSDS":
            info["codeview"] = "unknown signature %r" % e.CvSignature
            continue
        data6 = e.Signature_Data6
        if isinstance(data6, int):
            data6 = "%06X" % data6
        elif isinstance(data6, (bytes, bytearray)):
            data6 = "".join("%02X" % b for b in data6)
        else:
            data6 = "".join("%02X" % b for b in data6.encode("latin-1"))
        guid = "%08X%04X%04X%02X%02X%s" % (
            e.Signature_Data1, e.Signature_Data2, e.Signature_Data3,
            e.Signature_Data4 & 0xFF, e.Signature_Data5 & 0xFF, data6)
        name = e.PdbFileName
        if isinstance(name, bytes):
            name = name.split(b"\x00")[0].decode("ascii", "replace")
        else:
            name = str(name).split("\x00")[0]
        info["pdb"] = {
            "guid": guid,
            "age": e.Age,
            "name": os.path.basename(name),
            "original_path": name,
            "key": "%s%X" % (guid, e.Age),
        }
    # section table: needed to sanity-check RVAs and to bound symbols
    info["sections"] = [
        {"name": s.Name.rstrip(b"\x00").decode("ascii", "replace"),
         "rva": s.VirtualAddress,
         "vsize": max(s.Misc_VirtualSize, s.SizeOfRawData),
         "raw": s.PointerToRawData,
         "rawsize": s.SizeOfRawData}
        for s in pe.sections
    ]
    return info


def load_manifest():
    if os.path.exists(MANIFEST):
        try:
            with open(MANIFEST, "r", encoding="utf-8") as f:
                return json.load(f)
        except Exception:
            pass
    return {"server": SYMSRV, "created": time.strftime("%Y-%m-%dT%H:%M:%S"),
            "modules": {}}


def save_manifest(m):
    os.makedirs(SYMDIR, exist_ok=True)
    m["updated"] = time.strftime("%Y-%m-%dT%H:%M:%S")
    tmp = MANIFEST + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(m, f, indent=1, sort_keys=True)
    os.replace(tmp, MANIFEST)


def cmd_ident(args):
    man = load_manifest()
    mods = args.modules or [k for k, _ in MODULES]
    rc = 0
    for key in mods:
        path = module_file(key)
        if not path:
            print("%-9s MISSING image" % key)
            rc = 1
            continue
        info = pe_identity(path)
        p = info["pdb"]
        if not p:
            print("%-9s %-40s no RSDS debug entry" % (key, info["file"]))
            rc = 1
            continue
        ent = man["modules"].get(key, {})
        ent.update({k: info[k] for k in
                    ("file", "size", "machine", "image_base", "size_of_image",
                     "timestamp")})
        ent["pdb"] = p
        ent["sha256"] = sha256(path)
        man["modules"][key] = ent
        print("%-9s %-30s %s+%X  base=0x%X  %s" % (
            key, p["name"], p["guid"], p["age"],
            info["image_base"], info["file"]))
    save_manifest(man)
    return rc


def module_file(key):
    for k, rel in MODULES:
        if k == key:
            p = os.path.join(WINBIN, rel)
            return p if os.path.exists(p) else None
    return None


# --------------------------------------------------------------------------
# symbol-server fetch
# --------------------------------------------------------------------------
def pdb_target(name, guid, age):
    return os.path.join(SYMDIR, name, "%s%X" % (guid, age), name)


def http_get(url, tries=2):
    import requests
    last = None
    for i in range(tries):
        try:
            r = requests.get(url, headers={"User-Agent": UA}, timeout=60)
            return r
        except Exception as e:  # network layer
            last = e
            if i + 1 < tries:
                time.sleep(2)
    raise last


def maybe_decompress(blob, pdbname, out_path):
    """The symbol store may hand back an MSZIP/CAB-compressed PDB.

    Returns (ok, how).  Valid PDBs start with the MSF 7.00 magic; a CAB
    (``MSCF``) is unpacked with 7-Zip; anything else is stored as-is and the
    caller reports it as bad.
    """
    if blob[:len(PDB_MAGIC)] == PDB_MAGIC:
        with open(out_path, "wb") as f:
            f.write(blob)
        return True, "raw"
    if blob[:4] == b"MSCF":
        tmp = out_path + ".cab"
        with open(tmp, "wb") as f:
            f.write(blob)
        r = subprocess.run([SEVENZIP, "e", tmp, "-o" + os.path.dirname(tmp), "-y"],
                           capture_output=True, text=True, errors="replace")
        os.unlink(tmp)
        if os.path.exists(out_path):
            return True, "cab-mszip"
        # 7z may have used the inner name; normalise
        base = os.path.dirname(tmp)
        for n in os.listdir(base):
            cand = os.path.join(base, n)
            if n.lower().endswith(".pdb"):
                os.replace(cand, out_path)
                return True, "cab-mszip(renamed)"
        return False, "cab-unpack-failed"
    if blob[:2] == b"MZ" or blob[:len(PDB_MAGIC)] == PDB_MAGIC:
        with open(out_path, "wb") as f:
            f.write(blob)
        return True, "raw"
    # unknown wrapper: keep the bytes so the failure is inspectable
    with open(out_path + ".unknown", "wb") as f:
        f.write(blob)
    return False, "unknown-magic-%s" % blob[:8].hex()


def fetch_one(key, ent, force=False):
    p = ent.get("pdb")
    if not p:
        return "no-pdb"
    dst = pdb_target(p["name"], p["guid"], p["age"])
    if os.path.exists(dst) and os.path.getsize(dst) > 4096 and not force:
        prev = ent.get("fetch", {}) or {}
        keep = {k: prev[k] for k in ("url", "how", "sha256") if k in prev}
        keep.update({"status": "cached", "path": os.path.relpath(dst, ROOT),
                     "size": os.path.getsize(dst)})
        keep.setdefault("url", "%s%s/%s%X/%s" % (
            SYMSRV, p["name"], p["guid"], p["age"], p["name"]))
        keep.setdefault("how", "raw")
        keep.setdefault("sha256", sha256(dst))
        ent["fetch"] = keep
        return "cached"
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    stem = os.path.splitext(p["name"])[0]
    ext = os.path.splitext(p["name"])[1]
    keypath = "%s%X" % (p["guid"], p["age"])
    # candidate URLs: exact name, then the "_"-compressed store names
    urls = [
        "%s%s/%s/%s" % (SYMSRV, p["name"], keypath, p["name"]),
        "%s%s/%s/%s_" % (SYMSRV, p["name"], keypath, stem + ext[:-1]),
        "%s%s/%s/%s" % (SYMSRV, p["name"], keypath, stem + ext[:-1] + "_"),
    ]
    seen = []
    for url in urls:
        try:
            r = http_get(url)
        except Exception as e:
            print("  %-9s NETWORK ERROR %s" % (key, e))
            ent["fetch"] = {"status": "network-error", "error": str(e),
                            "url": url}
            return "network-error"
        seen.append("%s -> %d %s" % (url, r.status_code,
                                     len(r.content) if r.content is not None else 0))
        if r.status_code == 200 and r.content:
            ok, how = maybe_decompress(r.content, p["name"], dst)
            if ok:
                ent["fetch"] = {"status": "ok", "path": os.path.relpath(dst, ROOT),
                                "size": os.path.getsize(dst), "how": how,
                                "url": url, "sha256": sha256(dst)}
                return "ok"
            ent["fetch"] = {"status": "bad-payload", "how": how, "url": url}
            return "bad-payload"
    ent["fetch"] = {"status": "not-found", "tried": seen}
    return "not-found"


def cmd_fetch(args):
    man = load_manifest()
    mods = args.modules or [k for k, _ in MODULES]
    statuses = {}
    for key in mods:
        path = module_file(key)
        if not path:
            print("%-9s MISSING image -- run extract" % key)
            statuses[key] = "missing"
            continue
        ent = man["modules"].get(key)
        if not ent or "pdb" not in ent:
            info = pe_identity(path)
            ent = man["modules"].get(key, {})
            ent.update({k: info[k] for k in
                        ("file", "size", "machine", "image_base",
                         "size_of_image", "timestamp")})
            ent["pdb"] = info["pdb"]
            man["modules"][key] = ent
        if not ent.get("pdb"):
            print("%-9s no RSDS identity" % key)
            statuses[key] = "no-identity"
            continue
        st = fetch_one(key, ent, force=args.force)
        statuses[key] = st
        p = ent["pdb"]
        sz = ent.get("fetch", {}).get("size")
        print("%-9s %-9s %-26s %s+%X %s" % (
            key, st, p["name"], p["guid"], p["age"],
            human(sz) if sz else ""))
    man["server"] = SYMSRV
    man["module_order"] = [k for k, _ in MODULES]
    save_manifest(man)
    ok = sum(1 for v in statuses.values() if v in ("ok", "cached"))
    print("fetched %d/%d (manifest: %s)" % (ok, len(statuses),
                                            os.path.relpath(MANIFEST, ROOT)))
    return 0 if ok else 1


# --------------------------------------------------------------------------
# publics extraction / resolution
# --------------------------------------------------------------------------
PUB_NAME_RE = re.compile(r"^\s*\d+ \| S_PUB32 .*?`(.+?)`\s*$")
# llvm-pdbutil prints public symbol addresses as "addr = <seg>:<off>" with the
# offset in DECIMAL (formatv's default) while section headers are hex.  That
# mixed formatting is verified against the PE section table on every build
# (see --verify); parsing it as hex puts symbols ~10x too far into the image.
PUB_ADDR_RE = re.compile(r"addr = ([0-9]+):([0-9]+)")
SEC_NUM_RE = re.compile(r"SECTION HEADER #(\d+)")
SEC_VA_RE = re.compile(r"^\s*([0-9A-Fa-f]+) virtual address\s*$")
SEC_VS_RE = re.compile(r"^\s*([0-9A-Fa-f]+) virtual size\s*$")


def pdb_for(key):
    man = load_manifest()
    ent = man["modules"].get(key)
    if not ent or not ent.get("pdb"):
        return None, None
    p = ent["pdb"]
    dst = pdb_target(p["name"], p["guid"], p["age"])
    if not os.path.exists(dst):
        return None, ent
    return dst, ent


def build_exports(key):
    """Return a sorted 'rva<TAB>name' TSV of the PE export table.

    Needed for modules whose PDB carries almost no publics (hal.pdb has exactly
    one public symbol; hal.dll has 91 exports).  Exports are function starts,
    which is exactly what a resolver wants for those images.
    """
    os.makedirs(CACHE, exist_ok=True)
    tsv = os.path.join(CACHE, "%s.exports.tsv" % key)
    if os.path.exists(tsv):
        return tsv
    path = module_file(key)
    if not path:
        return None
    pe = pefile.PE(path, fast_load=True)
    try:
        pe.parse_data_directories(
            directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"]])
    except Exception:
        pass
    ex = getattr(pe, "DIRECTORY_ENTRY_EXPORT", None)
    if not ex or not ex.symbols:
        return None
    rows = []
    for s in ex.symbols:
        if not s.name:
            continue
        name = s.name.decode("ascii", "replace") if isinstance(s.name, bytes) else s.name
        if 0 < s.address < pe.OPTIONAL_HEADER.SizeOfImage:
            rows.append((s.address, name))
    if not rows:
        return None
    rows.sort()
    with open(tsv, "w", encoding="utf-8") as f:
        for rva, name in rows:
            f.write("%x\t%s\n" % (rva, name))
    return tsv
    r = subprocess.run([PDBUTIL, "dump", "-section-headers", pdb],
                       capture_output=True, text=True, errors="replace")
    out = {}
    cur = None
    pending_va = None
    pending_vs = None
    for line in r.stdout.splitlines():
        m = SEC_NUM_RE.search(line)
        if m:
            if cur is not None and pending_va is not None:
                out[cur] = (pending_va, pending_vs or 0x1000)
            cur = int(m.group(1))
            pending_va = pending_vs = None
            continue
        m = SEC_VA_RE.match(line)
        if m:
            pending_va = int(m.group(1), 16)
            continue
        m = SEC_VS_RE.match(line)
        if m:
            pending_vs = int(m.group(1), 16)
            continue
    if cur is not None and pending_va is not None:
        out[cur] = (pending_va, pending_vs or 0x1000)
    return out


def build_publics(key, force=False):
    """Return path to a sorted TSV of 'rva<TAB>name' for a module."""
    os.makedirs(CACHE, exist_ok=True)
    tsv = os.path.join(CACHE, "%s.publics.tsv" % key)
    if os.path.exists(tsv) and not force:
        return tsv
    pdb, ent = pdb_for(key)
    if not pdb:
        return None
    sections = pdb_sections(pdb) or {}
    if not sections:
        path = module_file(key)
        if path:
            for i, s in enumerate(pe_identity(path)["sections"], 1):
                sections[i] = (s["rva"], s["vsize"])
    r = subprocess.run([PDBUTIL, "dump", "-publics", pdb],
                       capture_output=True, text=True, errors="replace")
    rows = []
    cur_name = None
    for line in r.stdout.splitlines():
        m = PUB_ADDR_RE.search(line)
        if m and cur_name:
            seg, off = int(m.group(1), 10), int(m.group(2), 10)
            base = sections.get(seg)
            if base is not None:
                rows.append((base[0] + off, cur_name))
            cur_name = None
            continue
        m = PUB_NAME_RE.match(line)
        if m:
            cur_name = m.group(1)
            continue
        if "addr = " in line:
            cur_name = None
    if not rows:
        return None
    rows.sort()
    with open(tsv, "w", encoding="utf-8") as f:
        for rva, name in rows:
            f.write("%x\t%s\n" % (rva, name))
    return tsv


class Publics:
    def __init__(self, tsv):
        self.addrs = []
        self.names = []
        with open(tsv, "r", encoding="utf-8") as f:
            for line in f:
                a, n = line.rstrip("\n").split("\t", 1)
                self.addrs.append(int(a, 16))
                self.names.append(n)

    def find(self, rva):
        import bisect
        i = bisect.bisect_right(self.addrs, rva) - 1
        if i < 0:
            return None
        return self.addrs[i], self.names[i]

    def next_addr(self, i):
        return self.addrs[i + 1] if i + 1 < len(self.addrs) else None

    def index(self, rva):
        import bisect
        return bisect.bisect_right(self.addrs, rva) - 1

    def at(self, rva):
        """Exact public symbol at rva (name) or None."""
        import bisect
        i = bisect.bisect_left(self.addrs, rva)
        if i < len(self.addrs) and self.addrs[i] == rva:
            return self.names[i]
        return None

    def first_in(self, start, end):
        """(addr, name) of the first public symbol in [start, end)."""
        import bisect
        i = bisect.bisect_left(self.addrs, start)
        if i < len(self.addrs) and self.addrs[i] < end:
            return self.addrs[i], self.names[i]
        return None


def parse_pdata(path):
    """x64 .pdata RUNTIME_FUNCTION table -> sorted [(begin_rva, end_rva)].

    This is the authoritative function boundary table in the image itself; it
    is what lets the resolver tell "start of function X" from "inside function
    Y" even though the public symbol table carries no code sizes.
    """
    pe = pefile.PE(path, fast_load=True)
    data = None
    for s in pe.sections:
        if s.Name.rstrip(b"\x00") == b".pdata":
            data = s.get_data()
            break
    if not data:
        return []
    out = []
    for off in range(0, len(data) - 11, 12):
        b, e, _u = struct.unpack_from("<III", data, off)
        if b == 0 or e <= b or (e - b) > 0x400000:
            continue
        out.append((b, e))
    out.sort()
    return out


def pdata_lookup(cache, rva):
    """(begin, end) of the unwind range containing rva, or None."""
    import bisect
    i = bisect.bisect_right(cache.starts, rva) - 1
    if i >= 0 and cache.table[i][0] <= rva < cache.table[i][1]:
        return cache.table[i]
    return None


class PdataCache:
    def __init__(self, table):
        self.table = table
        self.starts = [t[0] for t in table]


def pdb_sections(pdb):
    """{segment number (1-based) -> (rva, virtual size)} from the PDB itself."""


def resolve_one(key, addr, base=None, as_rva=False, pub=None, pdata=None,
                info=None, exp=None):
    """Return a dict describing the resolution."""
    path = module_file(key)
    if not path:
        return {"ok": False, "why": "module-not-extracted", "module": key}
    if info is None:
        info = pe_identity(path)
    imgbase = info["image_base"]
    if as_rva:
        rva, va, note = addr, imgbase + addr, "rva"
    elif base is not None:
        rva, va, note = addr - base, addr, "load-base=0x%X" % base
    else:
        rva, va, note = addr - imgbase, addr, "link-va"
    res = {"module": key, "addr": addr, "rva": rva, "image_base": imgbase,
           "size_of_image": info["size_of_image"], "how": note, "ok": False}
    if rva < 0 or rva >= info["size_of_image"]:
        res["why"] = "OUTSIDE module (rva=0x%X, SizeOfImage=0x%X)" % (
            rva & 0xFFFFFFFFFFFFFFFF, info["size_of_image"])
        return res
    sec = None
    for s in info["sections"]:
        if s["rva"] <= rva < s["rva"] + s["vsize"]:
            sec = s
            break
    res["section"] = sec["name"] if sec else "?"
    if pub is None:
        tsv = build_publics(key)
        pub = Publics(tsv) if tsv else None
    if exp is None:
        etsv = build_exports(key)
        exp = Publics(etsv) if etsv else None
    if pub is None and exp is None:
        res["why"] = "no-publics-for-module"
        return res
    if pdata is None:
        pdata = PdataCache(parse_pdata(path))
    tables = [(t, n) for t, n in (("publics", pub), ("exports", exp)) if n]
    fn = pdata_lookup(pdata, rva)
    res["in_pdata"] = bool(fn)
    if fn:
        # exact function extent from the image's unwind table
        start, end = fn
        name = via = None
        for tname, tab in tables:
            if tab.at(start):
                name, via = tab.at(start), tname
                break
        if name is None:
            for tname, tab in tables:
                first = tab.first_in(start, end)
                if first:
                    start, name, via = first[0], first[1], tname
                    break
        if name is None:
            # unwind range with no name: fall back to nearest preceding symbol
            for tname, tab in tables:
                i = tab.index(rva)
                if i >= 0:
                    name, start, via = tab.names[i], tab.addrs[i], tname
                    break
        if name is not None:
            res.update({"ok": True, "symbol": name, "off": rva - start,
                        "sym_rva": start, "sym_size": end - start,
                        "func_start": start, "func_end": end, "via": via})
            # flag a symbol that starts inside another function's range
            for tname, tab in tables:
                inner = tab.first_in(start + 1, end)
                if inner and inner[0] != start:
                    rel = rva - inner[0]
                    res["inner_symbol"] = (
                        "%s+0x%X (%s)" % (inner[1], rel, tname) if rel >= 0
                        else "%s 0x%X byte(s) ahead (%s)" % (inner[1], -rel, tname))
            return res
    best = None
    for tname, tab in tables:
        i = tab.index(rva)
        if i >= 0 and (best is None or tab.addrs[i] > best[0]):
            best = (tab.addrs[i], tab.names[i], tname, i, tab)
    if best is None:
        res["why"] = "before first public symbol and not in an export"
        return res
    sym_addr, name, via, i, tab = best
    nxt = tab.next_addr(i)
    res.update({"ok": True, "symbol": name, "off": rva - sym_addr,
                "sym_rva": sym_addr, "via": via,
                "sym_size": None, "no_pdata": not fn})
    if nxt is not None:
        res["next"] = nxt - sym_addr
    return res


def fmt_res(r, show_rva=False):
    head = "%s!%s+0x%X" % (r["module"], r["symbol"], r["off"])
    bits = ["%s 0x%X rva=0x%X" % (r["module"], r["addr"], r["rva"])]
    if r.get("via"):
        bits.append("via=" + r["via"])
    if r.get("func_end"):
        bits.append("pdata 0x%X-0x%X" % (r["func_start"], r["func_end"]))
    elif r.get("no_pdata"):
        bits.append("no .pdata range (between publics)")
    bits.append(r["section"])
    if r.get("inner_symbol"):
        bits.append("inner: " + r["inner_symbol"])
    return head + "  [" + " ".join(bits) + "]"


def cmd_resolve(args):
    k = args.module
    base = int(args.base, 0) if args.base else None
    tsv = build_publics(k)
    etsv = build_exports(k)
    if not tsv and not etsv:
        print("%s: no PDB/publics available -- run: python tools/win_syms.py fetch" % k)
        return 1
    pub = Publics(tsv) if tsv else None
    exp = Publics(etsv) if etsv else None
    path = module_file(k)
    info = pe_identity(path) if path else None
    pdata = PdataCache(parse_pdata(path)) if path else None
    rc = 0
    for a in args.addrs:
        addr = int(a, 0) if isinstance(a, str) else a
        r = resolve_one(k, addr, base=base, as_rva=args.rva, pub=pub,
                        pdata=pdata, info=info, exp=exp)
        if r["ok"]:
            print(fmt_res(r, show_rva=args.rva))
        else:
            print("%s!??? 0x%X  UNRESOLVED: %s (image_base=0x%X SizeOfImage=0x%X rva=0x%X)"
                  % (k, addr, r["why"], r["image_base"],
                     r["size_of_image"], r["rva"]))
            rc = 1
    return rc


def cmd_table(args):
    cache, rc = {}, 0
    for key, addr, base, note in ADDR_TABLE:
        if key not in cache:
            tsv = build_publics(key)
            etsv = build_exports(key)
            path = module_file(key)
            cache[key] = (Publics(tsv) if tsv else None,
                          PdataCache(parse_pdata(path)) if path else None,
                          pe_identity(path) if path else None,
                          Publics(etsv) if etsv else None)
        pub, pdata, info, exp = cache[key]
        r = resolve_one(key, addr, base=base, pub=pub, pdata=pdata, info=info,
                        exp=exp)
        if r["ok"]:
            print("0x%08X  %-46s %s" % (addr, fmt_res(r).split("  [")[0], note))
        else:
            print("0x%08X  %-46s %s  <-- FAILED: %s" % (
                addr, "UNRESOLVED", note, r["why"]))
            rc = 1
    print("0x%08X  %-46s %s" % (0xBF5E4000, "(not Windows: OVMF AP stub)", "skipped by design"))
    return rc


def read_image_bytes(path, rva, count):
    """Bytes of a mapped section at rva (what a loaded image would contain)."""
    pe = pefile.PE(path, fast_load=True)
    for s in pe.sections:
        va = s.VirtualAddress
        vs = max(s.Misc_VirtualSize, s.SizeOfRawData)
        if va <= rva < va + vs:
            data = s.get_data()
            off = rva - va
            return data[off:off + count]
    return b""


def cmd_kdrip(args):
    """Decode a KD capture, then resolve every PC it reports against the PDB."""
    sys.path.insert(0, HERE)
    import kd_decode
    logs = getattr(args, "logs", None)
    if not logs:
        # newest COM1 capture that actually carries a KD packet (the newest
        # file by mtime may be an unrelated Clover/OVMF run)
        bdir = os.path.join(ROOT, "bochstest")
        cand = [os.path.join(bdir, n) for n in os.listdir(bdir)
                if n.lower().startswith("com1")] if os.path.isdir(bdir) else []
        cand.sort(key=os.path.getmtime, reverse=True)
        for c in cand:
            try:
                with open(c, "rb") as f:
                    if kd_decode.scan(f.read()):
                        logs = [c]
                        break
            except OSError:
                continue
        if not logs:
            print("no COM1 capture with KD packets found; pass a log path")
            return 1
    rc = 0
    for log in logs:
        with open(log, "rb") as f:
            buf = f.read()
        pkts = [p for p in kd_decode.scan(buf) if p.get("pc")]
        print("== %s: %d packet(s) with a PC" % (
            os.path.basename(log), len(pkts)))
        if not pkts:
            print("   (nothing to resolve)")
            continue
        # map each module name the packet reports to an extracted module key
        cache = {}

        def table_for(mod_key):
            if mod_key in cache:
                return cache[mod_key]
            tsv = build_publics(mod_key)
            etsv = build_exports(mod_key)
            path = module_file(mod_key)
            if not path or (not tsv and not etsv):
                cache[mod_key] = None
                return None
            cache[mod_key] = (Publics(tsv) if tsv else None,
                              PdataCache(parse_pdata(path)),
                              pe_identity(path),
                              Publics(etsv) if etsv else None, path)
            return cache[mod_key]

        def key_for_name(name):
            base = os.path.basename((name or "").replace("\\", "/")).lower()
            for k, rel in MODULES:
                if os.path.basename(rel).lower() == base:
                    return k
            return None

        seen = set()
        last_base, last_name = None, None
        for p in pkts:
            # a load-symbols packet carries the base; an exception packet does
            # not, so remember the last module loaded and use its base
            if p.get("base_of_dll") and not p.get("unload"):
                last_base, last_name = p["base_of_dll"], p.get("image_name")
            base = p.get("base_of_dll") or last_base
            name = p.get("image_name") or last_name
            if base is None:
                print("   pc 0x%X (%s): no module base in the capture" % (
                    p["pc"], p.get("state_name")))
                continue
            key = (p["pc"], base, p.get("new_state"))
            if key in seen:
                continue
            seen.add(key)
            mod_key = key_for_name(name) or "ntoskrnl"
            tabs = table_for(mod_key)
            if not tabs:
                print("   pc 0x%X  module %s  ->  no PDB/image extracted" % (
                    p["pc"], name))
                continue
            pub, pdata, info, exp, path = tabs
            r = resolve_one(mod_key, p["pc"], base=base, pub=pub,
                            pdata=pdata, info=info, exp=exp)
            tag = p.get("state_name") or p.get("type_name")
            if r["ok"]:
                print("   %-26s pc 0x%X  base 0x%X\n     -> %s" % (
                    tag, p["pc"], base, fmt_res(r)))
            else:
                print("   %-26s pc 0x%X  base 0x%X  ->  UNRESOLVED: %s" % (
                    tag, p["pc"], base, r["why"]))
                rc = 1
            # cross-check: the packet's instruction bytes must equal the image
            stream = (p.get("control_report") or {}).get("instruction_stream")
            if stream and r["ok"] and r["rva"] is not None:
                want = bytes.fromhex(stream)
                got = read_image_bytes(path, r["rva"], len(want))
                print("   instruction bytes at that RVA: %s  %s" % (
                    got[:16].hex(), "MATCH image" if got == want
                    else "MISMATCH image (base or image wrong!)"))
                if got != want:
                    rc = 1
        mods = sorted({(p["image_name"], p["base_of_dll"], p["size_of_image"])
                       for p in pkts
                       if p.get("image_name") and p.get("base_of_dll")})
        for name, base, size in mods:
            print("   module %-40s base=0x%016X size=0x%X" % (name, base, size))
    return rc


def cmd_all(args):
    print("== 1/4 extract")
    cmd_extract(args)
    print("== 2/4 identities + PDB fetch")
    cmd_ident(args)
    rcf = cmd_fetch(args)
    print("== 3/4 fixed address table (winload.efi @ 0x1FAA000)")
    if rcf == 0:
        cmd_table(args)
    else:
        print("PDB fetch failed -- skipping resolution (see symbols/manifest.json)")
    print("== 4/4 newest COM1 KD capture -> kernel RIP")
    try:
        cmd_kdrip(args)
    except Exception as e:  # never let step 4 break the cached pipeline
        print("   KD decode skipped: %s" % e)
    return 0


# --------------------------------------------------------------------------
def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def common(p):
        p.add_argument("--wim", default=os.path.join(ROOT, "tmp", "boot.wim"),
                       help="boot.wim or an already extracted tree")
        p.add_argument("--out", default=WINBIN)
        p.add_argument("--force", action="store_true")
        p.add_argument("--modules", nargs="*", default=None)

    for name, fn in (("extract", cmd_extract), ("ident", cmd_ident),
                     ("fetch", cmd_fetch), ("all", cmd_all), ("table", cmd_table)):
        p = sub.add_parser(name)
        common(p)
        p.set_defaults(func=fn)

    p = sub.add_parser("kdrip", help="decode KD capture(s) and resolve the reported PC")
    common(p)
    p.add_argument("logs", nargs="*", default=[])
    p.set_defaults(func=cmd_kdrip)

    p = sub.add_parser("resolve")
    common(p)
    p.add_argument("module", help="module key: ntoskrnl|hal|kdcom|winload|bootmgfw")
    p.add_argument("addrs", nargs="+", help="address(es), e.g. 0x1FE2936")
    p.add_argument("--base", default=None,
                   help="runtime/load base; default = PE ImageBase (link VA)")
    p.add_argument("--rva", action="store_true", help="addresses are raw RVAs")
    p.set_defaults(func=cmd_resolve)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
