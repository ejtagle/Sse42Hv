# V54 — merge of `v53-audit`, MADT type-9 verdict, rigs and disk reclaim

> **Historical record.** This document records the state of the project as of revision V54 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Round: merge `v53-audit` (`69852ee`) into `master` (`b061390`) and verify it.
Everything below was produced on the merged tree (`aa5dd8d`, i.e. `69852ee`
plus the KAT-label follow-up) at
`work\Sse42HvDxe`, private package `edkenv\edk2\Sse42HvV54`
(`tools\build_v54.ps1`).

## 1. MADT type-9 layout — verdict: v53 is correct

The merge task asserted the Processor Local x2APIC layout is
`+4 = UID, +8 = x2APIC ID, +12 = Flags`.  That is reversed.

**ACPI Specification 6.3, §5.2.12.12, Table 5-58** (printed page 161):

| Field | Length | Offset |
|---|---|---|
| Type | 1 | 0 |
| Length | 1 | 1 |
| Reserved | 2 | 2 |
| **X2APIC ID** | 4 | **4** |
| **Flags** | 4 | **8** |
| **ACPI Processor UID** | 4 | **12** |

Extracted from the published `acpi_spec_6.3_201901.pdf` (PDF page 214); the
verbatim extract is `tmp/spec_x2apic_6_3.txt`.  The structure is 16 bytes, so
there is no "Clock ID at +16" — that field belongs to other ACPI tables.

Independent agreement:

* EDK2 `MdePkg/Include/IndustryStandard/Acpi60.h:490-497` and `Acpi63.h:496-503`:
  `Type, Length, Reserved[2], X2ApicId, Flags, AcpiProcessorUid`.
* ACPICA `source/include/actbl2.h:1633-1641` (`ACPI_MADT_LOCAL_X2APIC`):
  `Header, Reserved, LocalApicId, LapicFlags, Uid`.
* Windows `_PROCLOCALX2APIC`: `APICID @0x4, Flags @0x8, ACPIProcessorID @0xc`.

What v53 changed: reader `Sse42HvMadtProcessorEntry()` reads `+4`/`+8`;
emitter `Sse42HvMadtExposeX2Apic()` writes `+4 = APIC ID` (type-0 `+3`),
`+8 = flags` (type-0 `+4`), `+12 = UID` (type-0 `+2`);
`Sse42HvMadtDisableUnvirtualized()` uses `+4`/`+8`.  Reader and emitter agree
with the spec.  **No revert was made.**

The KAT was not "bent": the `MADT_TYPE9_X2APIC_ID` record (introduced by v42,
commit `28cd411`, not v38) itself pinned the wrong layout at `b061390`, and
v42's reader was written to match it.  v53 corrected code and KAT together.
The KAT still separates the fields (`id 0x22` vs `uid 7`, plus a swapped
second record and a disabled record whose flags dword is 0 at `+8`), so a
reader that takes either wrong dword fails.  Follow-up commit `aa5dd8d` fixed
three stale log strings (`(+8)`, `flags@+12`, `UID at +4`) that still described
the pre-v53 layout, and added `docs/V54_MADT_TYPE9_SPEC.md` with the table and
cross-checks.

## 2. Merge

* `git merge --ff-only v53-audit`: `b061390` → `69852ee` (fast-forward).
* `tools/merge_audit.py --base b061390 --a v53-audit --b b061390`, run at
  `69852ee`: **AUDIT RESULT: clean** (both directions, every file either side
  touched).  Log: `tmp/v54_merge_audit.log`.
* Follow-up `aa5dd8d` (KAT labels + `docs/V54_MADT_TYPE9_SPEC.md`).
* `master` clean; a single worktree remains.

KAT: v52 = 161.  v53 adds exactly six KAT labels — `SLEEP_IO_FORMS`,
`S3_STUB_A20_ALL`, `STRING_IO_PREFIX_RESUME`, `STRING_IO_INDEX_STORE`,
`S3_WAKE_PDPT_BELOW_4G`, `XGETBV_CPL` — and the merged build reports
**167 passed, 0 failed**.  Registration audit (`tools/kat_registration.py`
logic): 167 definitions, 162 calls, 5 uncalled helpers with no result,
`REGISTRATION AUDIT: clean`.

## 3. Builds and containers

CLANGPDB RELEASE, rc=0, 0 compiler warnings each.

| profile | bytes | sha256 |
|---|---|---|
| diag (`0x7`) | 556,576 | `223DB61D13158F253E31B9D64D2B9F4CA6426F1608BA771ED5905BF9FBC5F774` |
| prod (`0x6`) | 554,880 | `030FFE6155A3DEC653DF710EBA78830B3C23F4F35614487547387E81EEB5F226` |
| lin (`0x6`) | 554,880 | `41E88F04278724A5A495EAECE39950026CFCC74F2687BC4FAC91D8CAEA9B3F22` |
| x2 (`0x6`) | 554,880 | `2CF943503AD2E95928F64C73A5BCFC3E38E9E47BF4B8C1887283DFC5EA99DFD6` |
| s3test (`0x7`) | 556,576 | `544CB84A08EC83D4EE9D8F7EF16B89CE24E93F1AE7D7EC8C0F589FF5FBB8239A` |

Containers were repacked with `tools/repack_container.py` from the
hash-verified v53 containers (all five matched the v53 report before use):

| container | bytes | sha256 |
|---|---|---|
| `lb_v54_kat.bin` | 35,254,832 | `88BF62172F870FF658901DB7E725D119EB95C3019E6779B530B088E281F1030E` |
| `lb_v54_lin.bin` | 35,253,136 | `EF0A9A04043F3267725CF05813381338FF93A6FF67928D820C5A0DEAF4B6556B` |
| `lb_v54_x2.bin` | 35,253,136 | `3FB145512E3DCBA8976F1B98E9812435DFBBC4E874E1E62C6D368A30B2180466` |
| `lb_v54_s3.bin` | 35,256,845 | `565510799DCB5CDE3922B2F8F90E990DB5BB781E8F98B6B0046ECF877E084E6F` |
| `lb_v54_win.bin` | 554,880 | `030FFE6155A3DEC653DF710EBA78830B3C23F4F35614487547387E81EEB5F226` (prod EFI copy) |

## 4. Linux rigs (pool `v54a`, 2 workers)

| tag | rig | wall | exit | result |
|---|---|---|---|---|
| `v54a_kat` | OVMF 2-CPU diag | 102.5 s | 0 | KAT 167/0; 2 CPUs; `/init`; 72,000 exits |
| `v54a_lin` | OVMF 2-CPU lin | 90.5 s | 0 | `/init`; `smp: Brought up 1 node, 2 CPUs` |
| `v54a_x2` | OVMF 2-CPU x2 | 93.2 s | 0 | `/init`; 2 CPUs |
| `v54a_clov` | Clover 2-CPU `/init` | 151.3 s | 0 | KAT 167/0; 2 CPUs; 132,000 exits |
| `v54a_s3c2` | Clover 2-CPU S3 | 157.8 s | 0 | KAT 167/0; `cpu1/online = [1`; `CPU1 is up`; `S3INIT: WAKE-OK (0x3)`; 132,000 exits |
| `v54a_s3c1` | Clover 1-CPU S3 | 155.7 s | 0 | KAT 167/0; `cpu1/online = <missing>`; `S3INIT: WAKE-OK (0x3)`; 164,000 exits |

All six: container `unchanged=True`, disk `unchanged=True`, 0 KAT failures,
0 VM-entry failures/triple faults/resets in the crash score.

## 5. Windows (pool `v54wb`, prod image, 2 vCPU, both media volatile)

| tag | media | wall | exit | result |
|---|---|---|---|---|
| `v54wb_shell` | `winpe_m2_pristine.img` `55FD134B…84AD` | 1500.1 s | 0 | budget; `disk_unchanged=True` (same hash before/after); container `lb_v54_win.bin` unchanged; COM2: 0 `MSR-UNKNOWN-GP`, 0 `Deliver NMI`, 0 `EXC#`, 0 `VM86: rejected`; crash verdict CLEAN; EBS reached (COM2 exit summary `total≈84,482`, byte-identical to the v53 shell arm's COM2) |
| `v54wb_kd` | `winpe_m2_kd.img` `DDC70CE8…5F13` | 1500 s | n/a (wrapper hung after the run; evidence complete) | KD cpuprobe at t=1438.6 s: **`KeNumberProcessors=2 Group0=2 KeMaximumProcessors=2`**, **`KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3`**, PRCB cpu0/cpu1 number 0/1 with clock interrupts 1,184,698 / 1,184,675; **but `KiBugCheckData code=0xEF p1=0xFFFFBA04E860B140 p2=0 p3=0xFFFFBA04E860B140 p4=0`** |

**Windows verdict: not fully clean, one unresolved item.**

* The shell arm is clean and its COM2 log is byte-identical (sha256
  `6D92B1AB…21DB8`) to the v53 shell arm, so the merged driver behaves
  exactly like v53 on WinPE.
* The KD probe reproduces the v53 kernel-authoritative CPU values
  (2 installed, online bitmap 0x3) **but reads `KiBugCheckData[0]=0xEF`, where
  v53 read 0.** The stop it sampled was the debugger break-in
  (`pc = nt!RtlpBreakWithStatusInstruction`, `STATUS_BREAKPOINT`); the same
  breakpoint is used by `KeBugCheckEx` when a debugger is attached, so the
  reading is consistent with a `0xEF` (CRITICAL_PROCESS_DIED) record written
  around the break-in. It was not reproduced: the no-debugger shell arm ran
  the full 1500 s with `resets=0` and no crash, and an early-attach probe
  (which avoids the break-in storm) read `KiBugCheckData=0` at t=336 s but
  froze the guest at 1 CPU before it could be sampled fully booted — so a
  clean fully-booted KD sample could not be produced this round.
* The KD arm's late break-in retried for 238 s (v53: 106 s); the probe read
  is well-formed (20 clean KD request/reply exchanges, reply length 96 for
  the 40-byte read), so this is a kernel-global reading, not a protocol
  desync. Root cause not established.
* **Shell prompt: not captured** (gap, same as v53). The last distinct VGA
  frame is at t=637 s and is fully black; no frame ever shows a prompt. The
  frame capture stops changing after the boot-manager splash. The previous
  round's visible-prompt frame (`symbols/kd/v52j_shell/last_frame.png`) is
  from an older driver. `NUMBER_OF_PROCESSORS=2` is therefore evidenced by the
  kernel value `KeNumberProcessors=2`, not by a shell echo.


## 6. Disk

See the round report; worktrees 0.18 GB -> 0.062 GB, EDK2 `Sse42Hv*` build
trees + private packages 1.21 GB -> 0.35 GB (0.86 GB removed), total ~0.98 GB
reclaimed.  `bochstest` (22.47 GB) and `symbols` (14.78 GB) were left intact:
every one of the 42 Clover images and all five WinPE images is referenced by a
config/script/evidence file, and `symbols` is protected evidence.
