#!/usr/bin/env python3
"""Gate every per-VM-exit/per-tick DEBUG call in VmxExit.c behind SSE42HV_TRACE_EXITS.

Deliberately left un-gated: only DEBUG calls that immediately halt the CPU after
printing (triple fault, machine check, VM-entry-failure dump, HLT activity-state
failure, INVLPG-without-length, unhandled-exit-without-length).  Those cannot
repeat and are the only field diagnostics for a fatal stop.
"""
import io
import sys

PATH = r"work\Sse42HvDxe\VmxExit.c"

# (line of the DEBUG call, optional earlier line to open the #if before)
SITES = [
    (192, None), (219, None), (235, None), (341, None), (346, None),
    (405, None), (443, None), (580, None), (666, None),
    (916, None), (1032, None), (1091, None), (1110, None), (1136, None),
    (1141, None), (1191, None), (1220, None), (1264, None), (1306, None),
    (1806, None), (1940, None), (2101, None), (2272, None),
    (2284, None), (2346, None), (2363, None), (2387, None),
    (2687, None), (2739, None), (2824, None),
]

with io.open(PATH, "r", newline="", encoding="utf-8") as f:
    lines = f.readlines()

if lines and lines[0].startswith("\ufeff"):
    lines[0] = lines[0][1:]

def eol(s):
    return "\r\n" if s.endswith("\r\n") else "\n"

def stmt_end(idx):
    """Return index (0-based) of the last line of the DEBUG(...) statement."""
    depth = 0
    seen = False
    for i in range(idx, len(lines)):
        for ch in lines[i]:
            if ch == "(":
                depth += 1
                seen = True
            elif ch == ")":
                depth -= 1
        if seen and depth <= 0:
            return i
    raise SystemExit("unterminated DEBUG at line %d" % (idx + 1))

# sanity + resolve ranges
resolved = []
for dbg_line, start_override in SITES:
    idx = dbg_line - 1
    if "DEBUG ((" not in lines[idx]:
        raise SystemExit("line %d is not a DEBUG call: %r" % (dbg_line, lines[idx]))
    if lines[idx].count("#if") or "#endif" in lines[idx]:
        raise SystemExit("line %d already guarded" % dbg_line)
    first = idx if start_override is None else start_override - 1
    resolved.append((first, stmt_end(idx), dbg_line))

# insert bottom-up so earlier indices stay valid
for first, last, dbg_line in sorted(resolved, key=lambda r: -r[0]):
    if any("#if SSE42HV_TRACE_EXITS" in lines[k] for k in range(first, last + 1)):
        raise SystemExit("site %d already inside a TRACE_EXITS block" % dbg_line)
    indent = lines[first][: len(lines[first]) - len(lines[first].lstrip())]
    nl = eol(lines[first])
    lines.insert(last + 1, "%s#endif%s" % (indent, nl))
    lines.insert(first, "%s#if SSE42HV_TRACE_EXITS%s" % (indent, nl))

with io.open(PATH, "w", newline="", encoding="utf-8") as f:
    f.writelines(lines)

n_if = sum(1 for l in lines if l.strip() == "#if SSE42HV_TRACE_EXITS")
n_end = sum(1 for l in lines if l.strip() == "#endif")
print("gated %d DEBUG calls; #if TRACE_EXITS total=%d, #endif total=%d"
      % (len(resolved), n_if, n_end))
