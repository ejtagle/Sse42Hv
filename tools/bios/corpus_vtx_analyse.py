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


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--manifest", required=True, help="JSON manifest of ROMs")
    parser.add_argument("--out", help="write the full JSON result here")
    parser.add_argument("--markdown", help="write a Markdown table here")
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
        return 0
    finally:
        shutil.rmtree(work_dir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
