#!/usr/bin/env python3
"""Minimal Windows KD *debugger* stub: ACK the target's packets and continue it.

Route 2 of the "get the kernel past its initial break" task: the test image
keeps KD enabled, and this host-side stub supplies the missing debugger.

Only what is needed to resume the kernel and let it report further state
changes (module load, bugcheck):

  * target packets are parsed with the framing in tools/kd_decode.py
    (leader 0x30303030 data / 0x69696969 control, u16 type, u16 bytecount,
     u32 packet id, u32 checksum = byte sum of payload, 0xAA trailer);
  * every valid target data packet is acknowledged with a control packet
    PACKET_TYPE_KD_ACKNOWLEDGE (4), 16 bytes, id = received id with
    SYNC_PACKET_ID cleared (what the target's KdReceivePacket compares against;
    control packets carry no trailing byte -- ReactOS KdpSendControlPacket
    sends sizeof(KD_PACKET) only);
  * after a state change (type 1/7) the target waits for a
    PACKET_TYPE_KD_STATE_MANIPULATE (2) carrying DBGKD_MANIPULATE_STATE64
    (0x38 bytes, union at +0x10) with ApiNumber = DbgKdContinueApi (1) and
    ContinueStatus = STATUS_SUCCESS.  It is sent once the target has been
    silent for a moment, so a state change that is not followed by a wait
    cannot pollute the stream, and it is retried with the other packet id
    (RemotePacketId toggles per accepted debugger data packet) until the
    target ACKs it.

COM1 transport: Bochs serial `pipe-server` (this Bochs build has
BX_HAVE_SELECT=0, so the socket backend cannot receive host->guest bytes at
all).  Bochs creates a byte-mode duplex named pipe; we connect with CreateFileW
and use PeekNamedPipe()+ReadFile()/WriteFile(), exactly like the device does.

Usage:
  python tools/kd_ack.py --pipe "\\\\.\\pipe\\kdcom1" --out symbols/kd/kd5 [--seconds 1500]

Parallel rigs (one instance per tag, several instances at once):
  python tools/kd_ack.py --tag par_a1 [--seconds 900]
  # -> pipe \\\\.\\pipe\\kdcom1_par_a1, evidence symbols/kd/par_a1/kdclient,
  #    and <out>/PIPE.txt records which pipe this client attached to.
  # --pipe / --out still override; every pre-existing invocation is unchanged.
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import os
import re
import socket
import struct
import sys
import time

LEADER_DATA = 0x30303030
LEADER_CTRL = 0x69696969
TRAILER = 0xAA
INITIAL_PACKET_ID = 0x80800000
SYNC_PACKET_ID = 0x00000800

GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
OPEN_EXISTING = 3

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.CreateFileW.restype = wt.HANDLE
k32.CreateFileW.argtypes = [wt.LPCWSTR, wt.DWORD, wt.DWORD, ctypes.c_void_p,
                            wt.DWORD, wt.DWORD, wt.HANDLE]
k32.ReadFile.argtypes = [wt.HANDLE, ctypes.c_void_p, wt.DWORD,
                         ctypes.POINTER(wt.DWORD), ctypes.c_void_p]
k32.WriteFile.argtypes = [wt.HANDLE, ctypes.c_void_p, wt.DWORD,
                          ctypes.POINTER(wt.DWORD), ctypes.c_void_p]
k32.PeekNamedPipe.argtypes = [wt.HANDLE, ctypes.c_void_p, wt.DWORD,
                              ctypes.POINTER(wt.DWORD), ctypes.POINTER(wt.DWORD),
                              ctypes.POINTER(wt.DWORD)]
k32.CloseHandle.argtypes = [wt.HANDLE]

T_NAMES = {
    0: "UNUSED", 1: "STATE_CHANGE32", 2: "STATE_MANIPULATE", 3: "DEBUG_IO",
    4: "ACKNOWLEDGE", 5: "RESEND", 6: "RESET", 7: "STATE_CHANGE64",
    8: "POLL_BREAKIN", 9: "TRACE_IO", 10: "CONTROL_REQUEST", 11: "FILE_IO",
    12: "CONTINUE", 13: "CONTINUE2",
}

# KD file-I/O API numbers and the request structure
#   DBGKD_FILE_IO { u32 ApiNumber; u32 Status; union { u64 ReserveSpace[7]; ... } }
# (verified against windbg's kd.h as republished in QEMU's include/exec/windbgkd.h
#  and against ntoseye's kd::debug_io::handle_file_io, which replies to every
#  request with Status = STATUS_UNSUCCESSFUL and a zeroed union).
DBGKD_CREATE_FILE_API = 0x00003430
DBGKD_READ_FILE_API = 0x00003431
DBGKD_WRITE_FILE_API = 0x00003432
DBGKD_CLOSE_FILE_API = 0x00003433
DBGKD_FILE_IO_HEADER_SIZE = 64
STATUS_UNSUCCESSFUL = 0xC0000001
STATE_NAMES = {
    0x3030: "DbgKdExceptionStateChange",
    0x3031: "DbgKdLoadSymbolsStateChange",
    0x3032: "DbgKdCommandStringStateChange",
}
# ---------------------------------------------------------------------------
# KD state-manipulate APIs (windbg kd.h, as republished in ReactOS
# sdk/include/reactos/windbgkd.h and in QEMU's windbg patch series).
#
#   DBGKD_MANIPULATE_STATE64 (0x38 bytes):
#     +0x00 u32 ApiNumber     +0x04 u16 ProcessorLevel
#     +0x06 u16 Processor     +0x08 u32 ReturnStatus
#     +0x0C u32 padding       +0x10 union u
#   A reply packet is [0x38-byte state][payload data]: the read APIs append the
#   bytes read, GetContext appends a 0x4D0-byte AMD64 CONTEXT.
#
#   DbgKdReadVirtualMemoryApi  0x3130  u.ReadMemory { u64 addr; u32 len; u32 act; }
#   DbgKdGetContextApi         0x3132  u.GetContext.Unused (target ignores it)
#   DbgKdReadControlSpaceApi   0x3137  same ReadMemory layout; AMD64 selector 2
#                                     is KSPECIAL_REGISTERS (Cr0/Cr2/Cr3/Cr4)
#   DbgKdReadPhysicalMemoryApi 0x313D  same ReadMemory layout, for PML4E..PTE
#
# Why 0x3137 is needed as well: an AMD64 CONTEXT has Dr0-Dr7 but *no* control
# registers, so RIP/RSP/RFLAGS come from 0x3132 while CR0/CR2/CR3/CR4 must be
# read through control space.  KSPECIAL_REGISTERS is exactly what
# KeBugCheckEx snapshots (via KiSaveProcessorControlState) before the KD break.
# ---------------------------------------------------------------------------
DBGKD_READ_VIRTUAL_MEMORY_API = 0x3130
DBGKD_GET_CONTEXT_API = 0x3132
DBGKD_READ_CONTROL_SPACE_API = 0x3137
DBGKD_READ_PHYSICAL_MEMORY_API = 0x313D
MANIPULATE_STATE64_SIZE = 0x38
CONTEXT64_SIZE = 0x4D0
AMD64_DEBUG_CONTROL_SPACE_KPRCB = 1
AMD64_DEBUG_CONTROL_SPACE_KSPECIAL = 2
KSPECIAL_REGISTERS_SIZE = 0xE0

# nt!KiBugCheckData -- VERIFIED against the PDB, not assumed:
#   python tools\win_syms.py resolve ntoskrnl 0xF21300 --rva
#   -> ntoskrnl!KiBugCheckData+0x0 [rva=0xF21300 via=publics .data]
NT_KI_BUGCHECK_DATA_RVA = 0xF21300
KI_BUGCHECK_DATA_BYTES = 0x28

# AMD64 CONTEXT offsets used here (winnt.h)
CTX_SEG_CS = 0x38
CTX_SEG_SS = 0x42
CTX_EFLAGS = 0x44
CTX_DR6 = 0x68
CTX_DR7 = 0x70
CTX_RSP = 0x98
CTX_RIP = 0xF8
CTX_GPRS = [
    ("Rax", 0x78), ("Rcx", 0x80), ("Rdx", 0x88), ("Rbx", 0x90),
    ("Rsp", 0x98), ("Rbp", 0xA0), ("Rsi", 0xA8), ("Rdi", 0xB0),
    ("R8", 0xB8), ("R9", 0xC0), ("R10", 0xC8), ("R11", 0xD0),
    ("R12", 0xD8), ("R13", 0xE0), ("R14", 0xE8), ("R15", 0xF0),
    ("Rip", 0xF8),
]

# x64 PTE/PDE/PPTE/PML4E attribute bits
PTE_P = 1 << 0
PTE_RW = 1 << 1
PTE_US = 1 << 2
PTE_PWT = 1 << 3
PTE_PCD = 1 << 4
PTE_A = 1 << 5
PTE_D = 1 << 6
PTE_PS = 1 << 7
PTE_PAT = 1 << 7
PTE_G = 1 << 8
PTE_NX = 1 << 63
PTE_PFN_MASK = 0x000FFFFFFFFFF000


def rd_u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def rd_u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def rd_u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def pte_attr(entry, level):
    """Human-readable attributes for a paging-structure entry."""
    names = []
    names.append("P" if entry & PTE_P else "NOT-PRESENT")
    if entry & PTE_RW:
        names.append("RW")
    if entry & PTE_US:
        names.append("USER")
    if entry & PTE_PWT:
        names.append("PWT")
    if entry & PTE_PCD:
        names.append("PCD")
    if entry & PTE_A:
        names.append("A")
    if entry & PTE_D:
        names.append("D")
    if level in ("PDE", "PDPTE") and entry & PTE_PS:
        names.append("PS")
    if level == "PTE" and entry & PTE_PAT:
        names.append("PAT")
    if entry & PTE_G:
        names.append("G")
    if entry & PTE_NX:
        names.append("NX")
    if not entry & PTE_P:
        sw = (entry >> 9) & 0x7
        names.append("sw[11:9]=0x%X" % sw)
    return " ".join(names)


EXC_NAMES = {
    0x80000003: "STATUS_BREAKPOINT",
    0xC0000005: "STATUS_ACCESS_VIOLATION",
    0xC000001D: "STATUS_ILLEGAL_INSTRUCTION",
    0xC0000096: "STATUS_PRIVILEGED_INSTRUCTION",
    0x80000002: "STATUS_DATATYPE_MISALIGNMENT",
    0xC0000006: "STATUS_IN_PAGE_ERROR",
    0x80000004: "STATUS_SINGLE_STEP",
    0xC000021A: "STATUS_SYSTEM_PROCESS_TERMINATED",
    0xC000000E: "STATUS_NO_SUCH_DEVICE",
    0xC0000010: "STATUS_INVALID_DEVICE_REQUEST",
    0xC000009A: "STATUS_INSUFFICIENT_RESOURCES",
    0xC0000221: "STATUS_IMAGE_CHECKSUM_MISMATCH",
    0xC0000135: "STATUS_DLL_NOT_FOUND",
    0xC0000142: "STATUS_DLL_INIT_FAILED",
}


def checksum(payload):
    return sum(payload) & 0xFFFFFFFF


def make_data_packet(ptype, pid, payload=b""):
    hdr = struct.pack("<IHHII", LEADER_DATA, ptype, len(payload), pid, checksum(payload))
    return hdr + payload + bytes([TRAILER])


def make_control_packet(ptype, pid):
    # no trailing byte: the target's control path reads exactly KD_PACKET (16 B)
    return struct.pack("<IHHII", LEADER_CTRL, ptype, 0, pid, 0)


class PipePort:
    """Bochs serial pipe-server client (byte mode, duplex)."""

    def __init__(self, name):
        self.name = name
        self.h = None

    def connect(self):
        while True:
            h = k32.CreateFileW(self.name, GENERIC_READ | GENERIC_WRITE, 0, None,
                                OPEN_EXISTING, 0, None)
            if h != wt.HANDLE(-1).value and h != -1:
                self.h = h
                return
            time.sleep(0.1)

    def recv(self, maxlen=65536):
        avail = wt.DWORD(0)
        k32.PeekNamedPipe(self.h, None, 0, None, ctypes.byref(avail), None)
        if avail.value == 0:
            return None
        n = min(avail.value, maxlen)
        buf = ctypes.create_string_buffer(n)
        got = wt.DWORD(0)
        if not k32.ReadFile(self.h, buf, n, ctypes.byref(got), None) or got.value == 0:
            return None
        return buf.raw[:got.value]

    def send(self, data):
        w = wt.DWORD(0)
        k32.WriteFile(self.h, data, len(data), ctypes.byref(w), None)
        return w.value == len(data)

    def close(self):
        if self.h:
            k32.CloseHandle(self.h)


class SockPort:
    def __init__(self, port):
        self.port = port
        self.s = None
        self.pending = b""

    def connect(self):
        while True:
            try:
                self.s = socket.create_connection(("127.0.0.1", self.port), timeout=2)
                self.s.settimeout(0)
                return
            except OSError:
                time.sleep(0.25)

    def recv(self, maxlen=65536):
        try:
            d = self.s.recv(maxlen)
        except BlockingIOError:
            return None
        except OSError:
            return b""
        return d if d else b""

    def send(self, data):
        self.s.sendall(data)
        return True

    def close(self):
        if self.s:
            self.s.close()


class Parser:
    """Pull valid KD packets out of a stream that also carries firmware text."""

    def __init__(self):
        self.buf = bytearray()

    def feed(self, data):
        self.buf += data

    def next_packet(self):
        b = self.buf
        while len(b) >= 4:
            i_data = b.find(struct.pack("<I", LEADER_DATA))
            i_ctrl = b.find(struct.pack("<I", LEADER_CTRL))
            cands = [x for x in (i_data, i_ctrl) if x >= 0]
            if not cands:
                del b[:-3]
                return None
            i = min(cands)
            if i > 0:
                del b[:i]
                continue
            if len(b) < 16:
                return None
            leader, ptype, nbytes, pid, ck = struct.unpack_from("<IHHII", b, 0)
            if nbytes > 4096 or ptype not in T_NAMES:
                del b[:1]
                continue
            if leader == LEADER_CTRL:
                total = 16
                del b[:total]
                return (leader, ptype, pid, b"")
            total = 16 + nbytes + 1
            if len(b) < total:
                return None
            payload = bytes(b[16:16 + nbytes])
            if b[16 + nbytes] != TRAILER or checksum(payload) != ck:
                del b[:1]
                continue
            del b[:total]
            return (leader, ptype, pid, payload)
        return None


class Client:
    def __init__(self, outdir, port, clock=time.time, max_serial_bytes=None):
        self.outdir = outdir
        os.makedirs(outdir, exist_ok=True)
        self.log = open(os.path.join(outdir, "serial.log"), "wb")
        self.ev = open(os.path.join(outdir, "kd_events.txt"), "w", encoding="utf-8", buffering=1)
        self.status_path = os.path.join(outdir, "status.txt")
        self.max_serial_bytes = max_serial_bytes
        self.serial_written = 0
        self.serial_capped = False
        self.t0 = time.time()
        self.clock = clock             # injectable for the offline replay test
        self.npkts = 0
        self.nacks = 0
        self.ncont = 0
        self.nfileio = 0
        self.parser = Parser()
        self.next_id = INITIAL_PACKET_ID
        self.last_cont_id = None
        self.cont_ack_id = None      # id of the CONTINUE we still await an ACK for
        self.cont_ack_ids = []       # every id sent for the CURRENT stop
        self.last_fileio_id = None
        self.last_sent = None
        self.pending_state = None
        self.last_rx = 0.0
        self.cont_retries = 0
        self.sock = port
        # --- 0xD1 instrumentation state -----------------------------------
        self.nt_base = None          # from DbgKdLoadSymbolsStateChange
        self.nt_size = 0
        self.cur_processor = 0       # CPU reported by the last state change
        self.in_query = False        # we are inside a manipulate round-trip
        self.last_query_id = None    # packet id of an outstanding request
        self.probe_done = False
        self.bugcheck_seen = False
        self.bugcheck_reads = 0
        self.halted = False          # stop continuing after a bugcheck
        self.dump_messages = []
        # --- duplicate-reply / continue bookkeeping (KD deadlock fix) ------
        # A state change is a (pid, kind) event; the target can re-send the
        # same one (it waits for our CONTINUE longer than its retransmit
        # timer).  Counting it twice would send two CONTINUEs for one stop,
        # and *dropping* it used to clear pending_state entirely.
        self.last_state_key = None
        self.last_state_at = 0.0
        self.state_changes = 0       # accepted (non-duplicate) stops
        self.state_dups = 0          # re-sent identical stops, ignored
        self.dup_replies = 0         # STATE_MANIPULATE replies nobody waits for
        self.write_status("connecting")

    def write_status(self, s):
        with open(self.status_path, "w", encoding="utf-8") as f:
            f.write("%s\npackets=%d acks=%d continues=%d pending=%s\n" %
                    (s, self.npkts, self.nacks, self.ncont, self.pending_state))

    def event(self, msg):
        line = "[%7.2f] %s" % (self.clock() - self.t0, msg)
        print(line, flush=True)
        self.ev.write(line + "\n")

    def connect(self):
        self.sock.connect()
        self.event("connected to COM1 %s" % getattr(self.sock, "name", "socket"))

    def send(self, data, what):
        try:
            ok = self.sock.send(data)
            self.event("-> %s%s" % (what, "" if ok else " (SHORT WRITE)"))
            self.last_sent = data
        except OSError as e:
            self.event("!! send failed: %r" % (e,))

    def ack(self, pid):
        ack_id = pid & ~SYNC_PACKET_ID
        self.send(make_control_packet(4, ack_id), "ACK id=0x%08X" % ack_id)
        self.nacks += 1

    def file_io_reply(self, api, name=""):
        """Answer a target FILE_IO request so the waiting kernel can continue.

        Windows reports a user-mode image load through the KD *file I/O*
        channel: it asks the debugger to open the image file
        (DbgKdCreateFileApi) and blocks until a reply arrives.  A stub that only
        ACKs hangs there forever -- observed in the 0xD1 round as a CreateFile
        for \\SystemRoot\\System32\\ntdll.dll retried every ~2.9 s right after
        "We are running at normal mode.".  windbg opens the file on the
        *debugger* machine; when it cannot, it replies with DBGKD_FILE_IO and
        Status = STATUS_UNSUCCESSFUL, and the target skips symbol loading for
        that image and goes on.
        """
        reply = struct.pack("<II", api, STATUS_UNSUCCESSFUL)
        reply += b"\x00" * (DBGKD_FILE_IO_HEADER_SIZE - len(reply))
        pid = self.next_id
        self.last_fileio_id = pid
        self.send(make_data_packet(11, pid, reply),
                  "FILE_IO reply api=0x%X status=STATUS_UNSUCCESSFUL id=0x%08X name=%r"
                  % (api, pid, name))

    def on_file_io(self, payload):
        if len(payload) < 8:
            self.event("!! FILE_IO payload too short (%d B)" % len(payload))
            return
        api = struct.unpack_from("<I", payload, 0)[0]
        name = ""
        if len(payload) > DBGKD_FILE_IO_HEADER_SIZE:
            raw = payload[DBGKD_FILE_IO_HEADER_SIZE:]
            try:
                name = raw.decode("utf-16-le", "replace").split("\x00")[0]
            except Exception:
                name = repr(raw[:64])
        self.nfileio += 1
        self.file_io_reply(api, name)

    # ------------------------------------------------------------------
    # KD manipulate-state round trips (memory / context / control space)
    # ------------------------------------------------------------------
    def send_manipulate(self, api, union, what, pid=None):
        payload = struct.pack("<IHHII", api, 0, self.cur_processor, 0, 0) + union
        payload += b"\x00" * (MANIPULATE_STATE64_SIZE - len(payload))
        send_pid = self.next_id if pid is None else pid
        self.last_query_id = send_pid
        self.send(make_data_packet(2, send_pid, payload),
                  "%s id=0x%08X" % (what, send_pid))
        return send_pid

    def mark_request_accepted(self, pid):
        """The target accepted (and therefore ACKed) our request packet."""
        if pid is None or self.last_query_id != pid:
            return
        if self.next_id == pid:
            self.next_id = pid ^ 1
        self.last_query_id = None

    def query(self, api, union, what, timeout=4.0):
        pid = self.send_manipulate(api, union, what)
        rep = self.wait_reply(api, timeout)
        if rep is None:
            # Retrying with the SAME packet id is safe: if the target already
            # accepted the first copy it just re-sends its reply; if it never
            # saw it, the id is still the expected one.
            self.event("!! no reply to %s; retrying once" % what)
            pid = self.send_manipulate(api, union, what + " (retry)", pid=pid)
            rep = self.wait_reply(api, timeout)
        if rep is None:
            self.event("!! giving up on %s" % what)
        return rep

    def wait_reply(self, api, timeout):
        deadline = self.clock() + timeout
        self.in_query = True
        try:
            while self.clock() < deadline:
                data = self.sock.recv()
                if data == b"":
                    self.event("serial endpoint closed while waiting for api 0x%X" % api)
                    return None
                if not data:
                    time.sleep(0.005)
                    continue
                self.log.write(data)
                self.log.flush()
                self.last_rx = self.clock()
                self.parser.feed(data)
                while True:
                    p = self.parser.next_packet()
                    if p is None:
                        break
                    leader, ptype, pid, payload = p
                    if (leader == LEADER_DATA and ptype == 2 and
                            len(payload) >= MANIPULATE_STATE64_SIZE and
                            rd_u32(payload, 0) == api):
                        self.npkts += 1
                        self.ack(pid)
                        self.mark_request_accepted(self.last_query_id)
                        self.event("<- STATE_MANIPULATE id=0x%08X api=0x%X len=%d (reply)"
                                   % (pid, api, len(payload)))
                        return payload
                    self.on_packet(leader, ptype, pid, payload)
            return None
        finally:
            self.in_query = False

    def read_memory(self, addr, length, physical=False):
        api = DBGKD_READ_PHYSICAL_MEMORY_API if physical else DBGKD_READ_VIRTUAL_MEMORY_API
        length = max(1, min(int(length), 0x1000))
        union = struct.pack("<QII", addr & 0xFFFFFFFFFFFFFFFF, length, 0)
        kind = "phys" if physical else "virt"
        rep = self.query(api, union, "%s read 0x%X+0x%X" % (kind, addr, length))
        if rep is None:
            return None, b""
        status = rd_u32(rep, 8)
        actual = rd_u32(rep, 0x1C)
        data = rep[MANIPULATE_STATE64_SIZE:MANIPULATE_STATE64_SIZE + actual]
        return status, data

    def read_range(self, addr, size, chunk=0x800):
        """Read up to `size` bytes, following partial copies across pages."""
        out = b""
        a = addr
        while len(out) < size:
            n = min(chunk, size - len(out))
            status, data = self.read_memory(a, n)
            if not data:
                break
            out += data
            a += len(data)
            if len(data) < n:
                break
        return out

    def read_control_space(self, selector, length):
        length = max(1, min(int(length), 0x1000))
        union = struct.pack("<QII", selector, length, 0)
        rep = self.query(DBGKD_READ_CONTROL_SPACE_API, union,
                         "control space %d +0x%X" % (selector, length))
        if rep is None:
            return None, b""
        status = rd_u32(rep, 8)
        actual = rd_u32(rep, 0x1C)
        return status, rep[MANIPULATE_STATE64_SIZE:MANIPULATE_STATE64_SIZE + actual]

    def get_context(self):
        # union u.GetContext.Unused; the target ignores it and uses the
        # ContextFlags already in its saved CONTEXT.
        union = struct.pack("<I", 0x10003F) + b"\x00" * 12
        rep = self.query(DBGKD_GET_CONTEXT_API, union,
                         "GetContext cpu=%d" % self.cur_processor)
        if rep is None:
            return None, b""
        return rd_u32(rep, 8), rep[MANIPULATE_STATE64_SIZE:]

    def read_special(self):
        status, data = self.read_control_space(AMD64_DEBUG_CONTROL_SPACE_KSPECIAL,
                                               KSPECIAL_REGISTERS_SIZE)
        if not data or len(data) < 0x20:
            return None
        cr0, cr2, cr3, cr4 = struct.unpack_from("<4Q", data, 0)
        return {"status": status, "raw": data,
                "cr0": cr0, "cr2": cr2, "cr3": cr3, "cr4": cr4}

    @staticmethod
    def parse_context(data):
        if len(data) < CONTEXT64_SIZE:
            return None
        ctx = {name: rd_u64(data, off) for name, off in CTX_GPRS}
        ctx["EFlags"] = rd_u32(data, CTX_EFLAGS)
        ctx["SegCs"] = rd_u16(data, CTX_SEG_CS)
        ctx["SegSs"] = rd_u16(data, CTX_SEG_SS)
        ctx["Dr6"] = rd_u64(data, CTX_DR6)
        ctx["Dr7"] = rd_u64(data, CTX_DR7)
        ctx["ContextFlags"] = rd_u32(data, 0x30)
        return ctx

    def page_walk(self, va, cr3):
        """Walk PML4E->PDPTE->PDE->PTE through physical reads. Stops at the
        first non-present entry, a PS large page, or the PTE."""
        walk = []
        cr3 = cr3 or 0
        if not cr3:
            return walk
        phys = cr3 & PTE_PFN_MASK
        if cr3 & PTE_PFN_MASK == 0:
            return walk
        for level, shift in (("PML4E", 39), ("PDPTE", 30), ("PDE", 21), ("PTE", 12)):
            idx = (va >> shift) & 0x1FF
            pa = phys + idx * 8
            status, data = self.read_memory(pa, 8, physical=True)
            if status != 0 or len(data) < 8:
                walk.append({"level": level, "index": idx, "pa": pa,
                             "entry": None, "status": status})
                break
            entry = rd_u64(data, 0)
            walk.append({"level": level, "index": idx, "pa": pa,
                         "entry": entry, "attr": pte_attr(entry, level)})
            if not entry & PTE_P:
                break
            if level in ("PDE", "PDPTE") and entry & PTE_PS:
                break
            if level == "PTE":
                break
            phys = entry & PTE_PFN_MASK
        return walk

    # ------------------------------------------------------------------
    # 0xD1 instrumentation
    # ------------------------------------------------------------------
    def save(self, name, data):
        if not data:
            return
        path = os.path.join(self.outdir, name)
        with open(path, "wb") as f:
            f.write(data)
        self.event("   saved %s (%d bytes)" % (name, len(data)))

    def dump(self, msg):
        self.dump_messages.append(msg)
        self.event("DUMP " + msg)

    def check_bugcheck(self, payload):
        """Read KiBugCheckData at every KD stop. Returns True on a bugcheck."""
        if self.nt_base is None:
            return False
        status, data = self.read_memory(self.nt_base + NT_KI_BUGCHECK_DATA_RVA,
                                        KI_BUGCHECK_DATA_BYTES)
        if len(data) < KI_BUGCHECK_DATA_BYTES:
            self.event("   KiBugCheckData read failed (status=%s actual=%d)"
                       % (status, len(data)))
            return False
        vals = struct.unpack_from("<5Q", data, 0)
        self.bugcheck_reads += 1
        if self.bugcheck_reads <= 2 or self.bugcheck_reads % 50 == 0:
            self.event("   KiBugCheckData[0..4] = [0x%X, 0x%X, 0x%X, 0x%X, 0x%X] "
                       "status=0x%X read#%d"
                       % (vals[0], vals[1], vals[2], vals[3], vals[4],
                          status, self.bugcheck_reads))
        if vals[0] == 0:
            return False
        self.event("!!! KiBugCheckData: code=0x%X p1=0x%X p2=0x%X p3=0x%X p4=0x%X"
                   % vals)
        if self.bugcheck_seen:
            return True
        self.bugcheck_seen = True
        self.dump_bugcheck(vals, payload)
        self.halted = True
        return True

    def dump_bugcheck(self, vals, payload):
        code = vals[0]
        p1, p2, p3, p4 = vals[1], vals[2], vals[3], vals[4]
        #
        # The stop code decides the decode AND the verdict.  This client started
        # life as a 0xD1 decoder; applying the 0xD1 page-walk discriminator to
        # any other stop prints "THEIRS: Windows/driver IRQL violation" for a
        # bugcheck it never examined, which is worse than printing nothing.
        # 0x1E and every unknown stop now take their own path below.
        #
        is_d1 = (code == 0xD1)
        is_1e = (code == 0x1E)
        #
        # 0xA (IRQL_NOT_LESS_OR_EQUAL) uses the same four parameters as 0xD1
        # (memory referenced, IRQL, access type, instruction) and the same
        # page-walk discriminator is meaningful for its p1.  It is decoded
        # explicitly rather than folded into 0xD1 so the verdict names the
        # stop code it actually examined.
        #
        is_a = (code == 0xA)
        is_fault = is_d1 or is_a
        self.dump_messages = []
        self.dump("=" * 72)
        self.dump("BUGCHECK 0x%X captured %.1fs into the run (cpu %d)"
                  % (code, time.time() - self.t0, self.cur_processor))
        self.dump("KiBugCheckData @ nt!0x%X (RVA 0x%X, verified vs PDB):"
                  % (self.nt_base + NT_KI_BUGCHECK_DATA_RVA, NT_KI_BUGCHECK_DATA_RVA))
        self.dump("  [0]=0x%X  [1]=0x%016X  [2]=0x%X  [3]=0x%X  [4]=0x%016X"
                  % (code, p1, p2, p3, p4))
        if is_fault:
            self.dump("  0x%X decode: p1=memory referenced=0x%X  p2=IRQL=0x%X  "
                      "p3=access type (0=read,1=write,8=execute)=0x%X  "
                      "p4=instruction=0x%X" % (code, p1, p2, p3, p4))
        elif is_1e:
            self.dump("  0x1E KMODE_EXCEPTION_NOT_HANDLED decode:")
            self.dump("    p1 = ExceptionCode = 0x%08X"
                      % (p1 & 0xFFFFFFFF))
            self.dump("    p2 = address the exception was raised at (the captured "
                      "stack shows KiDispatchException -> KeBugCheckEx) = 0x%X" % p2)
            self.dump("    p3 = 0x%X  p4 = 0x%X (reserved/zero for this stop)" % (p3, p4))
            if (p1 & 0xFF) == 0xFF:
                self.dump("    NOTE: ExceptionCode low byte is 0xFF, the same "
                          "impossible byte as the 0xD1 record's p2=0xFF.")
        else:
            self.dump("  stop 0x%X has no stop-specific decoder in this client; "
                      "the fields above are the raw KiBugCheckData." % code)

        exc_addr = 0
        if payload and len(payload) >= 0x60 and (rd_u32(payload, 0) & 0xFFFF) == 0x3030:
            ecode = rd_u32(payload, 0x20)
            eflags = rd_u32(payload, 0x24)
            eaddr = rd_u64(payload, 0x30)
            nparams = rd_u32(payload, 0x38)
            self.dump("KD exception state change: code=0x%X flags=0x%X addr=0x%X "
                      "nparams=%d" % (ecode, eflags, eaddr, nparams))
            self.dump("  exception params: %s" % " ".join(
                "0x%X" % rd_u64(payload, 0x40 + 8 * i)
                for i in range(min(nparams, 15))
                if len(payload) >= 0x48 + 8 * i))
            exc_addr = eaddr

        status, ctxraw = self.get_context()
        ctx = self.parse_context(ctxraw)
        if ctx:
            self.save("dump_context.bin", ctxraw)
            self.dump("CONTEXT status=0x%X flags=0x%X" % (status, ctx["ContextFlags"]))
            self.dump("  Rip=0x%X  Rsp=0x%X  RFlags=0x%X  Cs=0x%X  Ss=0x%X"
                      % (ctx["Rip"], ctx["Rsp"], ctx["EFlags"],
                         ctx["SegCs"], ctx["SegSs"]))
            self.dump("  Rax=0x%X Rbx=0x%X Rcx=0x%X Rdx=0x%X Rsi=0x%X Rdi=0x%X"
                      % (ctx["Rax"], ctx["Rbx"], ctx["Rcx"], ctx["Rdx"],
                         ctx["Rsi"], ctx["Rdi"]))
            self.dump("  Rbp=0x%X R8=0x%X R9=0x%X R10=0x%X R11=0x%X R12=0x%X "
                      "R13=0x%X R14=0x%X R15=0x%X Dr6=0x%X Dr7=0x%X"
                      % (ctx["Rbp"], ctx["R8"], ctx["R9"], ctx["R10"], ctx["R11"],
                         ctx["R12"], ctx["R13"], ctx["R14"], ctx["R15"],
                         ctx["Dr6"], ctx["Dr7"]))
        else:
            self.dump("GetContext FAILED (status=%s len=%d)" % (status, len(ctxraw)))

        sp = self.read_special()
        cr3 = 0
        if sp:
            cr3 = sp["cr3"]
            self.save("dump_special.bin", sp["raw"])
            self.dump("KSPECIAL_REGISTERS status=%s len=%d (control space 2):"
                      % (sp["status"], len(sp["raw"])))
            self.dump("  Cr0=0x%X  Cr2=0x%X  Cr3=0x%X  Cr4=0x%X"
                      % (sp["cr0"], sp["cr2"], sp["cr3"], sp["cr4"]))
            if is_d1:
                if sp["cr2"] and sp["cr2"] != p1:
                    self.dump("  NOTE: Cr2 0x%X != KiBugCheckData[1] 0x%X"
                              % (sp["cr2"], p1))
                if sp["cr2"] == 0:
                    self.dump("  NOTE: Cr2 is 0 -- KSPECIAL may be stale; param1 is "
                              "authoritative for a 0xD1")
        else:
            self.dump("KSPECIAL read FAILED (control registers unavailable)")

        # Best effort: the byte at KPCR+0x87D8 is the old CR8 (IRQL) that
        # KeBugCheckEx saves (mov %cr8 -> %gs:0x87d8); KPCR = KPRCB - 0x180.
        try:
            _, prcb_raw = self.read_control_space(AMD64_DEBUG_CONTROL_SPACE_KPRCB, 8)
            prcb = rd_u64(prcb_raw, 0) if len(prcb_raw) >= 8 else 0
            if prcb:
                self.dump("KPRCB (control space 1) = 0x%X" % prcb)
                _, irq = self.read_memory(prcb + 0x8658, 1)
                if irq:
                    self.dump("  old CR8/IRQL saved by KeBugCheckEx "
                              "(KPCR+0x87D8) = 0x%02X" % irq[0])
        except Exception as e:      # diagnostics only
            self.dump("KPRCB/IRQL probe failed: %r" % (e,))

        # --- raw KiBugCheckData bytes (catch a partial overwrite) ---------
        raw_bc = self.read_range(self.nt_base + NT_KI_BUGCHECK_DATA_RVA, 0x80)
        if raw_bc:
            self.save("dump_kibugcheck.bin", raw_bc)
            self.dump("KiBugCheckData raw +0x00..0x7F: %s" % raw_bc.hex())

        # --- kernel stack: locate the original #PF trap frame -------------
        # 0xD1/0xA only: the trap frame is found by scanning for p4 (the
        # faulting instruction pointer).  0x1E carries 0 in p4, so this scan is
        # skipped.
        if is_fault and ctx:
            rsp = ctx["Rsp"]
            stack = self.read_range(rsp, 0x4000)
            if stack:
                self.save("dump_stack.bin", stack)
                hits, i, pat = [], 0, struct.pack("<Q", p4)
                while len(hits) < 8:
                    i = stack.find(pat, i)
                    if i < 0:
                        break
                    hits.append(i)
                    i += 1
                self.dump("stack @Rsp=0x%X: 0x%X bytes; faulting RIP 0x%X at %s"
                          % (rsp, len(stack), p4,
                             ", ".join("+0x%X" % h for h in hits) or "not found"))
                for h in hits:
                    if h < 0x168:
                        continue
                    base_addr = rsp + h - 0x168
                    _, tail = self.read_memory(base_addr + 0x168, 0x28)
                    if not tail or len(tail) < 0x28:
                        continue
                    rip, cs, eflags, rsp2, ss = struct.unpack_from("<5Q", tail, 0)
                    if rip != p4 or cs != 0x10 or ss != 0x18:
                        self.dump("  candidate @0x%X rejected (cs=0x%X ss=0x%X)"
                                  % (base_addr, cs, ss))
                        continue
                    self.dump("  TRAP FRAME @0x%X (validated by Rip/Cs/Ss): "
                              "EFlags=0x%X Rsp=0x%X" % (base_addr, eflags, rsp2))
                    # _KTRAP_FRAME offsets from ntkrnlmp.pdb (TPI): PreviousMode
                    # 0x28, PreviousIrql 0x29, FaultAddress 0xD0, Regs 0x30,
                    # Rbx..Rbp 0x140, ErrorCode 0x160, Rip 0x168, Rsp 0x180.
                    _, hdr = self.read_memory(base_addr + 0x28, 0x8)
                    if hdr and len(hdr) >= 4:
                        self.dump("    PreviousMode=0x%02X PreviousIrql=0x%02X "
                                  "FaultIndicator=0x%02X ExceptionActive=0x%02X"
                                  % (hdr[0], hdr[1], hdr[2], hdr[3]))
                    _, fa = self.read_memory(base_addr + 0xD0, 0x8)
                    if fa and len(fa) == 8:
                        self.dump("    trap-frame FaultAddress (CR2)=0x%X" % rd_u64(fa, 0))
                    _, err = self.read_memory(base_addr + 0x160, 0x8)
                    if err and len(err) == 8:
                        self.dump("    trap-frame ErrorCode=0x%X "
                                  "(bit0=P, bit1=W, bit2=U, bit4=I/D)" % rd_u64(err, 0))
                    _, regblob = self.read_memory(base_addr + 0x30, 0x38)
                    if regblob and len(regblob) == 0x38:
                        names = ["Rax", "Rcx", "Rdx", "R8", "R9", "R10", "R11"]
                        vals = struct.unpack("<7Q", regblob)
                        self.dump("    fault-time regs: " + " ".join(
                            "%s=0x%X" % (n, v) for n, v in zip(names, vals)))
                    _, regblob2 = self.read_memory(base_addr + 0x140, 0x20)
                    if regblob2 and len(regblob2) == 0x20:
                        vals = struct.unpack("<4Q", regblob2)
                        self.dump("    fault-time regs: Rbx=0x%X Rdi=0x%X "
                                  "Rsi=0x%X Rbp=0x%X" % vals)
                    break

        # --- the page-table walk (0xD1 / 0xA only) ------------------------
        # The walk answers "was the fault address mapped?".  For any other stop
        # code p1 is not a faulting VA, so the walk is meaningless and is not
        # performed: that was the bug that made a 0x1E look like a 0xD1.
        walk, leaf, pte_present = [], None, False
        if is_fault:
            self.dump("-" * 72)
            self.dump("PAGE-TABLE WALK of faulting VA 0x%X with Cr3=0x%X" % (p1, cr3))
            walk = self.page_walk(p1, cr3)
            if not walk:
                self.dump("  walk not possible (Cr3=0/invalid)")
            for w in walk:
                leaf = w
                if w["entry"] is None:
                    self.dump("  %-5s [%3d] @ phys 0x%X : READ FAILED (status=%s)"
                              % (w["level"], w["index"], w["pa"], w["status"]))
                else:
                    self.dump("  %-5s [%3d] @ phys 0x%X = 0x%016X  %s"
                              % (w["level"], w["index"], w["pa"], w["entry"],
                                 w.get("attr", "")))
            if leaf and leaf.get("entry") is not None:
                pte_present = bool(leaf["entry"] & PTE_P)
        else:
            #
            # 0x1E's p2 is the address the exception was raised at; for any
            # other unknown stop p2 has a stop-specific meaning we do not know,
            # so it is not labelled a PC.
            #
            self.dump("-" * 72)
            if p2:
                st_p2, b_p2 = self.read_memory(p2, 32)
                if is_1e:
                    self.dump("raise PC p2=0x%X: %s"
                              % (p2, b_p2.hex() if b_p2 else "READ FAILED (status=%s)" % st_p2))
                else:
                    self.dump("p2 (stop-specific meaning, not interpreted)=0x%X: %s"
                              % (p2, b_p2.hex() if b_p2 else "READ FAILED (status=%s)" % st_p2))
            if is_1e:
                self.dump("no page-table walk: p1 is an ExceptionCode for stop 0x1E, "
                          "not a faulting VA")
            else:
                self.dump("no page-table walk: p1 is not known to be a faulting VA "
                          "for stop 0x%X" % code)

        # --- instruction bytes --------------------------------------------
        self.dump("-" * 72)
        instr_va = p4
        got_instr = False
        for label, addr in (("param4 (faulting instruction)", instr_va),
                            ("exception address", exc_addr),
                            ("context Rip", ctx["Rip"] if ctx else 0)):
            if not addr:
                continue
            st, b = self.read_memory(addr, 32)
            if b:
                self.dump("%-32s 0x%X: %s" % (label, addr, b.hex()))
                if label.startswith("param4"):
                    self.save("dump_instr.bin", b)
                    got_instr = True
            else:
                self.dump("%-32s 0x%X: READ FAILED (status=%s)"
                          % (label, addr, st))
        if is_fault:
            st_va, b_va = self.read_memory(p1, 32)
            if b_va:
                self.dump("contents AT faulting VA 0x%X: %s" % (p1, b_va.hex()))
            else:
                self.dump("contents AT faulting VA 0x%X: unreadable (status=%s) "
                          "-- expected for a genuine not-present fault" % (p1, st_va))

        # --- the verdict, selected by stop code ---------------------------
        self.dump("=" * 72)
        notes = []
        if is_fault:
            if not walk or (leaf and leaf.get("entry") is None):
                verdict = "INCONCLUSIVE (page walk could not be completed)"
                fix = ("re-run with a successful KSPECIAL/Cr3 read; the KD APIs are "
                       "proven, so this is a transient.")
            elif pte_present:
                verdict = ("OURS: VMM/guest-state corruption (PRESENT PTE at the "
                           "faulting address)")
                fix = ("the guest page tables say the address is mapped and valid, "
                       "so the #PF/0x%X cannot be a genuine guest fault: the VMM is "
                       "corrupting/mis-reporting guest state (or the fault/EPT "
                       "handling is wrong). Fix on the hypervisor side." % code)
            else:
                verdict = ("THEIRS: Windows/driver IRQL violation (NOT-PRESENT pageable "
                           "PTE referenced at raised IRQL)")
                fix = ("a driver touched pageable/not-present memory at IRQL >= "
                       "DISPATCH_LEVEL. No VMM change fixes this; the offending "
                       "driver (or the Windows path that raised IRQL around it) must "
                       "not fault on that VA.")
            if p2 > 15:
                if is_d1:
                    notes.append("NOTE: p2=0x%X is not a legal IRQL (0-15).  At the "
                                 "real MiLogBadMapper+0x614 site p2 is the live CR8 "
                                 "(mov %%cr8,%%rax), so a 0xFF value proves the "
                                 "parameter block is corrupt." % p2)
                else:
                    notes.append("NOTE: p2=0x%X is not a legal IRQL (0-15); for stop "
                                 "0x%X p2 is the IRQL at the fault, so 0xFF proves "
                                 "the parameter block is corrupt." % (p2, code))
            if p3 not in (0, 1, 8):
                notes.append("NOTE: p3=0x%X is not a legal 0x%X access type (0=read, "
                             "1=write, 8=execute); p3 is corrupt as well."
                             % (p3, code))
            stop_label = "0x%X" % code
        elif is_1e:
            exc_code = p1 & 0xFFFFFFFF
            if (exc_code & 0xFF) == 0xFF:
                verdict = ("CORRUPTION-CLASS (0x1E): KMODE_EXCEPTION_NOT_HANDLED "
                           "with ExceptionCode 0x%08X, whose low byte is the same "
                           "impossible 0xFF seen in the 0xD1 record; this is not a "
                           "0xD1 and it is not a Windows IRQL violation"
                           % exc_code)
                fix = ("resolve p2 through tools\\win_syms.py and correlate with the "
                       "hypervisor flight recorder.  Do NOT apply the 0xD1 page-walk "
                       "verdict to this stop: p1 is an ExceptionCode, not a VA.")
            else:
                verdict = ("0x1E KMODE_EXCEPTION_NOT_HANDLED: ExceptionCode 0x%08X "
                           "raised at 0x%X; resolve p2 with tools\\win_syms.py; no "
                           "0xD1 page-walk verdict applies" % (exc_code, p2))
                fix = ("name the frame at p2 before theorising; this client does not "
                       "decode 0x1E semantics beyond the fields above.")
            notes.append("NOTE: KiBugCheckData[3]=0x%X [4]=0x%X; the 0xD1 fields "
                         "(IRQL/access type/instruction) do not exist for 0x1E."
                         % (p3, p4))
            stop_label = "0x1E"
        else:
            verdict = ("STOP 0x%X: this client has no decoder for this stop code; "
                       "the 0xD1 verdict does NOT apply and no verdict is claimed"
                       % code)
            fix = ("treat the raw KiBugCheckData above as the evidence and extend "
                   "tools\\kd_ack.py with a decoder before drawing a conclusion.")
            stop_label = "0x%X" % code
        self.dump("STOP TYPE: %s" % stop_label)
        self.dump("VERDICT: " + verdict)
        self.dump("FIX: " + fix)
        for n in notes:
            self.dump(n)
        try:
            with open(os.path.join(self.outdir, "VERDICT.txt"), "w",
                      encoding="utf-8") as f:
                f.write(verdict + "\n" + fix + "\n")
            with open(os.path.join(self.outdir, "BUGCHECK.txt"), "w",
                      encoding="utf-8") as f:
                f.write("\n".join(self.dump_messages) + "\n")
            self.event("   BUGCHECK.txt + VERDICT.txt written")
        except OSError as e:
            self.event("!! could not write dump files: %r" % (e,))

    def probe(self):
        """Prove the KD APIs work at the first stop, before boot continues."""
        self.probe_done = True
        self.event("=== KD API probe at first stop (cpu %d) ===" % self.cur_processor)
        if self.nt_base:
            st, data = self.read_memory(self.nt_base, 16)
            ok = data[:2] == b"MZ"
            self.event("probe ReadVirtualMemory: status=%s actual=%d bytes=%s%s"
                       % (st, len(data), data.hex(), "  [MZ header OK]" if ok else ""))
        status, ctxraw = self.get_context()
        ctx = self.parse_context(ctxraw)
        if ctx:
            self.save("probe_context.bin", ctxraw)
            self.event("probe GetContext: status=0x%X Rip=0x%X Rsp=0x%X "
                       "RFlags=0x%X Cs=0x%X Ss=0x%X"
                       % (status, ctx["Rip"], ctx["Rsp"], ctx["EFlags"],
                          ctx["SegCs"], ctx["SegSs"]))
        else:
            self.event("probe GetContext FAILED: status=%s len=%d"
                       % (status, len(ctxraw)))
        sp = self.read_special()
        if sp:
            self.save("probe_special.bin", sp["raw"])
            self.event("probe KSPECIAL: Cr0=0x%X Cr2=0x%X Cr3=0x%X Cr4=0x%X "
                       "(status=%s actual=%d)"
                       % (sp["cr0"], sp["cr2"], sp["cr3"], sp["cr4"],
                          sp["status"], len(sp["raw"])))
            if self.nt_base and sp["cr3"]:
                walk = self.page_walk(self.nt_base, sp["cr3"])
                if walk and walk[-1].get("entry") is not None and \
                        walk[-1]["entry"] & PTE_P:
                    self.event("probe KSPECIAL Cr3 walk of nt_base: 4/4 levels "
                               "present -- Cr3 is live (PTE=0x%X)"
                               % walk[-1]["entry"])
                else:
                    self.event("probe KSPECIAL Cr3 walk of nt_base: NOT present "
                               "(stale Cr3?): %s"
                               % [(w["level"], w.get("entry")) for w in walk])
        else:
            self.event("probe KSPECIAL FAILED")
        self.event("=== probe done ===")

    def cont(self, exc):
        # DBGKD_MANIPULATE_STATE64 (0x38 bytes; union at +0x10)
        # ApiNumber = DbgKdContinueApi = 0x3136 (NOT 1: manipulate API numbers
        # are 0x3130.., and the target answers an unknown one with
        # ReturnStatus=STATUS_UNSUCCESSFUL).
        #
        # ContinueStatus (v44): `exc` is the exception code of the state change
        # (0 for a load-symbols report).
        #   * STATUS_SUCCESS for a load-symbols report;
        #   * DBG_CONTINUE (0x00010001) for a debugger-induced breakpoint
        #     (STATUS_BREAKPOINT 0x80000003).  A break-in is handled BY the
        #     debugger: continuing it with DBG_EXCEPTION_NOT_HANDLED asked the
        #     kernel to dispatch it, and since no handler exists for a
        #     debugger-inserted int3 the guest bugchecked 0x3D
        #     (INTERRUPT_EXCEPTION_NOT_HANDLED) ~95 s after the sample - the
        #     v40 defect recorded in docs/V40_CPU1_ONLINE.md.
        #   * DBG_EXCEPTION_NOT_HANDLED for any other exception: let the OS
        #     dispatch its own fault.
        if not exc:
            cstatus = 0                       # STATUS_SUCCESS
        elif exc == 0x80000003:               # STATUS_BREAKPOINT (break-in)
            cstatus = 0x00010001              # DBG_CONTINUE
        else:
            cstatus = 0x80010001              # DBG_EXCEPTION_NOT_HANDLED
        payload = (struct.pack("<IHHII", 0x3136, 0, 0, 0, 0)
                   + struct.pack("<I", cstatus) + b"\x00" * 36)
        assert len(payload) == 0x38
        pid = self.next_id
        self.last_cont_id = pid
        self.cont_ack_id = pid
        self.cont_ack_ids.append(pid)
        self.send(make_data_packet(2, pid, payload),
                  "CONTINUE id=0x%08X (DbgKdContinueApi 0x3136, ContinueStatus=0x%08X)" % (pid, cstatus))
        self.ncont += 1
        self.next_id ^= 1

    def describe(self, ptype, pid, payload):
        extra = ""
        if ptype in (1, 7) and len(payload) >= 0x28:
            new_state = struct.unpack_from("<I", payload, 0)[0]
            pc = struct.unpack_from("<Q", payload, 0x18)[0]
            extra = " state=%s pc=0x%X" % (STATE_NAMES.get(new_state & 0xFFFF, hex(new_state)), pc)
            if new_state & 0xFFFF == 0x3030 and len(payload) >= 0x30:
                code = struct.unpack_from("<I", payload, 0x20)[0]
                extra += " exc=%s(0x%08X)" % (EXC_NAMES.get(code, "?"), code)
            tail = payload[-72:].split(b"\x00")[0]
            try:
                txt = tail.decode("latin-1")
                if "\\" in txt:
                    extra += " name=%r" % txt
            except Exception:
                pass
        if ptype == 3 and len(payload) >= 4:
            api = struct.unpack_from("<I", payload, 0)[0]
            extra = " api=0x%X %r" % (api, payload[4:160])
        return extra

    def on_packet(self, leader, ptype, pid, payload):
        self.npkts += 1
        extra = self.describe(ptype, pid, payload)
        self.event("<- %s id=0x%08X len=%d%s%s"
                   % (T_NAMES[ptype], pid, len(payload), extra,
                      " [during query]" if self.in_query else ""))
        if leader == LEADER_CTRL:
            if ptype == 4:
                if pid == self.last_query_id:
                    self.event("   our request 0x%08X was ACCEPTED" % pid)
                    self.mark_request_accepted(pid)
                elif pid in self.cont_ack_ids:
                    self.event("   our CONTINUE 0x%08X was ACCEPTED" % pid)
                    self.next_id = pid ^ 1
                    self.cont_ack_id = None
                    self.cont_ack_ids = []
                    self.pending_state = None
                    self.cont_retries = 0
                elif pid == self.last_fileio_id:
                    self.event("   our FILE_IO reply 0x%08X was ACCEPTED" % pid)
                else:
                    self.event("   target ACK id=0x%08X (last continue 0x%08X)"
                               % (pid, self.last_cont_id if self.last_cont_id is not None else -1))
            elif ptype == 5:
                if self.last_sent:
                    self.send(self.last_sent, "RESEND of last debugger packet")
            self.write_status("running")
            return
        self.ack(pid)
        if ptype == 11:
            # a target FILE_IO request: reply or the kernel waits forever
            self.on_file_io(payload)
        if ptype not in (1, 7):
            #
            # NOT a state change.  This used to clear pending_state, which is
            # the KD deadlock: a duplicate/retransmitted STATE_MANIPULATE
            # reply (the target re-sends when our ACK is late) arriving after
            # a stop's CONTINUE was queued cancelled that CONTINUE, and the
            # target waited forever.  A packet that is not a stop says nothing
            # about a stop we still owe a continue for - keep it.
            #
            if ptype == 2 and len(payload) >= MANIPULATE_STATE64_SIZE and not self.in_query:
                #
                # A manipulate reply nobody asked for (a retransmission of an
                # earlier query's answer).  ACK it - the target is waiting for
                # that ACK - but never hand it to a later query and never let
                # it touch the stop state machine.
                #
                self.dup_replies += 1
                if self.dup_replies <= 4 or (self.dup_replies % 256) == 0:
                    self.event("   duplicate STATE_MANIPULATE reply api=0x%X "
                               "ignored (%lu so far)"
                               % (rd_u32(payload, 0), self.dup_replies))
            if ptype not in (1, 7) and ptype != 2:
                self.write_status("running")
            return

        # ---- a KD state change: the target is stopped and waits for us ----
        new_state = rd_u32(payload, 0) & 0xFFFF if len(payload) >= 4 else 0
        if len(payload) >= 8:
            self.cur_processor = rd_u16(payload, 6)
        #
        # The same stop can be re-sent (target retransmit).  Counting it as a
        # new stop would queue a second CONTINUE; dropping it used to clear
        # the pending one.  Recognise the retransmission and keep the pending
        # continue exactly as it is.
        #
        state_key = (pid, new_state, len(payload))
        if (self.last_state_key == state_key and
                self.clock() - self.last_state_at < 5.0):
            self.state_dups += 1
            if self.state_dups <= 4:
                self.event("   duplicate state change id=0x%08X state=0x%X "
                           "ignored - the pending CONTINUE is unchanged"
                           % (pid, new_state))
            self.write_status("running")
            return
        self.last_state_key = state_key
        self.last_state_at = self.clock()
        self.state_changes += 1
        #
        # v44: carry the exception code (0 for a load-symbols report) so the
        # CONTINUE can tell a debugger break-in (STATUS_BREAKPOINT) from a real
        # guest fault.  See cont().
        #
        exc_code = (rd_u32(payload, 0x20)
                    if (new_state == 0x3030 and len(payload) >= 0x30) else 0)
        # A new stop: any ACK still in flight belongs to the previous stop and
        # must not clear this one's continue.
        self.cont_ack_ids = []
        if new_state == 0x3031 and len(payload) >= 0x40:
            base = rd_u64(payload, 0x28)
            size = rd_u32(payload, 0x3C)
            if self.nt_base is None and base:
                self.nt_base = base
                self.nt_size = size
                self.event("   kernel base = 0x%X SizeOfImage = 0x%X"
                           % (base, size))
        if self.in_query:
            #
            # A stop that arrives while a manipulate round-trip is in flight
            # cannot be continued yet (the CONTINUE would interleave with the
            # reply we are waiting for), but it must NOT be dropped: record it
            # and let tick() continue it once the query returns.  Dropping it
            # here was the second half of the deadlock.
            #
            self.event("   (state change arrived during a query -- deferred "
                       "until the query returns)")
            self.pending_state = (pid, exc_code, self.clock(),
                                  self.clock(), 0)
            return
        if self.halted:
            self.event("   bugcheck already captured; keeping the target stopped")
            self.pending_state = None
            return
        if self.nt_base is not None:
            if self.check_bugcheck(payload):
                self.pending_state = None
                self.write_status("bugcheck")
                return
            # The kernel never reports the boot STATUS_BREAKPOINT through KD
            # once a debugger is present (wimd3: 180 loads, 0 exceptions), so
            # run the API probe at the FIRST stop where nt_base is known.
            if not self.probe_done:
                self.probe()
        # every state change (load symbols and exception alike) goes
        # through KdpSendWaitContinue, i.e. the target waits for the
        # debugger's continue after it; the status differs by kind
        #
        # pending_state = (packet id, exception code (0 = none), arrival,
        # sent_at, retries); sent_at == 0 means the CONTINUE has not been
        # queued yet.
        self.pending_state = (pid, exc_code, self.clock(),
                              0.0, 0)
        self.write_status("running")

    def tick(self, now):
        if self.halted or not self.pending_state:
            return
        pid, exc, t_pkt, sent_at, retries = self.pending_state
        if sent_at == 0.0:
            #
            # Queue exactly one CONTINUE per stop, after the stop has been
            # quiet for a moment (a state change that is not followed by a
            # wait must not pollute the stream).
            #
            if now - self.last_rx < 0.20 and now - t_pkt < 0.20:
                return
            if now - t_pkt < 0.40:
                return
            self.cont(exc)
            self.pending_state = (pid, exc, t_pkt, now, 1)
            self.write_status("continue-sent")
            return
        #
        # Already sent.  If the target has sent *anything* since, it has
        # processed the continue (a KD target is stopped only while waiting
        # for it), so never send a second one - that is what "exactly one
        # CONTINUE per manipulate-state" means.  A retransmission is only
        # justified while the target has been completely silent: the serial
        # pipe does not lose bytes, so this is a last-resort resync.
        #
        if self.last_rx > sent_at:
            return
        if now - sent_at < 1.0:
            return
        if self.cont_retries >= 3:
            self.event("!! continue not acknowledged after 3 retransmits; giving up on this state change")
            self.pending_state = None
            self.cont_retries = 0
            return
        self.cont_retries += 1
        self.cont(exc)
        self.pending_state = (pid, exc, t_pkt, now, retries + 1)
        self.write_status("continue-sent")

    def run(self, seconds):
        self.connect()
        end = time.time() + seconds
        while time.time() < end:
            data = self.sock.recv()
            if data == b"":
                self.event("serial endpoint closed")
                break
            if data:
                self.last_rx = time.time()
                #
                # Bound serial.log.  The KD stream is a raw MODE=BYTE COM1
                # capture, so a noisy guest can fill the disk; the protocol
                # work below does not need the log, only the bytes it just
                # read, so stop writing once the cap is reached and say so.
                #
                if (self.max_serial_bytes is None
                        or self.serial_written + len(data) <= self.max_serial_bytes):
                    self.log.write(data)
                    self.log.flush()
                    self.serial_written += len(data)
                elif not self.serial_capped:
                    self.serial_capped = True
                    self.event("!! serial.log capped at %d bytes; "
                               "the KD protocol continues" % self.max_serial_bytes)
                self.parser.feed(data)
                while True:
                    p = self.parser.next_packet()
                    if p is None:
                        break
                    self.on_packet(*p)
            else:
                time.sleep(0.01)
            self.tick(time.time())
        self.write_status("finished")
        self.event("done: packets=%d acks=%d continues=%d file_io_replies=%d "
                   "bugcheck=%s halted=%s"
                   % (self.npkts, self.nacks, self.ncont, self.nfileio,
                      "YES" if self.bugcheck_seen else "no",
                      "YES" if self.halted else "no"))
        self.log.close()
        self.ev.close()
        self.sock.close()


def main():
    ap = argparse.ArgumentParser(
        description="Minimal KD ACK/continue debugger stub on a per-tag COM1 pipe.")
    #
    # The pipe is NOT a constant any more: several rig instances run at once and
    # each one owns "\\.\pipe\kdcom1_<tag>" (the tag is also the name used for
    # every other per-instance resource).  --pipe still wins when given, so
    # every existing invocation is unchanged; --tag only supplies the default
    # pipe name and the default evidence directory, and records both in
    # <out>\PIPE.txt so an artefact always says which pipe it was attached to.
    #
    ap.add_argument("--pipe", default=None,
                    help=r'named pipe to attach to (default: \\.\pipe\kdcom1 or \\.\pipe\kdcom1_<tag>)')
    ap.add_argument("--tag", default=None,
                    help="rig tag: derives the pipe name and the default --out directory")
    ap.add_argument("--port", type=int, default=45678)
    ap.add_argument("--socket", action="store_true", help="use TCP instead of a named pipe")
    ap.add_argument("--out", default=None, help="evidence directory (required without --tag)")
    ap.add_argument("--seconds", type=int, default=1500)
    ap.add_argument("--max-serial-bytes", type=int, default=16 * 1024 * 1024,
                    help="stop growing serial.log past this size (0 = unlimited)")
    a = ap.parse_args()

    tag = a.tag
    if tag is not None and not re.match(r"^[A-Za-z0-9][A-Za-z0-9_]{0,39}$", tag):
        ap.error("--tag must be 1-40 chars of [A-Za-z0-9_], starting with a letter/digit")

    pipe = a.pipe
    if pipe is None:
        pipe = (r"\\.\pipe\kdcom1_" + tag) if tag else r"\\.\pipe\kdcom1"

    out = a.out
    if out is None:
        if not tag:
            ap.error("--out is required when --tag is not given")
        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        out = os.path.join(root, "symbols", "kd", tag, "kdclient")

    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "PIPE.txt"), "w", encoding="utf-8") as f:
        f.write("tag        = %s\n" % (tag or ""))
        f.write("transport  = %s\n" % ("tcp" if a.socket else "named-pipe"))
        f.write("endpoint   = %s\n" % (("127.0.0.1:%d" % a.port) if a.socket else pipe))
        f.write("out        = %s\n" % out)
        f.write("pid        = %d\n" % os.getpid())
        f.write("startedUtc = %s\n" % time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()))
        f.write("argv       = %s\n" % " ".join(sys.argv))

    max_serial = a.max_serial_bytes if a.max_serial_bytes and a.max_serial_bytes > 0 else None
    port = SockPort(a.port) if a.socket else PipePort(pipe)
    Client(out, port, max_serial_bytes=max_serial).run(a.seconds)


if __name__ == "__main__":
    main()
