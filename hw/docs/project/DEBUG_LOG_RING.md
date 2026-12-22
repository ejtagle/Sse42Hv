# Fast debug-log transport: guest memory ring + Bochs hook

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: implemented, measured on both Linux rigs and used to re-run one arm of
the Windows A/B.  Serial remains the **default** transport; the ring is an
opt-in rig instrument (`PcdSse42HvDebugTransport = 1`).

## 1. Why

A 100-character `DEBUG()` line at 115200 8N1 costs **~8.7 ms** inside VMX root
with `IF=0`: `Sse42HvSerialLib.c` writes one byte at a time and waits for
`THRE|TEMT` before each byte.  That is both the dominant run cost and a timing
perturbation: the v32 A2 work (fewer log lines) cut the Clover 1-CPU S3 cycle
from 150.6 s to 92.1 s and COM2 from 293 KB to 52 KB, and the Windows A/B
showed the failure is overhead-sensitive.  The observed 52,750 B serial S3 log
predicts 52,750 x 10 / 115200 = **4.58 s** of pure UART time, which is the
size of the win measured below.

An I/O port (0xE9 style) would still trap to the emulator per byte.  A ring
write is one small memcpy plus a cursor bump; the host drains it off the
emulated hot path.

## 2. Guest transport

Chosen by PCD, so a real-hardware build can never log into a ring nobody
drains:

| PCD | value | meaning |
|---|---|---|
| `PcdSse42HvDebugTransport` | 0 (default) | 16550 at `PcdSerialRegisterBase`; works on real hardware |
| | 1 | memory ring; rig builds only |
| `PcdSse42HvDebugRingBase` | 0 (default) | *preferred* physical address; 0 = let the driver choose |
| `PcdSse42HvDebugRingSize` | 0x11000 | 4 KiB header page + 64 KiB data area (power of two) |

`SerialPortWrite()` in `Sse42HvSerialLib` is the transport abstraction: the
same entry point every `DEBUG()` already goes through.  When ring mode is
selected **and** the ring is armed it calls `Sse42HvDebugRingWrite()`; before
arming (and after a failed reservation) it writes the UART.  The driver entry
point arms the ring before its first `DEBUG()`:

1. re-attach a ring left by a previous entry (S3 resume) at the PCD hint;
2. otherwise `AllocatePages(AllocateAddress, EfiReservedMemoryType, ...)` at
   the PCD hint, then a short candidate list (0x3FE00000 .. 0x3E000000), then
   `AllocateAnyPages`.  A single fixed address is not enough: on the Clover
   rig 0x3FF00000 is outside the usable memory map and the first attempt fell
   back to serial (measured), which is exactly the silent no-op the design
   must avoid;
3. announce the real `{base,size}` to the host on Bochs-only ports
   `0x4E0..0x4E7` (base), `0x4E8..0x4EB` (size), `0x4EC` commit 0x52;
4. print exactly one banner line: `debug transport: ring base=... size=...
   status=...` (or `serial ... status=` on fallback).

The announcement is one-time: there is **no per-message port I/O**.  On real
hardware those ports are unassigned and ignored, and ring mode is not selected
there anyway.  `EfiReservedMemoryType` keeps the OS out of the block after
`ExitBootServices`.

### Ring layout

Header page at offset 0, data area at offset 0x1000 (all little-endian):

| off | field | meaning |
|---|---|---|
| 0x00 | UINT32 magic | 0x53524C47 ("SRLG") |
| 0x04 | UINT32 version | 1 |
| 0x08 | UINT32 header_size | 0x1000 |
| 0x0C | UINT32 data_size | power of two |
| 0x10 | UINT32 flags | BIT0 = ready (set last) |
| 0x14 | UINT32 max_record | 4096 |
| 0x18 | UINT64 head | monotonic producer cursor (bytes), reservation order |
| 0x20 | UINT64 tail | monotonic host cursor (host-owned) |
| 0x28 | UINT32 dropped | messages dropped on overflow |
| 0x2C | UINT32 dropped_bytes | |
| 0x30 | UINT32 lock | bounded producer lock |
| 0x34 | UINT32 sequence | committed records |
| 0x38 | UINT64 committed | |
| 0x40 | UINT32 last_drop_len | |

Record at `data + (cursor & (data_size-1))`:

| off | field | meaning |
|---|---|---|
| 0x00 | UINT32 total_len | 16-byte header + payload, 4-byte aligned |
| 0x04 | UINT32 payload_len | 0xFFFFFFFF = WRAP marker |
| 0x08 | UINT32 sequence | |
| 0x0C | UINT32 commit | "CMMT" (0x544D4D43) written LAST; "WRAP" (0x50415257) |

### Correctness rules

* **The commit word is cleared before the reservation is published.** This is
  not optional: a reader that reaches a just-reserved offset sees the previous
  lap's record there, and that record's "CMMT" is still set.  Consuming it
  makes the host's cursor jump past the producer's `Head`, after which the
  producer's `Head - Tail` free-space check underflows and the ring wedges for
  good (measured on the WinPE rig: `[bx ring: unresynchronisable record ...
  2396 bytes lost`, then no further log).  The producer therefore zeroes the
  target record's `Commit` (and the WRAP record's, if the record wraps)
  *before* storing the new `Head`.
* **No torn lines.** A record's bytes are written before a final `commit`
  store (`MemoryFence` around it).  The host only consumes a record whose
  commit word it has observed, reads the header before the payload, and will
  not consume a record that extends past the `Head` snapshot it is draining.
* **Ordering.** One bounded spin lock covers reserve + copy + commit, so two
  CPUs (BSP and AP VM-exit paths) can never interleave records.  The wait is
  capped (`RING_LOCK_SPIN = 200000` pauses): a CPU that died holding the lock
  costs one message, not the machine, and the drop is counted.
* **Wrap integrity.** A record never straddles the end of the data area: a
  WRAP record is committed first, then the real record at offset 0.
* **Bounded.** `data_size` is a power of two, `max_record` is 4096 (a DEBUG
  line is at most 256 bytes), and the whole block is one `EfiReservedMemory`
  reservation.
* **Overflow policy: drop the newest, count it, never spin.** If a record does
  not fit (`head - tail + need > data_size`) it is dropped and
  `dropped`/`dropped_bytes` are incremented.  The host prints
  `[bx ring: DROPPED N messages / M bytes - guest ring overflow]` the next
  time it drains, so a gap is never silent.  Because the host drains every
  20 ms of emulated time, overflow means the guest produced more than 64 KiB
  inside one tick; under normal logging it never happens (measured 0 drop
  lines in every clean ring run).  The ring thus keeps the OLDEST records,
  which is the bring-up context the log exists for.
* **Re-arm / reboot.** A guest reset re-runs the driver entry, which
  re-initialises the ring.  The header carries a `Generation` counter that is
  preserved across the re-initialisation (RAM survives a warm reset) and
  bumped; the host sees the jump, writes
  `[bx ring: guest re-armed the ring (generation N -> M) ...]`, restarts its
  cursor at 0 and keeps draining the new boot.  Without the counter the fresh
  ring looks like a corrupt record at the old cursor.
* **Writer death.** A record whose commit word never appears is retried for
  ~1 s (50 ticks), then skipped by its (already valid) length and reported as
  `[bx ring: skipped N uncommitted bytes ... (writer died mid-record)]`.
* **S3.** The driver entry can run again after a resume; it re-attaches the
  live ring instead of zeroing it, so the host sees one continuous stream.

## 3. Host hook (Bochs)

`edkenv/Bochs/bochs/iodev/keyboard.cc`, next to the proven
`BX_VGA_RGB`/`BX_VGA_GEOM` remote-control code: same 20 ms emulated timer,
same environment gating, no bochsrc change.

* `BX_LOG_RING=<path>` opens `<path>` (`wb`) at Bochs init and drains the ring
  on every 20 ms tick (not every second: the last records of a crash matter).
* Announce handlers on 0x4E0..0x4EC adopt the guest's `{base,size}`; a bad
  geometry is refused with a message to stderr.  The legacy
  `BX_LOG_RING=0x<base>,0x<size>[,<path>]` form is still accepted.
* Draining reads `head`, consumes committed records from its own `tail`,
  appends payload bytes verbatim (no timestamps), then writes `tail` back to
  the header so the guest's free-space accounting is accurate.
* It tolerates the ring being written concurrently: it never consumes an
  uncommitted record, handles WRAP, bounds each record (`total_len`,
  `payload_len` sanity + a 4 KiB scratch bound), and on a corrupt record it
  resynchronises to `head` and writes the loss to the output.
* Drop/skip/reset gaps are written into the **same** output file as
  `[bx ring: ...]` lines, so a reader of the log sees them.

Output is pure payload, so line-for-line comparison with the serial capture is
possible (`tools/compare_ring_log.py`).

## 4. Building and running

```powershell
# driver: private package, so shared edkenv builds are untouched
powershell -ExecutionPolicy Bypass -File tools\build_fastlog.ps1 -Transport ring -Logging prod
# host: incremental MSVC rebuild; keeps a private bochs-logring.exe and
# restores the shared obj-release\bochs.exe byte-for-byte
powershell -ExecutionPolicy Bypass -File tools\build_bochs_ring.ps1
# container: replace the driver inside the verified kernel container
python tools\repack_container.py bochstest\par\lb_par_s3.bin ^
       bochstest\Sse42HvDxe_fastlog_ring-prod.efi bochstest\par\lb_fl_s3_ring.bin
# run: -Ring makes the runner set BX_LOG_RING to a TAG-DERIVED path
powershell -ExecutionPolicy Bypass -File bochstest\par\run_par.ps1 -Mode Clover ^
       -Tag fl_s3r2 -Lb par\lb_fl_s3_ring.bin -Ring ^
       -Bochs edkenv\Bochs\bochs\obj-release\bochs-logring.exe
```

Parallel isolation: the runner already derives every writable path from
`-Tag`; the ring file is `bochstest\par\ring_<tag>.txt` and the `-Bochs`
binary and its SHA256 are recorded in `RESULT.json -> inputs`.  Two instances
of the same ring image get two files; measured in pool `fl_par_x2`
(`symbols/kd/fl_par1/ring_fl_par1.txt`, `symbols/kd/fl_par2/ring_fl_par2.txt`,
both 26,752 B, each with its own banner, both runs exit 0 and reach
`Run /init`).

## 5. Measurements (same workload, serial vs ring)

All runs sequential (one Bochs at a time) unless noted; `wall_s` from the
runner.  Driver = fastlog RELEASE, shipped post-A2 logging (`DEBUG_ERROR`
only), same container/kernel/disk.  Wall time is a host-contended clock: the
pairs below are one-after-another on an 8-CPU host also used by other agents,
so the *spread between repeats* is part of the result.

| rig | serial wall (s) | ring wall (s) | delta | serial driver bytes | ring bytes |
|---|---|---|---|---|---|
| Clover 1-CPU S3, 3 pairs (`S3INIT: WAKE-OK`) | 93.3 / 92.5 / 92.7 (mean 92.83) | 86.0 / 87.3 / 89.9 (mean 87.73) | **-5.10 s (-5.5 %)** | 52,750 | 52,889 |
| Clover 1-CPU S3, final binary (1 pair) | 100.3 | 89.8 | -10.5 s | 52,755 | 56,090 |
| Clover 2-CPU `/init` | 104.9 / 92.0 | 101.8 / 102.0 | -3.1 / +10.0 (host noise) | 49,014 | 48,657 |
| OVMF 2-CPU `/init`, 2 pairs | 100.7 / 99.2 (mean 99.95) | 93.1 / 91.1 (mean 92.1) | **-7.85 s (-7.9 %)** | 26,903 (incl. 177 B OVMF text) | 26,752 |

The 3-pair Clover S3 result is the primary measurement: -5.1 s against the
UART-time prediction for that log (52,750 x 10 / 115200 = **4.58 s**), the
difference being the run-to-run spread.  OVMF reproduces the direction
(-7.9 %) but its log is half the size while the saving is larger - the wall
clock there is dominated by host speed (the same 2.3 s of emulated UART time
costs more wall time when the host runs slower than the configured IPS).
Clover 2-CPU `/init` logs ~48 KB, whose 4.2 s of UART time is below the
+/-10 s host noise of a single pair on each side, and the two pairs disagreed
in sign: no wall-time claim is made for that rig, only the log volume.
A same-binary repeat pair (serial 100.3 / ring 89.8) shows the final fixed
binary behaves the same way.

Guest-side progress is unchanged: `S3INIT: WAKE-OK` and `Run /init` appear in
every run, and `ring_health` was
`active=1 markers=0 drop_lines=0 skip_lines=0 bad_lines=0` in every final ring
run.  (KAT 126/0 needs INFO logging; it is measured in the noisy ring runs
`fl2_x2r1`, `fl_x2r1` and `fl_wsm1`: `[KAT] === Summary: 126 passed,
0 failed ===`.)

## 5a. Verification matrix

| check | evidence | result |
|---|---|---|
| Clover 1-CPU S3 serial (default transport), 3 runs | `fl_s3s2/3/4`, `fl2_s3s1` | `S3INIT: WAKE-OK`, COM2 52,750 B |
| Clover 1-CPU S3 ring, 4 runs | `fl_s3r2/3/4`, `fl2_s3r1` | `WAKE-OK`, 0 markers, 52-56 KB |
| Clover 2-CPU `/init` serial + ring | `fl_c2s1`, `fl_c2r1`, `fl2_c2s1`, `fl2_c2r1` | `Run /init`, 0 markers |
| OVMF 2-CPU `/init` serial + ring | `fl_ovs1/2`, `fl_ovr1/2`, `fl2_ovs1`, `fl2_ovr1` | `Run /init`, 0 markers |
| x2APIC profile boots (ring, noisy) | `fl_x2r1`, `fl2_x2r1` | `Run /init`, KAT 126/0, exit 30,000 |
| parallel isolation, 2 ring instances | pool `fl_par_x2` (pre-fix) and `fl3_par_x2` (final) | both exit 0, `Run /init`, two distinct `ring_<tag>.txt` files, 0 markers |
| KAT total unchanged (no tests added) | `fl2_x2r1` ring log | 126 passed / 0 failed |
| serial is still the default | `PcdSse42HvDebugTransport=0` in the committed DSC/DEC | serial runs log to COM2, ring file empty |
| serial still works on a real-hardware-shaped build | serial-prod driver on both rigs | boots/logs as before, one extra transport banner line |

On the 2-CPU rigs the ring also *captures more* than COM2: with two CPUs
calling `DEBUG()` concurrently the 16550 path (no lock) loses/overwrites
characters, while the ring's lock serialises whole records.  Clover 2-CPU
`/init`: 420 serial lines vs 455 ring lines (pre-fix pair) and **0** serial
message classes missing from the ring.  The ring is not merely faster, it is
the more complete record under SMP.

### Content equivalence

`tools/compare_ring_log.py` compares the captures after dropping the one
transport-banner line and masking run-varying values (hex/dec numbers and the
`prev:` instruction-byte dumps, which are guest memory read through a VM86 CS
base and differ between any two boots).  A "message class" is a line with
those values masked; burst lengths of repeated lines are collapsed, because
they depend on guest timing in both transports.

| comparison | message classes (set) | missing/extra | ring gaps | class sequence (LCS) |
|---|---|---|---|---|
| serial vs serial (Clover S3) | identical | 0 / 0 | n/a | 1.0000 |
| serial vs ring (Clover S3, 3-pair binary) | identical | 0 / 0 | 0 | 0.9753 |
| serial vs ring (Clover S3, final binary) | ring superset | 0 / 2 (timing-dependent FLIGHT diagnostics) | 0 | 0.9341 |
| serial vs ring (Clover 2-CPU `/init`) | ring missing 1 timing-dependent FLIGHT line | 1 / 0 | 0 | 0.9833 |
| serial vs ring (OVMF `/init`) | ring superset | 0 / 3 | 0 | 0.9655 |

Clover S3 (private COM2): every message class of the serial log is present in
the ring log and vice versa; the sequence differs only in the run length of
bursty repeated lines (`MODE CR0w` during the boot-script replay) and in the
timing-dependent `FLIGHT SELF-TRIGGER` diagnostic, which fired in some runs
and not others in *both* transports.  No `[bx ring: ...]` gap marker appeared
in any final run: nothing was dropped, skipped or torn.

OVMF shares COM2 with the firmware's own debug output, so the serial capture
contains interleaved/torn lines (e.g. `S3 REFUSED ... see d[Sse42Hv] VMWRITE
...`).  The ring log contains the intact messages the serial log lost
(`ACPI surface: no RSDP in the config table`, the full `S3 REFUSED` text, the
CPU1 park line, the x2APIC capability line).  For every intact serial line
the ring has the same message; the ring is strictly cleaner, not lossy.

## 6. Windows A/B re-run with the fast logger

The v32 A/B compared master+A1-switch with A1/A2 toggled on the WinPE probe
(2 vCPU, `bc_w_run_shell3.txt`, 900 s, content-aware `crash_detect.py`):

| arm | A1 | A2 (logging) | CRASH | N | rate |
|---|---|---|---|---|---|
| base | off | off (pre-v32 noisy, ~76 KB/boot) | 3 | 4 | 75 % |
| a1 | on | off | 0 | 4 | 0 % |
| a2 | off | on (shipped) | 0 | 4 | 0 % |
| both | on | on | 0 | 4 | 0 % |

If the transport overhead (8.7 ms/line with `IF=0`) was a confounder, the
noisy **base** arm should change when the same logging volume goes through the
ring.  Re-run: same tree (`89635e9` + the ring patch), same PCDs
(`PcdDebugPrintErrorLevel 0x80000040`, `PcdSse42HvExitStats`,
`PcdSse42HvHotPathTrace` TRUE, A1 `PcdSse42HvVm86OnlyIntrArming` FALSE,
`PcdSse42HvLinuxDropIoApic` TRUE), same media/config, `-Ring`:

| ring arm binary | CRASH | CLEAN | N | rate |
|---|---|---|---|---|
| pre-fix (bochs D9764EF0, efi 83169E1F) | 3 | 1 | 4 | 75 % |
| final (bochs D4665A64, efi 2524D3FC) | 2 | 0 | 2 | 100 % |
| **combined** | **5** | **1** | **6** | **83 %** |

Fisher exact vs the recorded base arm (3/4): two-sided **p = 1.0**.  The
crash signature is identical every time: 98.6 % blue field, 196 text rows,
changed and then stopped changing, settled 397-448 s before the budget end.
The ring logs carry the full noisy volume (79 KB, KAT 126/0, heartbeat and
CR3 trace lines) with zero drops.

**Conclusion: the fast logger does NOT change the crash rate.**  Removing the
8.7 ms/line serial cost does not suppress the bugcheck, so the earlier A1/A2
result was not measuring a logging-overhead artefact: A1 and A2 suppress the
crash through their functional changes (VM86-only external-interrupt exiting,
fewer VM exits), not by making the machine faster.  The one CLEAN ring run
(`fl_ab_r4`) is the same kind of run-to-run variation as the recorded arm's
one CLEAN run.

A caveat on the ring logs of this rig only: both WinPE ring logs contain two
`[bx ring: ...]` gap markers (3,432 bytes lost out of 79 KB, 4.3 %), located
where a second `debug transport:` banner appears at the first ring wrap
(a second driver entry/attach in this loader path - the clean Clover/OVMF runs
show exactly one banner and zero markers).  The gap is *marked* in the log,
logging resumes, and the crash evidence is unaffected; the exact cause of the
second entry is not resolved (see §8).

## 7. Artifacts

| artifact | bytes | sha256 |
|---|---|---|
| `bochstest/Sse42HvDxe_fastlog_serial-prod.efi` | 465,344 | `D05024D76A3173451963288C65AC4ABA9531E1EC484073DF105EA87248D07B55` |
| `bochstest/Sse42HvDxe_fastlog_ring-prod.efi` | 465,344 | `BF7D8939BAF259E1FCEB11F8889BE56355F52DA19083075DC9302E79F0BB7B9B` |
| `bochstest/Sse42HvDxe_fastlog_ring-noisy-x2.efi` | 465,344 | `3352150D410A2405C1AE5169E1DCF37816993E0A47E2622893736EA4BDD7612E` |
| `bochstest/Sse42HvDxe_fastlogab_ring-noisy.efi` | 465,408 | `2524D3FC63FD49ACE326BB7E1A7C5B61EA53BB56A17228C2609779114C5F8022` |
| `bochstest/Sse42HvDxe_fastlogbase_ring-repo.efi` | 451,872 | `B80A4824D81D2314E535ACB28AEF4E808FACEF040D2E4E5F4DB66BE38016C636` |
| `edkenv/Bochs/bochs/obj-release/bochs-logring.exe` | 2,463,232 | `D4665A64C8EE94CC833DCA4A8AFC00941B7DFC48186D2251642C0052A209F0C8` |
| shared `obj-release/bochs.exe` (restored) | 2,457,600 | `899EC09DDB3BB826A70046353CE86C43442FB206DE6DF01427A95F763CE3AE30` |
| `bochstest/par/lb_fl_s3_{serial,ring}.bin` | 35,165,613 | kernel `328E60C8…`, initrd 2,013 B |
| `bochstest/par/lb_fl_lin_{serial,ring}.bin` | 35,163,600 | kernel `328E60C8…`, no initrd |

Pre-fix binaries used for the 3-pair S3 / 2-pair OVMF measurements and the
first four A/B runs: driver `Sse42HvDxe_fastlog_{serial,ring}-prod.efi`
(`D15BEC71…` / `051E0003…`), `Sse42HvDxe_fastlogab_ring-noisy.efi`
(`83169E1F…`), bochs `D9764EF0…`.  The difference is the ring bookkeeping fix
described in §2; the serial transport code path is unchanged.

## 8. What is not exercised / known issues

* Real hardware: ring mode is a rig-only PCD; serial remains the shipped
  default and no real board was tested with this change (S3 on real hardware
  is already unvalidated - `docs/S3_REAL_HARDWARE_UNVALIDATED.md`).
* Forced overflow: the drop path is implemented and documented but no run
  produced a full ring (the host drains 64 KiB every 20 ms).  It is visible by
  construction (counters + host `DROPPED` line).
* Writer-death skip: same - implemented, not naturally triggered.
* **WinPE second-entry gap (open).**  In the WinPE probe only, a second
  `debug transport:` banner appears at the first ring wrap and the host loses
  3,432 bytes around it (two marked gaps).  Exactly one `raw CPUID` and one
  KAT-harness line precede/follow it, so it is not a full second driver
  entry; the Clover/OVMF rigs (one banner, zero markers) and the 2-CPU
  Clover run are clean.  This needs a guest-side entry/attach counter to
  resolve; it does not affect the crash verdicts (the log resumes and the
  crash signature is captured).
* The ring's S3 re-attach path: the driver entry does not run again on the PI
  S3 resume path in these rigs (the ring log has exactly one banner), so the
  attach code is covered only by the cold-boot zero-init path.
* `tools/build_efi.ps1` (the canonical shared-package build) was not run -
  the private-package builds are the sanctioned pattern here; the shared
  `Sse42Hv` package still holds the old serial library until it is resynced.
