#!/usr/bin/env python3
"""Pull the bugcheck parameters + module bases out of a KD serial capture.

The ACK client (tools/kd_ack.py) stores every byte the target sent on COM1 in
serial.log.  When the kernel bugchecks with a debugger attached it prints

    *** Fatal System Error: 0x000000d1 (0x...,0x...,0x...,0x...)

through KdPrint (a DEBUG_IO packet), and the load-symbols state changes give
the runtime base of every module, which is what turns the fourth parameter
(the faulting instruction address) into module!symbol+offset.

Usage:
  python tools/kd_fatal.py symbols/kd/<tag>/kdclient/serial.log [--module WimFsf.sys]
"""
import argparse
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import kd_decode  # noqa: E402

FATAL_RE = re.compile(
    r"\*\*\* Fatal System Error:\s*0x([0-9A-Fa-f]+)\s*\(([^)]*)\)", re.S)
CODE_NAMES = {0xD1: "DRIVER_IRQL_NOT_LESS_OR_EQUAL"}


def text_of(path):
    with open(path, "rb") as f:
        return f.read().decode("latin-1", "replace")


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--module", default="WimFsf.sys")
    a = ap.parse_args(argv)
    if not os.path.exists(a.log):
        print("missing %s" % a.log)
        return 2

    txt = text_of(a.log)
    with open(a.log, "rb") as f:
        pkts = kd_decode.scan(f.read())

    print("== %s: %d valid KD packet(s), %d bytes" % (
        os.path.basename(a.log), len(pkts), len(txt)))

    print("== raw-text search for the fatal-error report")
    hits = list(FATAL_RE.finditer(txt))
    if not hits:
        # the string may be split by packet boundaries; show any fragment
        for m in re.finditer(r"Fatal System Error", txt):
            print("   fragment @0x%X: %r" % (m.start(), txt[m.start():m.start() + 160]))
        if not re.search(r"Fatal System Error", txt):
            print("   none")
    for m in hits:
        code = int(m.group(1), 16)
        args = [x.strip() for x in m.group(2).split(",")]
        print("   *** Fatal System Error: 0x%08X (%s)" % (code, ", ".join(args)))
        print("   stop code: 0x%X  %s" % (code, CODE_NAMES.get(code, "?")))
        for i, x in enumerate(args, 1):
            try:
                print("   arg%d = %s" % (i, x))
            except Exception:
                pass

    print("== DEBUG_IO strings (kernel print channel)")
    n = 0
    for p in pkts:
        if p["type"] == 3:
            s = (p.get("string") or "")
            if s:
                n += 1
                print("   %s" % s[:400])
    print("   (%d non-empty)" % n)

    print("== modules reported loaded")
    mods = {}
    for p in pkts:
        if p.get("image_name") and p.get("base_of_dll") and not p.get("unload"):
            mods[p["image_name"].lower()] = p
    for name, p in sorted(mods.items(), key=lambda kv: kv[1]["base_of_dll"]):
        print("   %-46s base=0x%016X size=0x%-6X cksum=0x%08X" % (
            p["image_name"], p["base_of_dll"], p.get("size_of_image") or 0,
            p.get("image_checksum") or 0))

    want = a.module.lower()
    print("== %s load-symbols packet(s)" % a.module)
    found = [p for p in pkts if (p.get("image_name") or "").lower().endswith(want)]
    for p in found:
        print("   base=0x%016X size=0x%X cksum=0x%08X name=%r pktid=%s" % (
            p.get("base_of_dll") or 0, p.get("size_of_image") or 0,
            p.get("image_checksum") or 0, p.get("image_name"),
            p.get("packet_id")))
    if not found:
        print("   NOT REPORTED (module may have unloaded or the packet was missed)")

    print("== exception state changes")
    for p in pkts:
        if p.get("new_state") == 0x3030:
            print("   pc=0x%X exc=%s(0x%X) addr=0x%X first_chance=%s" % (
                p.get("pc") or 0, p.get("exception_name"),
                p.get("exception_code") or 0, p.get("exception_address") or 0,
                p.get("first_chance")))

    print("== last 8 packets")
    for p in pkts[-8:]:
        extra = ""
        if p.get("image_name"):
            extra = " load %s base=0x%X" % (p["image_name"], p.get("base_of_dll") or 0)
        elif p.get("string"):
            extra = " %r" % (p["string"][:120],)
        elif p.get("pc"):
            extra = " pc=0x%X" % p["pc"]
        print("   %-15s id=%s%s" % (p["type_name"], p["packet_id"], extra))

    print("== client continue/ack summary")
    ev = os.path.join(os.path.dirname(a.log), "kd_events.txt")
    if os.path.exists(ev):
        cont = acks = 0
        with open(ev, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                if "-> CONTINUE" in line:
                    cont += 1
                elif "-> ACK" in line:
                    acks += 1
        print("   ACKs=%d CONTINUEs=%d (%s)" % (acks, cont, ev))
    return 0 if hits else 3


if __name__ == "__main__":
    sys.exit(main())
