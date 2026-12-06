#!/usr/bin/env python3
"""MANIFEST.sha256 integrity gate (CI, see docs/CI.md).

What this asserts, and why:

  * the manifest PARSES - every non-comment line is exactly
    ``<64 hex chars><two spaces><relative path>``.  A malformed line means the
    machine-readable inventory is broken, and the hashes below it cannot be
    trusted to identify anything.
  * there are no DUPLICATE paths - two entries for one artifact means one of
    them is stale, and a reader cannot tell which hash is authoritative.
  * every artifact that is PRESENT in the checkout matches its recorded
    SHA256.  Almost all of the 89 artifacts are deliberately not in git (disk
    images, WinPE payloads, upstream trees), so a missing artifact is normal:
    it is reported, counted, and does NOT fail the job.
  * the 89 large artifacts are all outside the repository, so in a clean CI
    checkout this gate normally verifies zero files.  It still matters: as
    soon as someone adds a tracked artifact to the manifest, its hash is
    enforced, and a typo/duplicate is caught on every push.

Exit status: 0 when the manifest is well formed and every present file
matches; 1 otherwise.
"""

import hashlib
import os
import re
import sys

LINE_RE = re.compile(r"^([0-9A-Fa-f]{64})  (.+)$")


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def main():
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    manifest_path = os.path.join(root, "MANIFEST.sha256")

    if not os.path.isfile(manifest_path):
        print("ERROR: MANIFEST.sha256 is missing")
        return 1

    with open(manifest_path, "r", encoding="utf-8-sig", errors="replace") as handle:
        lines = handle.read().splitlines()

    errors = []
    seen = set()
    verified = []
    missing = []
    entries = 0

    for lineno, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue

        match = LINE_RE.match(line)
        if match is None:
            errors.append("line %d: not '<sha256>  <path>': %r" % (lineno, raw))
            continue

        digest, relative = match.group(1).lower(), match.group(2).strip()
        entries += 1

        if relative in seen:
            errors.append("line %d: duplicate path %r" % (lineno, relative))
            continue
        seen.add(relative)

        if os.path.isabs(relative) or relative.startswith("../") or "/../" in relative:
            errors.append("line %d: path escapes the checkout: %r"
                          % (lineno, relative))
            continue

        path = os.path.join(root, *relative.split("/"))
        if not os.path.isfile(path):
            missing.append(relative)
            continue

        actual = sha256_of(path)
        if actual != digest:
            errors.append("line %d: %s: sha256 %s, manifest says %s"
                          % (lineno, relative, actual, digest))
        else:
            verified.append(relative)

    print("manifest entries      : %d" % entries)
    print("distinct paths        : %d" % len(seen))
    print("present and verified  : %d" % len(verified))
    print("absent (not in git)   : %d" % len(missing))
    for name in verified:
        print("  verified  %s" % name)

    if errors:
        print("\nMANIFEST CHECK FAILED")
        for message in errors:
            print("  " + message)
        return 1

    print("\nMANIFEST CHECK: clean (%d parsed, 0 duplicates, 0 hash mismatches)"
          % entries)

    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as handle:
            handle.write("### MANIFEST.sha256\n\n")
            handle.write("| parsed | present+verified | absent (not in git) | duplicates |\n")
            handle.write("|---|---|---|---|\n")
            handle.write("| %d | %d | %d | 0 |\n"
                         % (entries, len(verified), len(missing)))

    return 0


if __name__ == "__main__":
    sys.exit(main())
