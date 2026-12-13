#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Eduardo José Tagle <ejtagle@hotmail.com>
# SPDX-License-Identifier: LicenseRef-Sse42Hv-Disclosure-1.0
"""Tie the KAT oracle-row counts to the documents that quote them.

The boot KAT walks generated tables whose sizes are macro constants in the
generated headers:

    EmulatorKATSse41.h    mSse41Kat       SSE41_KAT_COUNT      1048 rows
    EmulatorKATPcmpxstr.h mPcmpxstrKat    PCMPXSTR_KAT_COUNT   1049 rows
    EmulatorKATPopcnt.h   mPopcntKat      POPCNT_KAT_COUNT       17 rows

README.md, SSE41.md and the EmulatorKAT.c header quote those numbers.  The
1,048-vs-1,049-vs-1,061 drift happened because the same count was maintained
by hand in three places and one of them (the EmulatorKAT.c header) was never
updated when the generator was fixed.  A C initializer that is one row short
is not a build error either: it zero-fills, and the declared array size still
matches the macro, so ARRAY_SIZE stays right while the table loses a row.

The ``STATIC_ASSERT (ARRAY_SIZE (mXxx) == XXX_KAT_COUNT)`` lines in
EmulatorKAT.c are **tautological** and do not verify the table length: the
array is declared with ``XXX_KAT_COUNT`` as its bound, so ARRAY_SIZE always
equals it, and a short initializer list zero-fills the remainder instead of
shrinking the array.  They document intent only.  This checker is what
actually counts initializers; a future reader should not read the assert as
proof that the table has the advertised number of rows.

This checker is build-free and fails on any of those conditions:

  * a macro disagrees with the number of rows actually initialised;
  * one live document quotes a different number than the macro;
  * the boot log line that carries the count in CI has disappeared.

Run it from anywhere:  python3 tools/kat_row_counts.py
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# (header, array, macro)
TABLES = [
    ("EmulatorKATSse41.h", "mSse41Kat", "SSE41_KAT_COUNT"),
    ("EmulatorKATPcmpxstr.h", "mPcmpxstrKat", "PCMPXSTR_KAT_COUNT"),
    ("EmulatorKATPopcnt.h", "mPopcntKat", "POPCNT_KAT_COUNT"),
]

# (file, regex, table, human description).  The regex must capture the number
# in the sentence the document uses to quote the count.  If a document is
# reworded the check fails rather than silently stopping checking the number.
DOC_CLAIMS = [
    (
        "README.md",
        r"replayed from the ([\d,]+) rows of its generated oracle table",
        "SSE41_KAT_COUNT",
        "README: the SSE4.1 table rows replayed at boot",
    ),
    (
        "README.md",
        r"The separate PCMPxSTRx table has ([\d,]+) rows",
        "PCMPXSTR_KAT_COUNT",
        "README: the separate PCMPxSTRx table rows",
    ),
    (
        "SSE41.md",
        r"replays the \*\*([\d,]+) rows\*\* of the SSE4.1 oracle table",
        "SSE41_KAT_COUNT",
        "SSE41.md: the SSE4.1 oracle table rows",
    ),
    (
        "SSE41.md",
        r"separate\s+table with \*\*([\d,]+) rows\*\*",
        "PCMPXSTR_KAT_COUNT",
        "SSE41.md: the separate PCMPxSTRx table rows",
    ),
    (
        "EmulatorKAT.c",
        r"the ([\d,]+)-row oracle table in\s+EmulatorKATSse41\.h",
        "SSE41_KAT_COUNT",
        "EmulatorKAT.c header: the SSE4.1 oracle table rows",
    ),
    (
        "EmulatorKAT.c",
        r"separate ([\d,]+)-row table",
        "PCMPXSTR_KAT_COUNT",
        "EmulatorKAT.c header: the separate PCMPxSTRx table rows",
    ),
]


def fail(message):
    print("FAIL: " + message)
    sys.exit(1)


def read(path):
    # The driver's sources live in module trees under hw/ since 2026-12-12;
    # the root fallback keeps this checker usable on an older checkout.
    for base in (ROOT / "hw" / "emu", ROOT):
        candidate = base / path
        if candidate.exists():
            return candidate.read_text(encoding="utf-8", errors="replace")
    fail("cannot read %s" % path)


def macro_value(text, macro, path):
    match = re.search(r"#define\s+" + re.escape(macro) + r"\s+(\d+)", text)
    if not match:
        fail("%s: #define %s not found" % (path, macro))
    return int(match.group(1))


def initializer_rows(text, array, path):
    """Count the top-level element initialisers of a C array.

    The rows are generated, one element per line, but this counts braces
    rather than lines so a re-wrapped generated table still counts right.
    """
    match = re.search(r"\b" + re.escape(array) + r"\s*\[[^\]]*\]\s*=\s*\{", text)
    if not match:
        fail("%s: array %s not found" % (path, array))

    i = match.end() - 1  # the array's opening brace
    depth = 0
    rows = 0
    quote = None
    comment = None  # "line" or "block"
    while i < len(text):
        ch = text[i]
        nxt = text[i + 1] if i + 1 < len(text) else ""
        if comment == "line":
            if ch == "\n":
                comment = None
            i += 1
            continue
        if comment == "block":
            if ch == "*" and nxt == "/":
                comment = None
                i += 2
                continue
            i += 1
            continue
        if quote:
            if ch == "\\":
                i += 2
                continue
            if ch == quote:
                quote = None
            i += 1
            continue
        if ch == "/" and nxt == "/":
            comment = "line"
            i += 2
            continue
        if ch == "/" and nxt == "*":
            comment = "block"
            i += 2
            continue
        if ch in "\"'":
            quote = ch
            i += 1
            continue
        if ch == "{":
            if depth == 0:
                depth = 1
            elif depth == 1:
                rows += 1
                depth = 2
            else:
                depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return rows
        i += 1
    fail("%s: unterminated initialiser for %s" % (path, array))


def number(text):
    return int(text.replace(",", ""))


def main():
    counts = {}
    problems = []
    for header, array, macro in TABLES:
        text = read(header)
        declared = macro_value(text, macro, header)
        initialised = initializer_rows(text, array, header)
        counts[macro] = declared
        status = "ok" if declared == initialised else "MISMATCH"
        print("%-28s %-18s macro=%-5d rows=%-5d %s"
              % (header, macro, declared, initialised, status))
        if declared != initialised:
            problems.append(
                "%s: %s says %d but %s initialises %d rows"
                % (header, macro, declared, array, initialised))

    print()
    for path, pattern, macro, description in DOC_CLAIMS:
        text = read(path)
        match = re.search(pattern, text)
        if not match:
            problems.append(
                "%s: cannot find the sentence that quotes %s (%s)"
                % (path, macro, description))
            print("%-40s NOT FOUND  %s" % (path, description))
            continue
        claimed = number(match.group(1))
        expected = counts[macro]
        status = "ok" if claimed == expected else "MISMATCH"
        print("%-22s claims=%-6d %-6s %s"
              % (path, claimed, status, description))
        if claimed != expected:
            problems.append(
                "%s: claims %d but %s is %d (%s)"
                % (path, claimed, macro, expected, description))

    # The boot log is what carries the number in CI's COM2 capture; the
    # documents promise that line exists, so keep them honest together.
    kat_text = read("EmulatorKAT.c")
    if not re.search(r'"\[KAT\] %lu SSE4\.1 oracle rows\\n"', kat_text):
        problems.append(
            "EmulatorKAT.c: the '[KAT] %lu SSE4.1 oracle rows' boot line is gone")

    print()
    if problems:
        for problem in problems:
            print("FAIL: " + problem)
        print("\nKAT row counts are inconsistent; update the document or the "
              "generated table together.")
        return 1
    print("KAT row counts: tables, macros, documents and the boot log agree.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
