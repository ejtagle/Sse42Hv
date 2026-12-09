#!/usr/bin/env python3
"""Derive the VT-x gate of an Award/Phoenix 6.00PG (Phoenix-Award) BIOS image.

    python award_vtx.py ROM [--json OUT] [-v]

Pipeline (nothing here is hard-coded per image; the constants are the *format*
constants of the Phoenix-Award 6.00PG container):

  1. verify the Award image end-marker (``EA`` at EOF-16, ``*MRB*`` at EOF-11);
  2. walk the LZH component table (``award_parts.walk``) and LH5-decode every
     component, checking each LHA CRC-16;
  3. identify the core + version from the setup/BIOS component: the
     ``Phoenix - AwardBIOS v6.00PG`` banner and the copyright line;
  4. find the setup string for VT-x in the string module, trying the known
     spellings and reporting what the ROM actually uses;
  5. find every ``mov ecx,0x3A`` (``66 B9 3A 00 00 00``) in every decoded
     component, and for each decide -- by decode -- whether the site writes
     ``IA32_FEATURE_CONTROL`` and whether it is guarded by LOCK;
  6. classify the case: ``A`` (item present, gate reads a setup value),
     ``B`` (item present but a writer ignores/locks it) or ``C`` (no item).

The classification is deliberately conservative: a ``B`` verdict needs a
``wrmsr`` that is *not* preceded by any setup read in the same routine.
"""
import argparse
import hashlib
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import award_parts

try:
    import capstone
except ImportError:
    capstone = None

MSR3A_16 = b"\x66\xb9\x3a\x00\x00\x00"      # mov ecx, 0x3A
VTX_STRINGS = [
    b"Virtualization Technology",
    b"Intel(R) Virtualization Tech",
    b"Virtualization",
    b"VT-x",
    b"Vanderpool",
    b"Intel VT",
]
CORE_BANNERS = [
    b"Phoenix - AwardBIOS v6.00PG",
    b"Award Modular BIOS v6.00PG",
    b"Award Modular BIOS v4.51PG",
    b"Phoenix - AwardBIOS",
]


def sha(data):
    return hashlib.sha256(data).hexdigest().upper()


def strings(data, minlen=6):
    out, cur, start = [], b"", 0
    for i, b in enumerate(data):
        if 32 <= b < 127:
            if not cur:
                start = i
            cur += bytes([b])
        else:
            if len(cur) >= minlen:
                out.append((start, cur.decode("latin-1")))
            cur = b""
    if len(cur) >= minlen:
        out.append((start, cur.decode("latin-1")))
    return out


def image_markers(rom):
    return {
        "ea_at_eof_minus_16": rom[-16] if len(rom) >= 16 else None,
        "mrb_at_eof_minus_11": rom[-11:-6].decode("latin-1", "replace") if len(rom) >= 11 else None,
        "reset_vector": rom[-16:-11].hex(" ").upper(),
        "award_image": (rom[-16] == 0xEA and rom[-11:-6] == b"*MRB*"),
        "size": len(rom),
        "size_is_pow2": (len(rom) & (len(rom) - 1)) == 0,
    }


def detect_core(components):
    """Return (core, banner, banner_offset, component_type, copyright)."""
    best = {"banner": None, "offset": None, "type": None, "core": "unknown",
            "copyright": None}
    for e in components:
        if e["data"] is None:
            continue
        for ban in CORE_BANNERS:
            i = e["data"].find(ban)
            if i < 0:
                continue
            if best["banner"] is None or len(ban) > len(best["banner"]):
                best["banner"] = ban.decode("latin-1")
                best["offset"] = i
                best["type"] = e["type_id"]
                best["component"] = e["name"]
            if b"6.00PG" in ban:
                best["core"] = "Phoenix-Award 6.00PG (Award BIOS 6.00PG with the Phoenix banner)"
            elif b"4.51PG" in ban:
                best["core"] = "Award 4.51PG"
            elif best["core"] == "unknown":
                best["core"] = "Phoenix-Award (version string not found)"
        c = e["data"].find(b"Copyright (C) 19")
        if c >= 0 and best["copyright"] is None:
            end = e["data"].find(b"\x00", c)
            best["copyright"] = e["data"][c:end].decode("latin-1", "replace")
            best["copyright_component"] = e["name"]
            best["copyright_offset"] = c
    return best


def find_vtx_string(components):
    for pat in VTX_STRINGS:
        for e in components:
            if e["data"] is None:
                continue
            i = e["data"].find(pat)
            if i < 0:
                continue
            end = e["data"].find(b"\x00", i)
            return {
                "needle": pat.decode("latin-1"),
                "component": e["name"],
                "type_id": e["type_id"],
                "offset": i,
                "text": e["data"][i:end].decode("latin-1", "replace"),
                "help_offset": end + 1,
                "help_text": e["data"][end + 1:e["data"].find(b"\x00", end + 1)]
                             .decode("latin-1", "replace"),
            }
    return None


def disasm_gate(data, off, window=0x60):
    """Decode forward from a little before ``off`` and return the listing."""
    if capstone is None:
        return None
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_16)
    start = max(0, off - 0x30)
    out = []
    for ins in md.disasm(data[start:off + window], start):
        out.append({"addr": "0x%X" % ins.address, "bytes": ins.bytes.hex(),
                    "text": "%s %s" % (ins.mnemonic, ins.op_str),
                    "is_3a": ins.address == off})
    return out


def analyse_site(data, off):
    """Classify one `mov ecx,0x3A` site from the surrounding decode."""
    listing = disasm_gate(data, off)
    if listing is None:
        return {"offset": off, "decoded": False}
    # find the index of our instruction; walk back for LOCK test, forward for wrmsr
    idx = next(i for i, x in enumerate(listing) if x["is_3a"])
    before = listing[max(0, idx - 8):idx]
    after = [x for x in listing[idx + 1:idx + 14]]
    text_before = " | ".join(x["text"] for x in before)
    writes = any(x["text"].startswith("wrmsr") for x in after[:4])
    has_rdmsr = any(x["text"] == "rdmsr" for x in after[:2])
    lock_test = "test al, 1" in text_before
    or_lock = any(x["text"].startswith("or al, 1") or x["text"].startswith("or eax, 1")
                  for x in after)
    setup_read = any(x["text"].startswith("call") for x in after[:8])
    return {
        "offset": off,
        "decoded": True,
        "rdmsr_first": has_rdmsr,
        "wrmsr": writes,
        "lock_test_before": lock_test,
        "or_lock_after": or_lock,
        "calls_setup": setup_read,
        "context_before": text_before,
        "context_after": " | ".join(x["text"] for x in after[:8]),
        "listing": listing,
    }


def run(rom, verbose=False):
    rec = {"file": None, "size": len(rom), "sha256": sha(rom)}
    rec["image"] = image_markers(rom)

    table, skips, entries = award_parts.walk(rom)
    comps = []
    for e in entries:
        if e.terminator:
            continue
        e.packed_bytes = rom[e.payload_offset:e.payload_offset + e.compressed_size]
        comps.append(e)
    award_parts.decode_all(comps)
    # -lh0- is a stored (uncompressed) member: copy it
    for e in comps:
        if e.data is None and e.method == "-lh0-":
            e.data = e.packed_bytes[:e.original_size]
            e.error = "stored (-lh0-), copied"

    rec["component_table"] = {
        "offset": table,
        "filler_after_member": skips,
        "members": len(comps),
        "entries": [{
            "offset": "0x%X" % e.offset,
            "type_id": "0x%04X" % e.type_id,
            "name": e.name,
            "method": e.method,
            "packed": e.compressed_size,
            "original": e.original_size,
            "crc_ok": e.error is None,
            "error": e.error,
        } for e in comps],
    }
    plain = [{"type_id": e.type_id, "name": e.name, "data": e.data}
             for e in comps if e.data is not None]

    rec["core"] = detect_core(plain)
    rec["vtx_string"] = find_vtx_string(plain)

    sites = []
    for e in comps:
        if e.data is None:
            continue
        d = e.data
        i = 0
        while True:
            i = d.find(MSR3A_16, i)
            if i < 0:
                break
            s = analyse_site(d, i)
            s["component"] = e["name"] if isinstance(e, dict) else e.name
            s["type_id"] = "0x%04X" % e.type_id
            sites.append(s)
            i += 1
    rec["msr_3a_sites"] = sites

    writers = [s for s in sites if s.get("wrmsr")]
    locks = [s for s in writers if s.get("or_lock_after")]
    rec["gate"] = {
        "sites": len(sites),
        "writers": len(writers),
        "writers_that_set_lock": len(locks),
        "writes_ia32_feature_control": bool(writers),
    }
    if rec["vtx_string"] is None:
        rec["case"] = "C"
        rec["case_reason"] = ("no VT-x setup string in any decoded component: the item "
                              "is absent, so no software route exists")
    elif writers and any(s.get("calls_setup") for s in writers):
        rec["case"] = "A"
        rec["case_reason"] = ("the item string exists and the writer consults a setup "
                              "value before programming MSR 0x3A")
    elif writers:
        rec["case"] = "B"
        rec["case_reason"] = ("the item string exists but at least one writer programs "
                              "IA32_FEATURE_CONTROL without reading a setup value")
    else:
        rec["case"] = "A"
        rec["case_reason"] = "the item string exists and nothing writes MSR 0x3A"
    if verbose:
        print(json.dumps(rec, indent=2))
    return rec


def main(argv=None):
    ap = argparse.ArgumentParser(description="Derive the VT-x gate of an Award/Phoenix ROM")
    ap.add_argument("rom")
    ap.add_argument("--json")
    ap.add_argument("-v", "--verbose", action="store_true")
    a = ap.parse_args(argv)
    rom = open(a.rom, "rb").read()
    rec = run(rom, a.verbose)
    rec["file"] = os.path.basename(a.rom)
    print("%s  %d bytes  sha256=%s" % (rec["file"], rec["size"], rec["sha256"]))
    print("  award image marker: %s   reset vector %s"
          % (rec["image"]["award_image"], rec["image"]["reset_vector"]))
    print("  component table at 0x%X, %d members"
          % (rec["component_table"]["offset"], rec["component_table"]["members"]))
    print("  core: %s" % rec["core"]["core"])
    print("        banner %r @ %s of %s (type %s)"
          % (rec["core"]["banner"], rec["core"]["offset"], rec["core"].get("component"),
             rec["core"]["type"]))
    if rec["core"].get("copyright"):
        print("        %s" % rec["core"]["copyright"])
    v = rec["vtx_string"]
    if v:
        print("  VT-x string: %r @ 0x%X in %s (type 0x%04X)"
              % (v["text"], v["offset"], v["component"], v["type_id"]))
        print("        help: %r" % v["help_text"][:90])
    else:
        print("  VT-x string: NOT PRESENT")
    g = rec["gate"]
    print("  MSR 0x3A sites: %d (%d write, %d of those set LOCK)"
          % (g["sites"], g["writers"], g["writers_that_set_lock"]))
    for s in rec["msr_3a_sites"]:
        print("    %-8s %-9s wrmsr=%-5s lock=%-5s setup_call=%s"
              % ("0x%04X" % s["offset"], s.get("component", "?"), s.get("wrmsr"),
                 s.get("or_lock_after"), s.get("calls_setup")))
    print("  CASE %s -- %s" % (rec["case"], rec["case_reason"]))
    if a.json:
        with open(a.json, "w", encoding="utf-8") as fh:
            json.dump(rec, fh, indent=2)
            fh.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
