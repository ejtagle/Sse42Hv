#!/usr/bin/env python3
"""Run the VT-x ROM analyser over an arbitrary corpus and report one row per ROM.

This is the "many vendors, one analyser" driver.  It is deliberately separate
from test_vtx_analyser.py, which asserts the eleven known ASUS answers: here the
expected answer is UNKNOWN, so the script's job is to record what the analyser
derives (or why it refuses) on images it was never tuned for.

Input is a JSON manifest so the ROMs themselves never have to be named in a
committed file and never leave tmp/:

    {
      "entries": [
        {"file": "tmp/bios/corpus/asus_p5q/P5Q.ROM",
         "vendor": "Asus", "board": "P5Q", "source": "https://..."}
      ]
    }

Output is a JSON file plus an optional Markdown table.  Every row carries the
ROM's SHA-256 and size so a result can be reproduced without shipping the ROM.

The analyser is only ever read: every file's SHA-256 is taken before and after
the run and the script fails if any image changed.

    python tools/bios/corpus_vtx_analyse.py --manifest m.json --out r.json \
        --markdown r.md
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))


def find_cc():
    for candidate in ("cc", "gcc", "clang"):
        path = shutil.which(candidate)
        if path:
            return path
    raise SystemExit("error: no C compiler found (looked for cc, gcc, clang)")


def build(exe_dir):
    cc = find_cc()
    header_dir = os.path.join(REPO, "hw", "bios")
    cli_source = os.path.join(REPO, "tools", "bios", "vtx_rom_analyse_cli.c")
    source = os.path.join(REPO, "hw", "bios", "vtx_rom_analyse.c")
    exe = os.path.join(exe_dir, "vtx_analyse" + (".exe" if os.name == "nt" else ""))
    command = [cc, "-std=c99", "-Wall", "-Wextra", "-Werror", "-O2",
               "-DVTX_HOST_BUILD", "-I" + header_dir, cli_source, source, "-o", exe]
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        raise SystemExit("build failed:\n%s" % (result.stdout + result.stderr))
    return exe


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest().upper()


def parse_kv(text):
    values = {}
    for line in text.splitlines():
        if "=" not in line:
            continue
        key, value = line.split("=", 1)
        values[key] = value
    return values


def analyse(exe, rom, timeout):
    """Run `scan` and return (cores, elapsed_ms_or_error).

    A file may carry more than one firmware core (an Award image followed by an
    AMI image, for example).  The scanner bounds each core and the driver
    analyses each slice; this function keeps the per-core results separate.
    """
    start = time.time()
    try:
        result = subprocess.run([exe, "scan", rom], capture_output=True,
                                text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return {"timeout": True, "elapsed_ms": int((time.time() - start) * 1000)}
    elapsed_ms = int((time.time() - start) * 1000)
    if result.returncode not in (0, 1):
        return {"crash": True, "exit": result.returncode, "stderr": result.stderr[-400:],
                "elapsed_ms": elapsed_ms}
    cores = []
    block = {}
    for line in result.stdout.splitlines():
        if line.startswith("core_index="):
            if block.get("index") is not None:
                cores.append(block)
            block = {"index": int(line.split("=", 1)[1])}
        elif "=" in line:
            key, value = line.split("=", 1)
            if key in ("core_offset", "core_size", "core_signature", "core_route",
                       "core_verdict"):
                block[key] = value
            else:
                block.setdefault("values", {})[key] = value
    if block.get("index") is not None:
        cores.append(block)
    return {"cores": cores, "elapsed_ms": elapsed_ms}


# Fields kept in the JSON result: everything the analyser printed is preserved,
# but the Markdown table uses this projection.
SUMMARY_FIELDS = (
    "verdict", "core", "target", "reason", "reason_detail", "refusal",
    "bank", "cmos_index", "cmos_bit", "cmos_mask", "setup_token", "field_width",
    "checksum_kind", "checksum_count", "coverage_start", "coverage_end",
    "coverage_covers_target", "writer_count", "cross_check_token", "bios_version",
    "vendor", "award_member_count", "award_status", "award_item_source",
    "award_defaults_outside_options", "award_checksum_rom_offset",
    "evidence_count", "ami_part_count", "ami_parts_decoded", "ami_parts_rejected",
    #
    # The setup-item bit map (version 3) and the hidden/absent label.  A row
    # that answered with map_verdict=free has had its derived bit checked
    # against every other setup item the image itself declares; a row with
    # map_verdict=unknown could not be checked and says so.
    #
    "map_verdict", "map_claims", "map_call_sites", "map_complete",
    "map_truncated", "map_collision_count", "map_collision_token",
    "map_collision_bank", "map_collision_index", "map_collision_mask",
    "presence", "provenance", "inferred", "inferred_index", "inferred_bit",
    "inferred_mask", "inferred_source_version",
)


def summarise(values):
    if values.get("timeout"):
        return {"verdict": "TIMEOUT"}
    if values.get("crash"):
        return {"verdict": "CRASH", "stderr": values.get("stderr", "")}
    return {key: values.get(key, "") for key in SUMMARY_FIELDS}


def summarise_core(core):
    values = core.get("values", {})
    summary = summarise(values)
    summary["verdict"] = core.get("core_verdict", "?")
    summary["core_offset"] = core.get("core_offset", "0")
    summary["core_size"] = core.get("core_size", "0")
    summary["core_route"] = core.get("core_route", "")
    return summary


def markdown_table(rows):
    lines = [
        "| board | vendor | core | verdict | CMOS bank/index/bit | checksum | refusal |",
        "|---|---|---|---|---|---|---|",
    ]
    for row in rows:
        cores = row.get("cores") or [{"summary": row["analysis"]}]
        for number, core in enumerate(cores):
            summary = core.get("summary", core)
            if summary.get("verdict") == "ANSWER":
                cmos = "%s / 0x%02X / %s / 0x%04X" % (
                    summary.get("bank", "?"),
                    int(summary.get("cmos_index") or 0, 0),
                    summary.get("cmos_bit", "?"),
                    int(summary.get("cmos_mask") or 0, 0))
                verdict = "ANSWER"
            else:
                cmos = "-"
                verdict = "REFUSED"
            checksum = "-"
            if summary.get("checksum_kind"):
                checksum = "%s 0x%02X-0x%02X%s" % (
                    summary["checksum_kind"],
                    int(summary.get("coverage_start") or 0, 0),
                    int(summary.get("coverage_end") or 0, 0),
                    "" if str(summary.get("coverage_covers_target")) in ("1", "True")
                    else " (no cover)")
            board = row.get("board", "?")
            if len(cores) > 1:
                board = "%s [core %d]" % (board, number)
            lines.append("| %s | %s | %s | %s | %s | %s | %s |" % (
                board, row.get("vendor", "?"),
                summary.get("core", "?"), verdict, cmos, checksum,
                "" if verdict == "ANSWER" else summary.get("reason", "?")))
    return "\n".join(lines) + "\n"


#
# The committed CSV's column order.  Round 8's columns come first, with round
# 8's own encoding (manifest core, hex CMOS fields, `coverage_covers`), so the
# two rounds join field by field; round 9 appends the bit-map and provenance
# columns.
#
CSV_FIELDS = (
    "vendor", "board", "chipset", "size", "sha256", "core", "era", "archive",
    "member", "core_index", "core_name", "verdict", "bank", "cmos_index",
    "cmos_bit", "cmos_mask", "checksum_kind", "coverage_start", "coverage_end",
    "coverage_covers", "setup_token", "award_item_source", "award_status",
    "reason", "reason_detail", "elapsed_ms",
    #
    # Round 9: the setup-item bit map, the hidden/absent label, and provenance.
    #
    "map_verdict", "map_claims", "map_claims_seen", "map_call_sites",
    "map_complete", "map_truncated", "map_collision_count", "map_collision_token",
    "map_collision_bank", "map_collision_index", "map_collision_mask",
    "presence", "provenance", "inferred", "inferred_index", "inferred_bit",
    "inferred_mask", "inferred_source_version",
)


def _hex(value, digits):
    """Round 8's encoding of a numeric field: `0x` and fixed-width hex."""
    try:
        return "0x%0*X" % (digits, int(str(value), 0))
    except (TypeError, ValueError):
        return str(value)


def write_csv(rows, path):
    """One row per firmware core, in the committed CSV's column order."""
    import csv

    with open(path, "w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=CSV_FIELDS)
        writer.writeheader()
        for row in rows:
            entry = row.get("entry", {})
            cores = row.get("cores") or [{"summary": row.get("analysis", {})}]
            for number, core in enumerate(cores):
                summary = dict(core.get("summary") or {})
                values = dict(core.get("values") or {})
                merged = dict(summary)
                merged.update(values)
                #
                # `checksum_kind` is the kind of the loop that *covers* the
                # bit; round 8's CSV recorded the located loop's kind instead,
                # so an Award byte outside the window reads "Award CMOS loop"
                # with coverage_covers=0.  Keep round 8's encoding for the
                # shared column and let the new map columns carry the rest.
                #
                checksum_kind = merged.get("checksum_kind", "")
                if checksum_kind in ("", "none") and merged.get("checksum_count") not in ("", "0"):
                    checksum_kind = merged.get("checksum_0_kind", checksum_kind)
                record = {
                    "vendor": row.get("vendor", entry.get("vendor", "?")),
                    "board": row.get("board", entry.get("board", "?")),
                    "chipset": entry.get("chipset", ""),
                    "size": row.get("size", ""),
                    "sha256": row.get("sha256", ""),
                    # core = the manifest's classification, core_name = the
                    # decoded banner (round 8's split).
                    "core": entry.get("core", merged.get("core", "")),
                    "era": entry.get("era", ""),
                    "archive": entry.get("archive", ""),
                    "member": entry.get("member", row.get("file", "")),
                    "core_index": core.get("index", 0),
                    "core_name": merged.get("core", ""),
                    "verdict": merged.get("verdict", summary.get("verdict", "")),
                    "bank": merged.get("bank", ""),
                    "cmos_index": _hex(merged.get("cmos_index", "0"), 2),
                    "cmos_bit": _hex(merged.get("cmos_bit", "0"), 2),
                    "cmos_mask": _hex(merged.get("cmos_mask", "0"), 4),
                    "checksum_kind": checksum_kind,
                    "coverage_start": _hex(merged.get("coverage_start", "0"), 2),
                    "coverage_end": _hex(merged.get("coverage_end", "0"), 2),
                    "coverage_covers": merged.get("coverage_covers_target", "0"),
                    "setup_token": _hex(merged.get("setup_token", "0"), 4),
                    "award_item_source": merged.get("award_item_source", ""),
                    "award_status": merged.get("award_status", ""),
                    "reason": merged.get("reason", ""),
                    "reason_detail": merged.get("reason_detail", ""),
                    "elapsed_ms": row.get("elapsed_ms", 0),
                }
                for key in CSV_FIELDS:
                    if key in record:
                        continue
                    record[key] = merged.get(key, "")
                writer.writerow(record)
    print("wrote %s (%d rows)" % (path, sum(len(r.get("cores") or [1]) for r in rows)))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--manifest", required=True, help="JSON manifest of ROMs")
    parser.add_argument("--out", help="write the full JSON result here")
    parser.add_argument("--markdown", help="write a Markdown table here")
    parser.add_argument("--csv", help="write one CSV row per firmware core here")
    parser.add_argument("--timeout", type=float, default=120.0,
                        help="per-ROM wall-clock limit in seconds (default 120)")
    args = parser.parse_args(argv)

    # utf-8-sig accepts a manifest written by Windows PowerShell's UTF8 encoder
    # (which prepends a BOM) as well as a plain UTF-8 one.
    manifest = json.load(open(args.manifest, "r", encoding="utf-8-sig"))
    entries = manifest.get("entries", [])
    if not entries:
        raise SystemExit("error: manifest has no entries")

    work_dir = tempfile.mkdtemp(prefix="vtx_corpus_")
    try:
        exe = build(work_dir)
        rows = []
        for entry in entries:
            path = entry["file"]
            if not os.path.isabs(path):
                path = os.path.join(REPO, path)
            path = os.path.abspath(path)
            if not os.path.isfile(path):
                rows.append({"board": entry.get("board", "?"),
                             "vendor": entry.get("vendor", "?"),
                             "file": os.path.basename(path),
                             "missing": True,
                             "cores": [],
                             "analysis": {"verdict": "MISSING"}})
                continue
            before = sha256_file(path)
            scanned = analyse(exe, path, args.timeout)
            after = sha256_file(path)
            if scanned.get("timeout") or scanned.get("crash"):
                core_rows = [{"index": 0, "summary": summarise(scanned),
                              "values": scanned}]
            else:
                core_rows = [{"index": core["index"],
                              "core_offset": core.get("core_offset", "0"),
                              "core_size": core.get("core_size", "0"),
                              "core_route": core.get("core_route", ""),
                              "summary": summarise_core(core),
                              "values": core.get("values", {})}
                             for core in scanned["cores"]]
            summary = core_rows[0]["summary"] if core_rows else {"verdict": "MISSING"}
            row = {
                "board": entry.get("board", os.path.basename(path)),
                "vendor": entry.get("vendor", "?"),
                "file": os.path.basename(path),
                "path": path,
                "entry": entry,
                "sha256": before,
                "size": os.path.getsize(path),
                "source": entry.get("source", ""),
                "rom_unchanged": before == after,
                "analysis": summary,
                "cores": core_rows,
                "raw": scanned,
                "elapsed_ms": scanned.get("elapsed_ms", 0),
            }
            rows.append(row)
            for core in core_rows:
                core_summary = core["summary"]
                label = row["board"]
                if len(core_rows) > 1:
                    label = "%s[%s]" % (label, core["index"])
                print("%-22s %-10s %-8s %-28s %6.1fs" % (
                    label[:22], row["vendor"][:10],
                    core_summary.get("core", "?")[:8],
                    core_summary.get("reason", "?"),
                    scanned.get("elapsed_ms", 0) / 1000.0))
            if before != after:
                raise SystemExit("error: %s changed during analysis" % path)

        result = {"entries": len(entries), "rows": rows}
        if args.out:
            with open(args.out, "w", encoding="utf-8") as handle:
                json.dump(result, handle, indent=2, sort_keys=True)
                handle.write("\n")
            print("wrote %s" % args.out)
        if args.markdown:
            with open(args.markdown, "w", encoding="utf-8") as handle:
                handle.write(markdown_table(rows))
            print("wrote %s" % args.markdown)
        if args.csv:
            write_csv(rows, args.csv)
        return 0
    finally:
        shutil.rmtree(work_dir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
