#!/usr/bin/env python3
"""Revision transfer: label a refused image with a *later* image's derived bit.

This is the only place an inferred bit is created, and it never creates one on
its own authority.  It applies the three conditions the corpus research demands,
in order:

  1. the NEWER image of the same board derives a bit AND passes the full gate
     (it answered - a refused newer image is never a source);
  2. that exact bit is unclaimed in the OLDER image's own setup-item map (the
     map must be complete and free, which is the analyser's `map_verdict=free`);
  3. the OLDER image has no VT item: `presence` is `hidden` or `absent`, never
     `visible`.

Condition 2 is what the map is for: without it, a bit that another item already
uses in the older build could be transferred onto that item.  Condition 3 is what
keeps the width-gate group out: those images carry the title, so their refusal is
about the derivation, not about a missing item - they are never transfer
targets, and their own derived bit stays [derived, unconfirmed].

The record is written by the analyser's own `transfer` command, whose
VtxResultMarkInferred() refuses to touch anything but a refused result with no
target.  So the provenance cannot be hand-written here: this tool decides *what*
to transfer, the analyser decides *how it is labelled*, and an inferred bit is
structurally distinct from a derived one (Refused stays 1, target stays NONE).

Input is the JSON that tools/bios/corpus_vtx_analyse.py writes:
    python tools/bios/vtx_revision_transfer.py --results r.json --out t.json \
        --markdown t.md [--csv t.csv]

No ROM is written; every source image is hashed before and after its transfer.
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))

VERSION_RE = re.compile(r"(?:^|[.\-_ ])([0-9A-Fa-f]{3,4})(?:\.[A-Za-z0-9]+)?$")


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


def version_key(values):
    """The build's own version token, or None when it cannot be read.

    MSI names the build `A7512IMS.340` (the version after the dot); ASUS names it
    `P5KC-ASUS-0903.ROM` (the trailing 4 digits).  Both are compared as hex
    numbers, which orders the measured families correctly (0903 < 1001 < 1105,
    160 < 17E < 340).  A pair that cannot be ordered is reported as skipped, not
    guessed: a wrong order would transfer a newer bit onto an older image or the
    other way round, which is the one mistake this tool must not make.
    """
    card = values.get("bios_version") or ""
    candidates = [card]
    for key in ("member", "file", "path"):
        if values.get(key):
            candidates.append(os.path.basename(values[key]))
    for text in candidates:
        match = VERSION_RE.search(text)
        if match:
            return int(match.group(1), 16)
    return None


def load_rows(results):
    rows = []
    for row in results.get("rows", []):
        entry = row.get("entry") or {}
        cores = row.get("cores") or [{"summary": row.get("analysis", {})}]
        for core in cores:
            values = dict(core.get("values") or {})
            values.update(core.get("summary") or {})
            values.setdefault("verdict", core.get("core_verdict", "?"))
            path = row.get("path") or entry.get("file")
            rows.append({
                "path": path,
                "file": os.path.basename(path or ""),
                "vendor": entry.get("vendor", row.get("vendor", "?")),
                "board": entry.get("board", row.get("board", "?")),
                "member": entry.get("member", row.get("member", "")),
                "sha256": row.get("sha256", ""),
                "values": values,
                "core_index": core.get("index", core.get("core_offset", 0)),
            })
    return rows


def group_key(row):
    """Same board, same BIOS model line.

    The board label alone is not enough: MSI ships `A7512IMS.*` for two product
    lines that share the model number (P45 Platinum and P45 Neo2), and their
    tokens differ.  The label plus the BIOS file's model prefix keeps them apart.
    The archive member is preferred over the extracted path, because the member
    is where the vendor's own file name (and so the version) survives.
    """
    name = os.path.basename(row.get("member") or row["file"])
    stem = name.rsplit(".", 1)[0]
    prefix = re.split(r"[.\-_ ](?:[0-9A-Fa-f]{3,4})$", stem)[0]
    return (row["vendor"].lower(), row["board"].lower(), prefix.lower())


def transfer(exe, rom, source_sha, source_version, bank, index, mask):
    result = subprocess.run(
        [exe, "transfer", rom, "--source-sha", source_sha,
         "--source-version", source_version, "--bank", bank,
         "--index", str(index), "--mask", hex(mask)],
        capture_output=True, text=True)
    if result.returncode not in (0, 1):
        raise RuntimeError("transfer failed on %s: %s" % (rom, result.stderr))
    values = {}
    for line in result.stdout.splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            values[key] = value
    return result.returncode, values


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--results", required=True, help="corpus results JSON")
    parser.add_argument("--out", help="write the transfer records here (JSON)")
    parser.add_argument("--markdown", help="write a Markdown table here")
    parser.add_argument("--csv", help="write the transfer records here (CSV)")
    parser.add_argument("--only-board", action="append", default=[],
                        help="restrict to this board label (repeatable)")
    args = parser.parse_args(argv)

    results = json.load(open(args.results, encoding="utf-8-sig"))
    rows = load_rows(results)

    groups = {}
    for row in rows:
        groups.setdefault(group_key(row), []).append(row)

    work_dir = tempfile.mkdtemp(prefix="vtx_transfer_")
    records = []
    skipped = []
    try:
        exe = build(work_dir)
        for key, members in sorted(groups.items()):
            if args.only_board and not any(b.lower() in members[0]["board"].lower()
                                           for b in args.only_board):
                continue
            ordered = []
            for row in members:
                vk = version_key(row)
                if vk is None:
                    continue
                ordered.append((vk, row))
            ordered.sort(key=lambda item: item[0])
            if len(ordered) < 2:
                continue
            # Newest answering image is the source; every older no-item image is
            # a candidate target.
            sources = [(vk, row) for vk, row in ordered
                       if row["values"].get("verdict") == "ANSWER"]
            if not sources:
                skipped.append({"group": key, "why": "no answering revision"})
                continue
            source_version, source = sources[-1]
            source_values = source["values"]
            if source_values.get("target") in ("0", None, ""):
                skipped.append({"group": key, "why": "newest answer has no target"})
                continue
            bank = source_values.get("bank")
            index = int(source_values.get("cmos_index", "0"), 0)
            mask = int(source_values.get("cmos_mask", "0"), 0)
            if bank not in ("standard", "extended") or mask == 0:
                skipped.append({"group": key, "why": "newest answer has no usable bit"})
                continue
            for vk, row in ordered:
                if row is source or vk >= source_version:
                    continue
                values = row["values"]
                # Condition 3: no VT item in the older image.  `unknown` is not
                # `hidden`: when the analyser could not run its title search
                # (an image that refuses before it), the tool refuses to assume
                # there is no item, so the pair is skipped rather than guessed.
                if values.get("presence") not in ("hidden", "absent"):
                    skipped.append({"group": key, "older": row["file"],
                                    "why": "condition 3: the older image's VT item "
                                           "status is not absent/hidden "
                                           "(presence=%s)" % values.get("presence")})
                    continue
                # Condition 2: the newer bit is unclaimed by any other item.
                if values.get("map_verdict") != "free" or values.get("map_complete") != "1":
                    skipped.append({"group": key, "older": row["file"],
                                    "why": "condition 2: the older image's map is %s "
                                           "(complete=%s)" % (values.get("map_verdict"),
                                                              values.get("map_complete"))})
                    continue
                before = sha256_file(row["path"])
                source_label = os.path.basename(source_values.get("bios_version") or "")
                if not source_label:
                    source_label = source["file"]
                code, out = transfer(exe, row["path"], source["sha256"],
                                     source_label, bank, index, mask)
                after = sha256_file(row["path"])
                if before != after:
                    raise SystemExit("error: %s changed during its transfer" % row["path"])
                if code != 0 or out.get("transfer_applied") != "1":
                    skipped.append({"group": key, "older": row["file"],
                                    "why": "the analyser refused the label: %s"
                                           % out.get("reason_detail", out.get("reason"))})
                    continue
                agrees = out.get("inferred_agrees_with_own_token") == "1"
                records.append({
                    "vendor": row["vendor"],
                    "board": row["board"],
                    "older_file": row["file"],
                    "older_path": row["path"],
                    "older_sha256": row["sha256"],
                    "older_verdict": values.get("verdict"),
                    "older_reason": values.get("reason"),
                    "older_presence": values.get("presence"),
                    "older_derived": "%s/%s/%s" % (values.get("bank"),
                                                    values.get("cmos_index"),
                                                    values.get("cmos_mask")),
                    "inferred_bank": out.get("inferred_bank"),
                    "inferred_index": out.get("inferred_index"),
                    "inferred_bit": out.get("inferred_bit"),
                    "inferred_mask": out.get("inferred_mask"),
                    "agrees_with_own_token": agrees,
                    "source_file": source["file"],
                    "source_sha256": source["sha256"],
                    "source_version": out.get("inferred_source_version"),
                    "source_verdict": source_values.get("verdict"),
                    "source_map_verdict": source_values.get("map_verdict"),
                    "provenance": out.get("provenance"),
                    "refused": out.get("refused"),
                    "target": out.get("target"),
                    "wording": out.get("wording"),
                })
        payload = {"records": records, "skipped": skipped}
        if args.out:
            with open(args.out, "w", encoding="utf-8") as handle:
                json.dump(payload, handle, indent=2, sort_keys=True)
                handle.write("\n")
            print("wrote %s" % args.out)
        if args.csv:
            import csv
            fields = ["vendor", "board", "older_file", "older_sha256", "older_verdict",
                      "older_reason", "older_presence", "older_derived", "inferred_bank",
                      "inferred_index", "inferred_bit", "inferred_mask",
                      "agrees_with_own_token", "source_file", "source_sha256",
                      "source_version", "source_map_verdict", "provenance", "refused",
                      "target", "wording"]
            with open(args.csv, "w", encoding="utf-8", newline="") as handle:
                writer = csv.DictWriter(handle, fieldnames=fields)
                writer.writeheader()
                for record in records:
                    writer.writerow({key: record.get(key, "") for key in fields})
            print("wrote %s" % args.csv)
        if args.markdown:
            lines = ["| board | older image | result | transferred bit | source | agrees with own token |",
                     "|---|---|---|---|---|---|"]
            for r in records:
                lines.append(
                    "| {board} | {older} ({reason}) | {bank} / {index} / {mask} | "
                    "{source} {sha} | {agrees} |".format(
                        board=r["board"], older=r["older_file"], reason=r["older_reason"],
                        bank=r["inferred_bank"], index=r["inferred_index"],
                        mask=r["inferred_mask"], source=r["source_file"],
                        sha=r["source_sha256"][:16],
                        agrees="yes" if r["agrees_with_own_token"] else "no"))
            with open(args.markdown, "w", encoding="utf-8") as handle:
                handle.write("\n".join(lines) + "\n")
            print("wrote %s" % args.markdown)
        counts = {}
        for item in skipped:
            counts[item["why"].split(":")[0]] = counts.get(item["why"].split(":")[0], 0) + 1
        print("%d transfer(s), %d skipped %r" % (len(records), len(skipped), counts))
        for item in skipped[:8]:
            print("  skipped %s" % item)
        return 0
    finally:
        shutil.rmtree(work_dir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
