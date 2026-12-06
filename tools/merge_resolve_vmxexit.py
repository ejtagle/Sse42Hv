#!/usr/bin/env python3
"""Resolve the single VmxExit.c conflict by keeping BOTH sides.

Both sides rewrote the same dispatcher-tail block (`if (Action ==
ExitActionResume) { ... }`) and git aligned the two closing braces, so the
conflict region contains, for each side, everything except the final `}`.
Keeping both therefore means: ours + one `}` to close our block + a merge note +
theirs, and the shared `}` that follows the conflict closes theirs.

Nothing is retyped: both sides are copied byte-for-byte out of the conflicted
file (line endings included), so no line can be dropped or altered by the
resolution itself.
"""
import io
import sys

PATH = r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-m2\VmxExit.c"

NOTE = [
    "// ---------------------------------------------------------------------",
    "// MERGE NOTE (v32 A1 + v33 P1.1).  Two changes both belonged at this",
    "// dispatcher tail; both are kept, and the order between them is fixed:",
    "// arm/disarm the VM86 external-interrupt pair FIRST, deliver a pending",
    "// root NMI LAST.",
    "//",
    "// Why that order:",
    "//   * The two are independent by construction.  VmxSetVm86InterruptArming()",
    "//     writes only VMCS_CTRL_PIN and VMCS_CTRL_EX; VmxDeliverPendingRootNmi()",
    "//     writes only VMCS_CTRL_ENTRY_INTERRUPT_INFO and ENTRY_INSTR_LENGTH.  No",
    "//     VMCS field is written by both, so neither can undo the other.",
    "//   * v33's contract is that the NMI delivery is the last writer of the",
    "//     entry-interruption-information field (\"after every other handler has",
    "//     decided this exit's own injection\"), so it goes second.",
    "//   * The guards are disjoint by construction too: the arming block arms",
    "//     exactly when GuestVm86Mode/SipiVm86Guest/WakeVm86Phase is set, and",
    "//     VmxDeliverPendingRootNmi() refuses - defers, never drops - for those",
    "//     same three flags.  While the intercept is armed an NMI is therefore",
    "//     never injected, and while an NMI is delivered the intercept is off.",
    "//   * Cost: each block short-circuits on one compare (IntrExitArmed already",
    "//     correct / no root NMI pending), so the merged tail adds two",
    "//     load-compare branches per resume and no VMREAD/VMWRITE pair.",
    "// ---------------------------------------------------------------------",
    "//",
]


def main():
    with io.open(PATH, "r", encoding="utf-8", newline="") as f:
        text = f.read()

    nl = "\r\n" if "\r\n" in text else "\n"
    lines = text.splitlines(keepends=True)

    def idx(pred, start=0):
        for i in range(start, len(lines)):
            if pred(lines[i].rstrip("\r\n")):
                return i
        raise SystemExit("marker not found")

    a = idx(lambda s: s.startswith("<<<<<<< "))
    m = idx(lambda s: s == "=======", a)
    e = idx(lambda s: s.startswith(">>>>>>> "), m)

    ours = "".join(lines[a + 1:m])
    theirs = "".join(lines[m + 1:e])

    # sanity: ours ends by closing the inner `if (ArmCtx->...)`; theirs ends
    # with the NMI call.  Neither has its own closing brace for the Action
    # block - that is the shared line right after the conflict.
    assert ours.rstrip().endswith("}"), repr(ours[-120:])
    assert theirs.rstrip().endswith(");"), repr(theirs[-120:])
    assert ours.count("{") - ours.count("}") == 1, "ours opens the Action block"
    assert theirs.count("{") - theirs.count("}") == 1, "theirs opens the Action block"

    note = "".join("    " + l + nl for l in NOTE)
    replacement = ours + "    }" + nl + nl + note + theirs

    out = "".join(lines[:a]) + replacement + "".join(lines[e + 1:])

    assert out.count("{") == out.count("}"), (
        "unbalanced: %d { vs %d }" % (out.count("{"), out.count("}")))
    for marker in ("<<<<<<< ", ">>>>>>> ", nl + "=======" + nl):
        assert marker not in out, marker

    with io.open(PATH, "w", encoding="utf-8", newline="") as f:
        f.write(out)

    print("resolved with newline %r: ours %d B + note %d B + theirs %d B"
          % (nl, len(ours), len(note), len(theirs)))
    print("no conflict markers left; braces balanced (%d pairs)" % out.count("{"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
