#!/usr/bin/env python3
"""Kernel-authoritative CPU online probe over the KD serial pipe.

Purpose
-------
Answer "how many processors are ONLINE (not installed) and is CPU1 still
executing?" from the Windows kernel itself, without any guest-side tool.

It reuses the proven KD stub in tools/kd_ack.py (ACK/continue, virtual-memory
reads, file-I/O replies), and adds:

  * a debugger-requested BREAK-IN: a single 0x62 byte on the serial line
    (BREAKIN_PACKET_BYTE; kdcom treats a break-in byte followed by a receive
    timeout as the break-in, see ReactOS kdserial.c KdpReceivePacketLeader).
    The target latches it in KdPollBreakIn and stops, so we can sample at a
    chosen moment;
  * PERIODIC samples (--every seconds) of kernel globals resolved through the
    ntoskrnl base the target itself reports in the load-symbols state change:

        nt!KeNumberProcessors        UCHAR   installed count (== GetSystemInfo)
        nt!KeNumberProcessorsGroup0  UCHAR   group-0 installed count
        nt!KeMaximumProcessors       ULONG   array bound
        nt!KeActiveProcessors        KAFFINITY  ONLINE processor mask
        nt!KiProcessorBlock          PRCB*[]   per-processor control blocks

    and per PRCB (offsets from the matching ntkrnlmp.pdb, build 10.0.26100):

        +0x004 LegacyNumber     +0x007 IdleHalt     +0x024 Number
        +0x008 CurrentThread    +0x018 IdleThread
        +0x2E8 ContextFrame.Rip +0x288 ContextFrame.Rsp
        +0x38C0 LastTick        +0x38C4 ClockInterrupts

    ClockInterrupts/LastTick are monotonic per-CPU counters.  A vCPU that is
    parked (never scheduled again) stops taking timer interrupts, so its
    counters freeze; a running CPU's keep advancing between samples.  That is
    the per-CPU activity sampler the AP-online claim needs.

Usage
-----
    python tools/kd_cpuprobe.py --tag v40w1 --seconds 2600 \
        --out symbols\\kd\\v40w1\\kdclient --every 240

The KD pipe-server is created by Bochs and blocks until a client attaches, so
this process must start before Bochs (run_par_probe.ps1 does that).
"""
import argparse
import csv
import importlib.util
import json
import os
import struct
import time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("kd_ack", os.path.join(HERE, "kd_ack.py"))
kd = importlib.util.module_from_spec(spec)
spec.loader.exec_module(kd)

BREAKIN = b"\x62"
DBGKD_GET_VERSION_API = 0x3146

# fallback when the client attaches LATE (--late): the target's initial
# load-symbols state change was deliberately not acknowledged so Windows could
# time out and boot with every CPU, so nt_base must come from GetVersion64.
# DBGKD_GET_VERSION64: Major(2) Minor(2) Proto(1) Secondary(1) Flags(2)
# MachineType(2) MaxPacket(1) MaxState(1) MaxManip(1) Simulation(1) Unused(2)
# then KernBase (u64) at union+0x10; the union itself is at +0x10 of
# DBGKD_MANIPULATE_STATE64, so KernBase is at payload offset 0x20.
OFF_GET_VERSION_KERNBASE = 0x20

# ntoskrnl RVAs from symbols/cache/ntoskrnl.publics.tsv (ntkrnlmp.pdb,
# 10.0.26100.1).  The kernel base comes from the target's own load-symbols
# packet, so these are stable for this WinPE build and only this build.
RVA_KE_NUMBER_PROCESSORS = 0xFC4A80        # UCHAR
RVA_KE_NUMBER_PROCESSORS_G0 = 0xFC4B2E     # UCHAR
RVA_KE_MAXIMUM_PROCESSORS = 0xFC4B28       # ULONG
RVA_KE_ACTIVE_PROCESSORS = 0xFC5110        # KAFFINITY (UINT64)
RVA_KI_PROCESSOR_BLOCK = 0xFC6C00          # PRCB *[KeMaximumProcessors]
#
# v44: nt!KiBugCheckData (ULONG_PTR[5] = code + 4 parameters) is read on every
# sample so a later bugcheck is captured from the kernel itself.  A zero code
# means "no bugcheck".  Before v44 the KD path was broken (unknown-MSR #GP in
# the debugger path), so this instrument could never be exercised.
#
RVA_KI_BUGCHECK_DATA = 0xF21300            # ULONG_PTR KiBugCheckData[5]
#
# v55: KiBugCheckDataInitialized (ntoskrnl.publics.tsv 0xE65C44) is the flag the
# kernel keeps next to the array.  Reading it lets the probe say whether the
# kernel itself believes a bugcheck is recorded, instead of only showing five
# words that some other writer could have left there.
#
RVA_KI_BUGCHECK_INITIALIZED = 0xE65C44     # BOOLEAN/ULONG, first byte is the flag

# KPRCB field offsets (llvm-pdbutil pretty --classes --include-types=_KPRCB).
KPRCB_LEGACY_NUMBER = 0x004
KPRCB_IDLE_HALT = 0x007
KPRCB_CURRENT_THREAD = 0x008
KPRCB_IDLE_THREAD = 0x018
KPRCB_NUMBER = 0x024
KPRCB_CONTEXT_RSP = 0x288
KPRCB_CONTEXT_RIP = 0x2E8
KPRCB_LAST_TICK = 0x38C0
KPRCB_CLOCK_INTERRUPTS = 0x38C4

MAX_CPUS = 64


def u8(b, o):
    return b[o] if len(b) > o else None


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0] if len(b) >= o + 4 else None


def u64(b, o):
    return struct.unpack_from("<Q", b, o)[0] if len(b) >= o + 8 else None


class ProbeClient(kd.Client):
    def __init__(self, outdir, port, every=240.0, late=0.0, max_serial_bytes=None):
        super().__init__(outdir, port, max_serial_bytes=max_serial_bytes)
        self.every = every
        self.late = late
        self.late_done = (late <= 0.0)
        self.dropped = 0
        self.last_break = None            # armed by the first KD stop
        self.sampling = False
        self.break_sent = False
        self.retries = 0
        self.samples = []
        self.report_path = os.path.join(outdir, "cpu_probe.txt")
        self.csv_path = os.path.join(outdir, "cpu_probe.csv")
        with open(self.report_path, "w", encoding="utf-8") as f:
            f.write("# kernel-authoritative CPU online/activity probe\n")
        with open(self.csv_path, "w", encoding="utf-8", newline="") as f:
            csv.writer(f).writerow([
                "wall_s", "nt_base", "ke_number_processors",
                "ke_number_processors_group0", "ke_maximum_processors",
                "ke_active_mask", "ke_active_count",
                "cpu", "prcb", "number", "idle_halt", "clock_interrupts",
                "last_tick", "d_clock_interrupts", "d_last_tick", "rip",
                "current_thread"])

    # ------------------------------------------------------------------
    def report(self, msg):
        self.event(msg)
        with open(self.report_path, "a", encoding="utf-8") as f:
            f.write(msg + "\n")

    def send_breakin(self, why):
        self.event("=== KD BREAK-IN (%s): sending 0x62 ===" % why)
        try:
            ok = self.sock.send(BREAKIN)
            self.event("    break-in byte %s" % ("sent" if ok else "SHORT WRITE"))
        except OSError as e:
            self.event("!! break-in send failed: %r" % (e,))
        self.last_break = self.clock()
        self.break_sent = True
        self.retries = 0

    # ------------------------------------------------------------------
    def tick(self, now):
        base_ret = super().tick(now)
        if self.halted:
            return base_ret
        #
        # LATE ATTACH: the initial load-symbols handshake is deliberately not
        # acknowledged, so Windows times out, decides no debugger is present
        # and boots with every CPU (measured: an ACKed boot stays single-CPU;
        # the same media with no client starts both APs).  Once the guest has
        # booted, send a break-in and take over for real.
        #
        if not self.late_done:
            if (now - self.t0) >= self.late:
                self.late_done = True
                self.event("=== late attach: %.0fs elapsed -> KD break-in ===" % self.late)
                self.last_break = now
                self.send_breakin("late attach")
            return base_ret
        if self.every <= 0 or self.last_break is None:
            return base_ret                  # KD not alive yet
        if not self.break_sent and (now - self.last_break) >= self.every:
            self.send_breakin("periodic %.0fs" % self.every)
        elif self.break_sent and (now - self.last_break) >= 10.0:
            # the break-in was not latched (long non-polling path); retry
            self.retries += 1
            if self.retries <= 6:
                self.send_breakin("retry %d" % self.retries)
        return base_ret

    # ------------------------------------------------------------------
    def on_packet(self, leader, ptype, pid, payload):
        if not self.late_done:
            self.dropped += 1
            if self.dropped <= 3 or (self.dropped % 100) == 0:
                self.event("   (late attach: ignoring packet type=%d id=0x%08X, "
                           "%d dropped so Windows can time the debugger out)"
                           % (ptype, pid, self.dropped))
            return
        states_before = self.state_changes
        super().on_packet(leader, ptype, pid, payload)
        if self.state_changes > states_before and self.last_break is None:
            # KD alive: arm the periodic sampler
            self.last_break = self.clock()
        if self.sampling or not self.break_sent:
            return
        if leader != kd.LEADER_DATA or ptype not in (1, 7):
            return
        if self.state_changes <= states_before:
            return
        self.sampling = True
        self.break_sent = False
        try:
            if self.nt_base is None:
                self.get_kernel_base()
            self.do_sample()
        except Exception as e:                       # never leave the target stopped
            self.event("!! probe failed: %r" % (e,))
        finally:
            self.sampling = False
            self.last_break = self.clock()

    # ------------------------------------------------------------------
    def get_kernel_base(self):
        """DbgKdGetVersionApi: the only base source when attaching late."""
        rep = self.query(DBGKD_GET_VERSION_API, b"", "GetVersion64")
        if rep is None or len(rep) < OFF_GET_VERSION_KERNBASE + 8:
            self.event("!! GetVersion64 gave no kernel base")
            return None
        kern = u64(rep, OFF_GET_VERSION_KERNBASE)
        if kern:
            self.nt_base = kern
            self.event("   GetVersion64 KernBase = 0x%X" % kern)
        return kern

    # ------------------------------------------------------------------
    def vm_read(self, addr, size):
        status, data = self.read_memory(addr, size)
        if not data:
            self.event("!! read 0x%X+0x%X status=0x%X" % (addr, size, status or 0))
        return data or b""

    def do_sample(self):
        base = self.nt_base
        if base is None:
            raise RuntimeError("nt_base unknown (no load-symbols state change?)")
        wall = round(self.clock() - self.t0, 2)

        num_raw = self.vm_read(base + RVA_KE_NUMBER_PROCESSORS, 8)
        num = u8(num_raw, 0)
        g0 = u8(self.vm_read(base + RVA_KE_NUMBER_PROCESSORS_G0, 8), 0)
        kmax = u32(self.vm_read(base + RVA_KE_MAXIMUM_PROCESSORS, 4), 0)
        #
        # KeActiveProcessors is a KAFFINITY_EX in this build:
        #   USHORT Count; USHORT Size; <pad>; ULONG64 Bitmap[1]...
        # (evidence: a single-CPU boot reads 0x0000000000200001 = Count 1,
        # Size 0x20; a plain KAFFINITY would mean "CPU0 and CPU21", impossible
        # on this 2-CPU platform).  Count is the kernel's ONLINE processor
        # count; Bitmap[0] is the online mask for group 0.
        #
        act_raw = self.vm_read(base + RVA_KE_ACTIVE_PROCESSORS, 16)
        act_ex_count = struct.unpack_from("<H", act_raw, 0)[0] if len(act_raw) >= 2 else None
        act_ex_size = struct.unpack_from("<H", act_raw, 2)[0] if len(act_raw) >= 4 else None
        active = u64(act_raw, 8) if len(act_raw) >= 16 else 0
        active_plain = u64(act_raw, 0) if len(act_raw) >= 8 else 0

        #
        # v44: the bugcheck instrument.  KiBugCheckData is zero until the
        # kernel bugchecks; read it on every sample so the next regression
        # leaves its code and four parameters in cpu_probe.txt and the JSON.
        # (The v40/v41 arms could not read it: the KD path itself was broken
        # by the unknown-MSR #GP policy until the v44 allowlist fix.)
        #
        bugcheck = None
        try:
            bc_raw = self.vm_read(base + RVA_KI_BUGCHECK_DATA, 40)
            if len(bc_raw) >= 40:
                bc_vals = struct.unpack_from("<5Q", bc_raw, 0)
                bugcheck = {"code": bc_vals[0], "params": list(bc_vals[1:])}
        except Exception as e:
            self.event("!! KiBugCheckData read failed: %r" % (e,))
        #
        # v55: the kernel's own "a bugcheck is recorded" flag, read next to the
        # array so a non-zero code can be classified instead of guessed at.
        #
        bc_init = None
        try:
            init_raw = self.vm_read(base + RVA_KI_BUGCHECK_INITIALIZED, 8)
            if init_raw:
                bc_init = init_raw[0]
        except Exception as e:
            self.event("!! KiBugCheckDataInitialized read failed: %r" % (e,))

        limit = min(max(kmax or 0, 8), MAX_CPUS)
        block = self.vm_read(base + RVA_KI_PROCESSOR_BLOCK, limit * 8)
        prcbs = []
        for i in range(limit):
            prcb = u64(block, i * 8) if len(block) >= i * 8 + 8 else None
            ent = {"cpu": i, "prcb": prcb, "number": None, "idle_halt": None,
                   "clock_interrupts": None, "last_tick": None, "rip": None,
                   "current_thread": None}
            if prcb:
                head = self.vm_read(prcb, 0x40)
                tail = self.vm_read(prcb + KPRCB_LAST_TICK, 8)
                rip = u64(self.vm_read(prcb + KPRCB_CONTEXT_RIP, 8), 0)
                ent.update({
                    "number": u32(head, KPRCB_NUMBER),
                    "idle_halt": u8(head, KPRCB_IDLE_HALT),
                    "clock_interrupts": u32(tail, 0),
                    "last_tick": u32(tail, 4),
                    "rip": rip,
                    "current_thread": u64(head, KPRCB_CURRENT_THREAD),
                })
            prcbs.append(ent)

        prev = self.samples[-1] if self.samples else None
        prev_by_cpu = {}
        if prev:
            for e in prev["prcbs"]:
                prev_by_cpu[e["cpu"]] = e

        self.report("--- sample at t=%.1fs ---" % wall)
        self.report("  nt_base=0x%X" % base)
        self.report("  KeNumberProcessors=%s  Group0=%s  KeMaximumProcessors=%s" %
                    (num, g0, kmax))
        self.report("  KeActiveProcessors (KAFFINITY_EX) Count=%s Size=%s "
                    "bitmap0=0x%X  <-- KERNEL ONLINE SET"
                    % (act_ex_count, act_ex_size, active))
        self.report("  (raw first 8 bytes 0x%X; a plain-KAFFINITY reading would be "
                    "popcount=%d)" % (active_plain, bin(active_plain).count("1")))
        rows = []
        for e in prcbs:
            if not e["prcb"]:
                continue
            p = prev_by_cpu.get(e["cpu"], {})
            dc = dl = None
            if p.get("clock_interrupts") is not None and e["clock_interrupts"] is not None:
                dc = e["clock_interrupts"] - p["clock_interrupts"]
            if p.get("last_tick") is not None and e["last_tick"] is not None:
                dl = e["last_tick"] - p["last_tick"]
            self.report("  cpu%d prcb=0x%X number=%s idleHalt=%s clkInt=%s (+%s) "
                        "lastTick=%s (+%s) rip=0x%X" %
                        (e["cpu"], e["prcb"], e["number"], e["idle_halt"],
                         e["clock_interrupts"], dc, e["last_tick"], dl,
                         e["rip"] or 0))
            rows.append([wall, "0x%X" % base, num, g0, kmax, "0x%X" % active,
                         act_ex_count, e["cpu"], "0x%X" % e["prcb"],
                         e["number"], e["idle_halt"], e["clock_interrupts"],
                         e["last_tick"], dc, dl,
                         "0x%X" % (e["rip"] or 0),
                         "0x%X" % (e["current_thread"] or 0)])
        with open(self.csv_path, "a", encoding="utf-8", newline="") as f:
            csv.writer(f).writerows(rows)

        sample = {"wall": wall, "nt_base": base, "number": num, "group0": g0,
                  "maximum": kmax, "active": active, "active_plain": active_plain,
                  "active_ex_count": act_ex_count, "active_ex_size": act_ex_size,
                  "prcbs": prcbs, "bugcheck": bugcheck,
                  "bugcheck_initialized": bc_init}
        self.samples.append(sample)
        with open(os.path.join(self.outdir, "cpu_probe.json"), "w", encoding="utf-8") as f:
            json.dump(self.samples, f, indent=2)

        # one-line verdict for the log
        alive = []
        for e in prcbs:
            p = prev_by_cpu.get(e["cpu"], {})
            if (p.get("clock_interrupts") is not None and
                    e["clock_interrupts"] is not None):
                alive.append("cpu%d:+%d" % (e["cpu"],
                                            e["clock_interrupts"] - p["clock_interrupts"]))
        if alive:
            self.report("  per-CPU clock-interrupt delta since the previous sample: %s"
                        % " ".join(alive))
        #
        # v44: the bugcheck instrument's report line (see the read above).
        #
        if bugcheck:
            self.report("  KiBugCheckData code=0x%X p1=0x%X p2=0x%X p3=0x%X "
                        "p4=0x%X initialized=%s%s"
                        % (bugcheck["code"], bugcheck["params"][0],
                           bugcheck["params"][1], bugcheck["params"][2],
                           bugcheck["params"][3],
                           "unknown" if bc_init is None else "0x%X" % bc_init,
                           " (no bugcheck)" if bugcheck["code"] == 0 else ""))
        else:
            self.event("!! KiBugCheckData was not read this sample")
        self.report("  VERDICT: installed=%s  KeActiveProcessors.Count=%s  "
                    "online_bitmap0=0x%X" % (num, act_ex_count, active))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pipe", default=None)
    ap.add_argument("--tag", default=None)
    ap.add_argument("--out", default=None)
    ap.add_argument("--seconds", type=int, default=2400)
    ap.add_argument("--every", type=float, default=240.0,
                    help="seconds between break-in samples (0 disables)")
    ap.add_argument("--late", type=float, default=0.0,
                    help="ignore the initial KD handshake for N s so Windows boots "
                         "with every CPU, then break in")
    ap.add_argument("--max-serial-bytes", type=int, default=16 * 1024 * 1024)
    a = ap.parse_args()

    tag = a.tag
    pipe = a.pipe or (r"\\.\pipe\kdcom1_" + tag if tag else r"\\.\pipe\kdcom1")
    out = a.out or (os.path.join(os.path.dirname(HERE), "symbols", "kd", tag, "kdclient")
                    if tag else None)
    if not out:
        ap.error("--out or --tag required")
    os.makedirs(out, exist_ok=True)

    with open(os.path.join(out, "PIPE.txt"), "w", encoding="utf-8") as f:
        f.write("tag        = %s\npipe       = %s\nout        = %s\npid        = %d\n"
                "every_s    = %s\nlate_s     = %s\nstartedUtc = %s\n"
                % (tag or "", pipe, out, os.getpid(), a.every, a.late,
                   time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())))

    port = kd.PipePort(pipe)
    client = ProbeClient(out, port, every=a.every, late=a.late,
                         max_serial_bytes=a.max_serial_bytes or None)
    client.run(a.seconds)


if __name__ == "__main__":
    main()

