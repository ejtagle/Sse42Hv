#!/usr/bin/env python3
"""Compare the KAT result sets of two driver profiles.

A KAT that passes in one profile and fails in another means one of the two
profiles is not testing the code it claims to test (a PCD or build flag changed
the behaviour under test) - or that the test is not deterministic.  Both are
defects.  This tool makes the comparison mechanical: given two COM2 captures
that contain ``[KAT] PASS <LABEL>`` / ``[KAT] FAIL <LABEL>: <detail>`` lines and
the harness summary, it exits non-zero unless the summaries, the label sets and
every label's outcome are identical, with zero failures on both sides.

Usage:
    python3 tools/kat_profile_guard.py --prod rig/com2_prod.out \\
        --diag rig/com2_diag.out [--json out/kat-profile-guard.json]

The caller (``.github/workflows/rig.yml`` job ``kat-profiles``, or a developer
running the two local rigs) supplies captures from the same source tree, one
built with the shipping PCD set and one with the diagnostic PCD set
(``-DSSE42HV_DEBUG_CHECKS=1`` + ``PcdDebugPropertyMask=0x7`` + the INFO print
level).  The tool never decides that a failure is acceptable: any failed test
is a failure here, on either side.

One exception is defined and reported, not silent: a label in
``DIAG_ONLY_ALLOWED`` may exist only in the diagnostic capture.  Those are
detectors whose *code* is compiled only with ``SSE42HV_DEBUG_CHECKS`` and whose
KAT only proves the detector ran - there is no shipping counterpart to compare
against.  The allow-list, with the reason for each entry, is printed and written
to the JSON, and the direction that matters is still strict: a label present in
the shipping capture and missing from the diagnostic one is always an error
(the diagnostic build dropped a test the shipping build runs).
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

PASS_RE = re.compile(r"\[KAT\]\s+PASS\s+([A-Za-z0-9_.-]+)")
FAIL_RE = re.compile(r"\[KAT\]\s+FAIL\s+([A-Za-z0-9_.-]+)")
SUMMARY_RE = re.compile(
    r"\[KAT\]\s+===\s+Summary:\s+(\d+)\s+passed,\s+(\d+)\s+failed\s+==="
)

#
# Labels that exist ONLY in the diagnostic profile, by design, each with the
# reason.  This is a policy decision, not a loophole: the guard's rule is that
# one *test* must give the same answer in both profiles, and a detector whose
# code is compiled out of the shipping build is not a different answer - it is
# an extra check with no shipping counterpart.  Anything else stays an error,
# and a prod-only label is always an error.  Keep the list short and justified;
# a test that merely *happens* to differ must be fixed, not added here.
#
DIAG_ONLY_ALLOWED = {
    "RIP_PROGRESS": (
        "the VM-exit RIP-progress detector and its proof-of-run KAT are inside "
        "#if SSE42HV_DEBUG_CHECKS (VmxExit.c, 'Deliberately excluded' comment "
        "block); the shipping build has no such code, so there is no shipping "
        "label to compare - it is a diagnostic, not a behaviour under test"
    ),
}


@dataclass
class ProfileResult:
    name: str
    path: str
    passed_total: int | None = None
    failed_total: int | None = None
    results: dict[str, str] = field(default_factory=dict)
    details: dict[str, str] = field(default_factory=dict)
    duplicates: list[str] = field(default_factory=list)


def parse_capture(path: Path, name: str) -> ProfileResult:
    result = ProfileResult(name=name, path=str(path))
    text = path.read_text(encoding="utf-8", errors="replace")
    for raw in text.splitlines():
        line = raw.strip()
        match = PASS_RE.search(line)
        if match:
            label = match.group(1)
            _record(result, label, "PASS", "")
            continue
        match = FAIL_RE.search(line)
        if match:
            label = match.group(1)
            detail = line.split(str(label), 1)[1].lstrip(": ").strip()
            _record(result, label, "FAIL", detail)
            continue
        match = SUMMARY_RE.search(line)
        if match:
            result.passed_total = int(match.group(1))
            result.failed_total = int(match.group(2))
    return result


def _record(result: ProfileResult, label: str, outcome: str, detail: str) -> None:
    previous = result.results.get(label)
    if previous is not None and previous != outcome:
        result.duplicates.append(
            "%s reported %s and then %s" % (label, previous, outcome)
        )
    if previous is not None and previous == outcome:
        # The same label twice with the same outcome is only a duplicate if the
        # harness reuses a label intentionally; record it, the caller decides.
        if label not in result.duplicates:
            result.duplicates.append("%s reported twice (%s)" % (label, outcome))
    result.results[label] = outcome
    if detail:
        result.details[label] = detail


def compare(prod: ProfileResult, diag: ProfileResult) -> list[str]:
    errors: list[str] = []

    if prod.passed_total is None or prod.failed_total is None:
        errors.append("%s: no '[KAT] === Summary: ... ===' line" % prod.name)
    if diag.passed_total is None or diag.failed_total is None:
        errors.append("%s: no '[KAT] === Summary: ... ===' line" % diag.name)

    for result in (prod, diag):
        if result.failed_total not in (None, 0):
            errors.append(
                "%s: %d KAT failure(s) - every failure is a defect"
                % (result.name, result.failed_total)
            )
        for duplicate in result.duplicates:
            errors.append("%s: %s" % (result.name, duplicate))
        if not result.results:
            errors.append("%s: parsed no PASS/FAIL labels" % result.name)

    if not prod.results or not diag.results:
        return errors

    prod_only = sorted(set(prod.results) - set(diag.results))
    diag_only = sorted(set(diag.results) - set(prod.results))
    for label in prod_only:
        errors.append("only in %s: %s" % (prod.name, label))
    for label in diag_only:
        if label in DIAG_ONLY_ALLOWED:
            continue
        errors.append("only in %s: %s" % (diag.name, label))

    for label in sorted(set(prod.results) & set(diag.results)):
        if prod.results[label] != diag.results[label]:
            errors.append(
                "%s: %s in %s, %s in %s"
                % (label, prod.results[label], prod.name,
                   diag.results[label], diag.name)
            )

    if prod.passed_total is not None and diag.passed_total is not None:
        if prod.passed_total != diag.passed_total:
            errors.append(
                "summary totals differ: %s %d passed / %s %d passed"
                % (prod.name, prod.passed_total, diag.name, diag.passed_total)
            )
    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prod", required=True, type=Path,
                        help="COM2 capture of the shipping profile")
    parser.add_argument("--diag", required=True, type=Path,
                        help="COM2 capture of the diagnostic profile")
    parser.add_argument("--json", type=Path, default=None,
                        help="write the comparison result as JSON")
    args = parser.parse_args(argv)

    prod = parse_capture(args.prod, "prod")
    diag = parse_capture(args.diag, "diag")
    errors = compare(prod, diag)

    payload = {
        "prod": {
            "path": prod.path,
            "passed": prod.passed_total,
            "failed": prod.failed_total,
            "labels": len(prod.results),
            "failures": sorted(k for k, v in prod.results.items() if v == "FAIL"),
        },
        "diag": {
            "path": diag.path,
            "passed": diag.passed_total,
            "failed": diag.failed_total,
            "labels": len(diag.results),
            "failures": sorted(k for k, v in diag.results.items() if v == "FAIL"),
        },
        "identical": not errors,
        "errors": errors,
        "diag_only_allowed": {
            label: DIAG_ONLY_ALLOWED[label]
            for label in sorted(set(diag.results) - set(prod.results))
            if label in DIAG_ONLY_ALLOWED
        },
    }
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")

    print("KAT PROFILE GUARD: %s" % ("PASS" if not errors else "FAIL"))
    for mode, result in (("prod", prod), ("diag", diag)):
        print(
            "  %-4s: %s passed, %s failed, %d label(s)%s"
            % (
                mode,
                result.passed_total if result.passed_total is not None else "?",
                result.failed_total if result.failed_total is not None else "?",
                len(result.results),
                (" failures=" + ",".join(payload[mode]["failures"]))
                if payload[mode]["failures"]
                else "",
            )
        )
    for label, reason in payload["diag_only_allowed"].items():
        print("  allowed diag-only label: %s (%s)" % (label, reason))
    for error in errors:
        print("  - %s" % error)
    return 0 if not errors else 1


if __name__ == "__main__":
    sys.exit(main())
