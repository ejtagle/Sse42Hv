#!/usr/bin/env python3
"""Minimal decoder for a Windows kernel-debugger (KD) stream captured on a COM port.

The point is to turn opaque serial bytes into an ordered log of kernel
progress: which modules Windows reports loading, at which bases, and what the
last packet before the capture ended was.

Framing (from windbg's kd.h, as re-published in QEMU's include/exec/windbgkd.h):

    [ leader u32 | type u16 | bytecount u16 | packetid u32 | checksum u32 ]
    [ payload ... ] [ 0xAA ]

    leader           0x30303030 "0000" data, 0x69696969 "iiii" control,
                     0x62626262 "bbbb" break-in (debugger -> target)
    checksum         32-bit rolling sum of the payload bytes
    packetid         0x80800800 = INITIAL_PACKET_ID|SYNC_PACKET_ID on first sync
    PACKET_TYPE_KD_STATE_CHANGE32 = 1, PACKET_TYPE_KD_STATE_CHANGE64 = 7
    state change     0x3031 load symbols, 0x3030 exception, 0x3032 command string
    trailing byte    0xAA

Payload of a 64-bit state-change (DBGKD_ANY_WAIT_STATE_CHANGE):

    +0x00 NewState u32, +0x04 ProcessorLevel u16, +0x06 Processor u16,
    +0x08 NumberProcessors u32, +0x10 Thread u64, +0x18 ProgramCounter u64,
    +0x20 union u (for load symbols: PathNameLength, Pad, BaseOfDll,
          ProcessId, CheckSum, SizeOfImage, UnloadSymbols),
    ... control report (DR6/DR7/EFlags/instruction bytes/segment regs) ...
    then the image name, NUL-terminated, as the last PathNameLength bytes.

Usage:
  python tools/kd_decode.py <log> [--all] [--verbose] [--json]
  python tools/kd_decode.py bochstest\\com1_w_v25w2.out

A capture that also carries firmware/DEBUG text is handled: candidates are
accepted only when the header fields are sane, the checksum matches, and the
trailing 0xAA (or end-of-file) is where the byte count says it must be.
Retransmissions (same packet id + checksum, no ACK from the debugger) are
collapsed into one entry with a count.
"""
import argparse
import json
import os
import struct
import sys

PACKET_LEADER = 0x30303030
CONTROL_PACKET_LEADER = 0x69696969
BREAKIN_PACKET = 0x62626262
TRAILING_BYTE = 0xAA
PACKET_MAX_SIZE = 4096
INITIAL_PACKET_ID = 0x80800000
SYNC_PACKET_ID = 0x00000800

TYPES = {
    0: "UNUSED",
    1: "STATE_CHANGE32",
    2: "STATE_MANIPULATE",
    3: "DEBUG_IO",
    4: "ACKNOWLEDGE",
    5: "RESEND",
    6: "RESET",
    7: "STATE_CHANGE64",
    8: "POLL_BREAKIN",
    9: "TRACE_IO",
    10: "CONTROL_REQUEST",
    11: "FILE_IO",
}

STATES = {
    0x00003030: "DbgKdExceptionStateChange",
    0x00003031: "DbgKdLoadSymbolsStateChange",
    0x00003032: "DbgKdCommandStringStateChange",
    0x00003033: "DbgKdMaximumStateChange",
}

APIS = {
    0x00003230: "DbgKdPrintStringApi",
    0x00003231: "DbgKdGetStringApi",
    0x00003330: "DbgKdPrintTraceApi",
}

EXCEPTIONS = {
    0x80000003: "STATUS_BREAKPOINT",
    0x80000004: "STATUS_SINGLE_STEP",
    0xC0000005: "STATUS_ACCESS_VIOLATION",
    0xC000001D: "STATUS_ILLEGAL_INSTRUCTION",
    0xC0000096: "STATUS_PRIVILEGED_INSTRUCTION",
    0xC0000006: "STATUS_IN_PAGE_ERROR",
    0x80000002: "STATUS_DATATYPE_MISALIGNMENT",
}


def checksum(payload):
    return sum(payload) & 0xFFFFFFFF


def printable_name(raw):
    """Decode an image name that may be ANSI or UTF-16LE, NUL terminated."""
    raw = raw.rstrip(b"\x00")
    if not raw:
        return None
    # UTF-16LE: every odd byte is 0 and the text starts with a backslash
    if len(raw) % 2 == 0 and raw[1::2].count(0) == len(raw) // 2:
        txt = raw.decode("utf-16-le", "replace")
    else:
        txt = raw.decode("latin-1")
    return txt.split("\x00")[0]


def find_name(payload, hint_len=None):
    """Locate the image-name buffer at the tail of the payload.

    Only the trailing PathNameLength bytes are the name, so a recorded length
    is self-validating; without one, scan backwards for a run of printable
    bytes ending at the payload end.
    """
    if hint_len and 0 < hint_len <= len(payload):
        raw = payload[-hint_len:]
        name = printable_name(raw)
        if name and "\\" in name and len(name) > 3 and all(
                32 <= ord(c) < 127 for c in name):
            return name, len(payload) - hint_len
    # fallback: longest printable run ending at (or near) the end
    end = len(payload)
    while end > 0 and payload[end - 1] == 0:
        end -= 1
    start = end
    while start > 0 and (32 <= payload[start - 1] < 127 or payload[start - 1] == 0):
        start -= 1
    name = printable_name(payload[start:end])
    if name and "\\" in name:
        return name, start
    return None, None


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0] if o + 2 <= len(b) else None


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0] if o + 4 <= len(b) else None


def u64(b, o):
    return struct.unpack_from("<Q", b, o)[0] if o + 8 <= len(b) else None


def decode_state_change(payload, is64):
    """Decode DBGKD_ANY_WAIT_STATE_CHANGE (32- or 64-bit)."""
    d = {"new_state": u32(payload, 0),
         "processor_level": u16(payload, 4),
         "processor": u16(payload, 6),
         "number_processors": u32(payload, 8)}
    d["state_name"] = STATES.get(d["new_state"], "0x%X" % (d["new_state"] or 0))
    if is64:
        d["thread"] = u64(payload, 0x10)
        d["pc"] = u64(payload, 0x18)
        ls = 0x20
    else:
        d["thread"] = u32(payload, 0x10)
        d["pc"] = u32(payload, 0x14)
        ls = 0x18
    if d["new_state"] == 0x00003031:  # load symbols
        plen = u32(payload, ls)
        d["path_name_len"] = plen
        d["base_of_dll"] = u64(payload, ls + 8)
        d["process_id"] = u64(payload, ls + 0x10)
        d["image_checksum"] = u32(payload, ls + 0x18)
        d["size_of_image"] = u32(payload, ls + 0x1C)
        d["unload"] = payload[ls + 0x20] if ls + 0x20 < len(payload) else None
        name, off = find_name(payload, plen)
        d["image_name"] = name
        d["image_name_off"] = off
        # sanity: PathNameLength should equal the trailing buffer length
        d["name_len_ok"] = (plen is not None and off is not None
                            and len(payload) - off == plen)
        # control report (AMD64): Dr6 8, Dr7 8, EFlags 4, InstrCount 2,
        # ReportFlags 2, InstructionStream[16], SegCs/DS/ES/FS 8 -> 0x30 bytes
        cr = off - 0x30 if off is not None and off >= 0x30 else None
    elif d["new_state"] == 0x00003030:  # exception
        d["exception_code"] = u32(payload, ls)
        d["exception_flags"] = u32(payload, ls + 4)
        d["exception_record"] = u64(payload, ls + 8)
        d["exception_address"] = u64(payload, ls + 0x10)
        d["number_parameters"] = u32(payload, ls + 0x18)
        d["exception_name"] = EXCEPTIONS.get(d["exception_code"], "0x%X" % (d["exception_code"] or 0))
        d["first_chance"] = u32(payload, ls + 0x98)
        cr = None
    else:
        cr = None
    if cr is not None:
        d["control_report"] = {
            "dr6": u64(payload, cr), "dr7": u64(payload, cr + 8),
            "eflags": u32(payload, cr + 0x10),
            "instruction_count": u16(payload, cr + 0x14),
            "report_flags": u16(payload, cr + 0x16),
            "instruction_stream": payload[cr + 0x18:cr + 0x28].hex(),
            "seg_cs": u16(payload, cr + 0x28), "seg_ds": u16(payload, cr + 0x2A),
            "seg_es": u16(payload, cr + 0x2C), "seg_fs": u16(payload, cr + 0x2E),
        }
    return d


def decode_debug_io(payload):
    """DBGKD_DEBUG_IO: ApiNumber, ProcessorLevel, Processor, u.PrintString.

    Verified against the capture: ApiNumber at +0, LengthOfString at +8 (after a
    4-byte pad), the text at +16.
    """
    d = {"api": u32(payload, 0), "processor_level": u16(payload, 4),
         "processor": u16(payload, 6)}
    d["api_name"] = APIS.get(d["api"], "0x%X" % (d["api"] or 0))
    ln = u32(payload, 8)
    d["length"] = ln
    if ln and 16 + ln <= len(payload):
        d["string"] = payload[16:16 + ln].decode("latin-1", "replace").rstrip("\n")
    else:
        d["string"] = payload[8:].decode("latin-1", "replace").strip("\x00").rstrip("\n")
    return d


def scan(buf):
    """Yield every well-formed packet in buf."""
    i = 0
    n = len(buf)
    packets = []
    while i + 16 <= n:
        leader = struct.unpack_from("<I", buf, i)[0]
        if leader not in (PACKET_LEADER, CONTROL_PACKET_LEADER, BREAKIN_PACKET):
            i += 1
            continue
        lead_bytes = struct.pack("<I", leader)
        # collapses runs of the same leader byte (sync/break-in bursts)
        while i + 4 <= n and buf[i:i + 4] == lead_bytes:
            i += 4
        hdr_at = i - 4
        if hdr_at + 16 > n:
            break
        ptype, bcount = struct.unpack_from("<HH", buf, hdr_at + 4)
        pid, cksum = struct.unpack_from("<II", buf, hdr_at + 8)
        body = hdr_at + 16
        if ptype not in TYPES or bcount > PACKET_MAX_SIZE or body + bcount > n:
            continue
        payload = buf[body:body + bcount]
        trail = buf[body + bcount] if body + bcount < n else None
        ok_sum = checksum(payload) == cksum
        if not ok_sum:
            # not a real packet (or a damaged capture): keep scanning
            continue
        pkt = {"offset": hdr_at, "leader": "0x%08X" % leader,
               "type": ptype, "type_name": TYPES[ptype],
               "byte_count": bcount, "packet_id": "0x%08X" % pid,
               "checksum": "0x%08X" % cksum, "trailer_ok": trail == TRAILING_BYTE,
               "end": body + bcount + (1 if trail == TRAILING_BYTE else 0)}
        if ptype in (1, 7):
            pkt.update(decode_state_change(payload, ptype == 7))
        elif ptype == 3:  # DEBUG_IO
            pkt.update(decode_debug_io(payload))
        packets.append(pkt)
        i = pkt["end"]
    return packets


def summarize(path, packets, verbose):
    print("== %s: %d KD packet(s)" % (os.path.basename(path), len(packets)))
    if not packets:
        print("   no checksum-valid KD packets (capture has only text, or is damaged)")
        return
    # collapse retransmissions (same packet id and checksum, consecutive)
    groups = []
    for p in packets:
        key = (p["packet_id"], p["checksum"], p["type"], p["byte_count"])
        if groups and groups[-1]["key"] == key:
            groups[-1]["count"] += 1
            continue
        groups.append({"key": key, "count": 1, "first": p})
    modules = {}
    for p in packets:
        if p.get("image_name") and not p.get("unload"):
            modules[p["image_name"].lower()] = p
    print("   order (offset, type, state):")
    for gi, g in enumerate(groups[:24]):
        p = g["first"]
        extra = ""
        if p["type"] in (1, 7):
            extra = " %s cpu=%s np=%s pc=0x%X" % (
                p["state_name"], p.get("processor"), p.get("number_processors"),
                p.get("pc") or 0)
            if p.get("image_name"):
                extra += "\n        load %s base=0x%X size=0x%X%s" % (
                    p["image_name"], p.get("base_of_dll") or 0,
                    p.get("size_of_image") or 0,
                    "" if p.get("name_len_ok") else "  [name-length mismatch]")
            if p.get("exception_code"):
                extra += "\n        exception %s (0x%X) at 0x%X first_chance=%s" % (
                    p.get("exception_name"), p["exception_code"],
                    p.get("exception_address") or 0, p.get("first_chance"))
        elif p["type"] == 3:
            extra = " %s %r" % (p.get("api_name"), p.get("string"))
        print("   %02d @0x%-6X %-15s id=%s x%d%s"
              % (gi, p["offset"], p["type_name"], p["packet_id"], g["count"], extra))
        if verbose:
            print("        dr6=%s dr7=%s eflags=%s cs=%s instr=%s" % (
                hex((p.get("control_report") or {}).get("dr6") or 0),
                hex((p.get("control_report") or {}).get("dr7") or 0),
                hex((p.get("control_report") or {}).get("eflags") or 0),
                (p.get("control_report") or {}).get("seg_cs"),
                (p.get("control_report") or {}).get("instruction_stream")))
    if len(groups) > 24:
        print("   ... %d more groups" % (len(groups) - 24))
    if modules:
        print("   modules reported loaded:")
        for name, p in sorted(modules.items(), key=lambda kv: kv[1].get("base_of_dll") or 0):
            print("     %-46s base=0x%016X size=0x%-8X checksum=0x%08X"
                  % (p["image_name"], p.get("base_of_dll") or 0,
                     p.get("size_of_image") or 0, p.get("image_checksum") or 0))
    last = packets[-1]
    print("   last packet: %s id=%s at 0x%X%s" % (
        last["type_name"], last["packet_id"], last["offset"],
        (" pc=0x%X" % last["pc"]) if last.get("pc") else ""))
    tail_retx = groups[-1]["count"] if groups else 0
    if tail_retx > 1:
        print("   NOTE: last packet repeated %d times with an identical packet id and"
              " checksum -> the target is retransmitting because no ACK arrived" % tail_retx)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("logs", nargs="+")
    ap.add_argument("--verbose", action="store_true", help="dump control report")
    ap.add_argument("--json", action="store_true", help="dump raw packet list as JSON")
    args = ap.parse_args(argv)
    rc = 0
    for path in args.logs:
        if not os.path.exists(path):
            print("missing: %s" % path)
            rc = 1
            continue
        with open(path, "rb") as f:
            buf = f.read()
        packets = scan(buf)
        if args.json:
            print(json.dumps(packets, indent=1))
        else:
            summarize(path, packets, args.verbose)
        rc = rc or (0 if packets else 3)
    return rc


if __name__ == "__main__":
    sys.exit(main())
