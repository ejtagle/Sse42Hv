# V53 — Sse42HvDxe audit round (F-01..F-24)

> **Historical record.** This document records the state of the project as of revision V53 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Worktree: `work\Sse42HvDxe-v53`, branch `v53-audit`, based on master
`b061390` (clean). Private build package `edkenv\edk2\Sse42HvV53` (build script
`tools\build_v53.ps1`, untracked — same provenance pattern as previous rounds).

Audit source: `C:\Users\ejtagle\Downloads\hypervisor-audit.md` (2026-12-04,
F-01..F-24). **The audit is current, not stale**: its line numbers match
`b061390` for every finding re-checked here (for example F-09 cites
`S3Resume.c:398` and `:1146`, and those are exactly the two unsafe port-0x92
sequences in that tree). One premise supplied with the task — "F-09 is already
fixed" — is only true for the *park* stub; see §2.

**Verdict: every finding is fixed, refuted with the code that disproves it, or
named as deferred/accepted with a concrete reason. KAT ≥ 161.**

---

## 1. F-01 — accepted design constraint (confirmed, not touched)

The audit's statement is correct and matches the design comments in-tree: this
is a VT-x compatibility shim for a trusted single-tenant guest.  There is no
EPT on this CPU class (Penryn/Wolfdale), no VPID, no unrestricted guest and no
DMA remapping; guest-physical addresses are machine-physical addresses.  The
finding is therefore correctly labelled "Critical for security use" and is
**accepted**, not fixed.  Nothing in this round changes that property, and no
attempt was made to fake isolation (the identity map, the N9 U/S=1 policy and
the 36-bit physical limit are unchanged).

---

## 2. F-09 — NOT stale; the task's premise is half wrong

### What the audit actually says

F-09 says the **park stub handles port 0x92 safely** (it checks A20 and clears
bit 0) and that the **cold AP self-start and S3 wake stubs** still use
`inb; orb $0x02; outb`.  Its evidence is the park stub at `S3Resume.c:231`
(safe) and the other two at `:398` and `:1146`.  That is exactly what
`b061390` contains:

```
$ Select-String -Path S3Resume.c -Pattern 'inb  \$0x92' -Context 0,3
  S3Resume.c:231 : inb $0x92 / testb $0x02 / jnz / andb $0xFC / orb $0x02 / outb   <- v46 park fix
  S3Resume.c:398 : inb $0x92 / orb $0x02 / outb                                    <- unsafe
  S3Resume.c:1146: inb $0x92 / orb $0x02 / outb                                    <- unsafe
```

So: the v46 park-stub fix is real and the audit credits it; F-09 is **not** a
stale restatement of that fix — it is a correct finding about the two *other*
stubs (which run on the cold AP self-start path and on the S3 wake path).

### Fix

Both remaining sequences now use the same safe form as the park stub:

```
inb  $0x92, %al
testb $0x02, %al
jnz  <after>          # A20 already on (or write-only bit 0 reads 1): no write
andb $0xFC, %al       # clear FAST RESET (bit 0) and A20
orb  $0x02, %al       # enable A20
outb %al, $0x92
```

### Proof in the built image (not just source)

Extracted through the linker map + PE section table from
`Sse42HvDxe_v53_s3test.efi` (`tmp/v53_stub_proof.py`):

```
S3ParkStubTemplate    rva=0x00038308  E4 92 A8 02 75 06 24 FC 0C 02 E6 92
S3ApStartStubTemplate rva=0x00038498  E4 92 A8 02 75 06 24 FC 0C 02 E6 92
S3WakeStubTemplate    rva=0x000385f8  E4 92 A8 02 75 06 24 FC 0C 02 E6 92
prod image: unsafe contiguous `E4 92 0C 02 E6 92` occurrences = 0
```

(`75 06` is the `jnz` over the five-byte write.)

KAT: `S3_STUB_A20_ALL` scans all three templates and requires the 8-byte
`A8 02 / 24 FC / 0C 02 / E6 92` run after `E4 92`.

---

## 3. F-02 — S3 refusal fails open (High): verified chain, fixed fail-closed

### Verified fail-open links (all real at `b061390`)

1. **Scanner marked "done" on failure.** `Sse42HvAcpiScanAndPatch()` set
   `mSleepScanDone = TRUE` when the RSDP had no SDT pointer or the XSDT/RSDT
   was invalid (`AcpiSleep.c:813/820`), so the ReadyToBoot retry never ran.
   `mSleepScanDone` meant "attempted", not "trustworthy".
2. **Policy pass did nothing without tables.** `Sse42HvAcpiApplyS3Policy()`
   returned (warning only) when `mTableCount == 0`, leaving the firmware's
   `\_S3` advertisement in place (`AcpiSleep.c:987`).
3. **A missed ReadyToBoot left the policy unapplied.** Entry called only
   `S3WakeChainPrepare()`; the comment said the policy must also be applied at
   entry, but the call was missing (`DxeMain.c:3972..3988`; registration can
   also fail, `:4032`).
4. **PM1a port could stay unknown.** If the FADT was never parsed, the I/O
   bitmap trapped only the PCD default (0x604) and `LateUpdate` re-armed only
   if it ran (`Vmx.c:755`, `AcpiSleep.c:1249`).
5. **Classifier forwarded unknown SLP_EN writes** when `S3Found` was FALSE —
   indistinguishable from "the scan never saw the table that defines `_S3`"
   (`AcpiSleep.c:1130`).
6. The AML rename covers `Name(_S3)`/`Method(_S3)` and root-prefixed forms,
   but a definition in a table the scan could not reach (or a Method) cannot
   be renamed statically — that is why the policy must fail closed instead of
   assuming the rename worked.

### Fix

* A distinct **trust** state: `mSleepScanTrusted` is TRUE only when the walk
  read a **FADT**, its **DSDT** (flat or X_DSDT) validated, and a **PM1a_CNT
  port** was learned.  Published per-CPU as `Ctx->SleepTrusted` (and copy-sync
  manifested).
* RSDP-missing / bad-SDT now returns **without** setting `mSleepScanDone`, so
  the ReadyToBoot retry still runs.  A completed walk sets done.
* `Sse42HvAcpiApplyS3Policy()` with no recorded tables now marks the state
  **UNTRUSTED** and logs `DEBUG_ERROR` ("cannot remove or prove `_S3`
  absent"); a partial rename does the same.
* The classifier takes `Trusted`: after the learned-S3 and learned-S5 matches,
  `!Trusted || S3Armed || S3Found` → **REFUSE**.  S5 remains the only
  forwarded power-loss write.
* `DxeMain`: the entry path now applies the policy when there is no later
  chance (`mReadyToBootRan`, i.e. the Bochs ordering, or ReadyToBoot
  registration failed).  The ReadyToBoot callback, after LateUpdate + policy,
  fails closed when `!S3Armed && !Trusted`: pre-launch it sets
  `mRefuseGuestLaunch`; post-launch (nothing left to refuse) it writes POST
  0xE5 and halts instead of letting a bare-metal resume happen later.

Residual (documented): if the platform offers no FADT/DSDT at all and the
guest is already launched, the machine halts at ReadyToBoot.  That is the
required fail-closed behaviour; it does not occur on the OVMF/Clover rigs
(they log `trusted=1`).

KAT: `SLEEP_IO_FORMS` includes the untrusted-refusal and untrusted-S5 cases;
the ACPI scanner self-test is unchanged and now **refuses the launch** if it
fails (`DxeMain.c` F-18 part).

---

## 4. F-03 — PM1a sleep protection missed valid I/O forms (High): fixed

### Verified holes at `b061390`

* String I/O was handled **before** the classifier: `HandleStringIo()` wrote
  every `OUTS` element straight to hardware (`VmxExit.c:11396` vs `:11423`).
* The classifier tested `Port == Pm1aPort` only, so a byte write to
  `PM1a_CNT+1` (which carries `SLP_TYP` in bits 10:12 and `SLP_EN` in bit 13)
  was forwarded.
* The VM86 `IN`/`OUT` path forwarded ports through `Vm86PortWrite()` without
  ever calling the classifier, both for single accesses (`VmxExit.c:2925`) and
  for `REP` string accesses (`:1925`).
* Only the legacy PM1a block was modelled: no PM1b, no FADT x_PM1a/x_PM1b GAS
  addresses, and only the flat FADT DSDT pointer.
* 16-bit `out dx, ax` and 32-bit `out dx, eax` **were** already covered for
  the base port (the exit qualification decodes size 1/2/4 and the classifier
  used the low 16 bits), but there was no test that pinned it.

### Fix

* `Sse42HvAcpiNormalizeSleepWrite(Port, Size, Value, Pm1a, Pm1b, *Value16)`
  reconstructs the 16-bit PM1_CNT value for **any** access that overlaps a
  control register: byte at the base (low byte), byte at base+1 (high byte),
  16-bit and 32-bit at the base, and accesses starting at base+1.  The
  single-access path and both VM86 paths call it.
* `Pm1bCntPort` is learned (flat + GAS) and trapped (+1) exactly like PM1a.
  The FADT GAS addresses (x_PM1a_CNT @0xAC, x_PM1b_CNT @0xB8) are used when
  the flat field is 0; `X_DSDT` is used when the flat DSDT field is 0.
* String-form sleep writes (`REP OUTS` to a control register) are **refused**
  and the REP cancelled: no supported OS suspends with a string I/O, so
  refusing can only prevent a suspend, never cause a bare-metal resume.
* The S5 forward now replays the guest's original access (port/width/value)
  after VMXOFF instead of widening a byte write into a 16-bit one.
* KAT `SLEEP_IO_FORMS`: 16-bit base, 32-bit base, byte at base+1, 32-bit at
  base+1, PM1b, non-overlap, classifier agreement on all forms, untrusted
  refusal, untrusted S5 forward.

---

## 5. F-04 / F-05 — AP lifecycle

### F-04 (verified, fixed)

What was real at `b061390`:

* `VmxInitializeForCpu()` set `Ctx->VmxOn = TRUE` immediately after VMXON and
  every later failure returned **without VMXOFF** (allocation, VMCLEAR,
  VMPTRLD, host/guest/control setup).
* `ApVmxEntry()` turned a VMLAUNCH failure into `ApStateInitOk`; the BSP sweep
  then called `VmxTeardownCpu(i, FALSE)`, which freed the pointers but could
  not VMXOFF the AP (per-CPU instruction) and left the AP marked `Present` and
  in the APIC map.
* `SavedCr4` was captured **after** `VmxEnableCr4()`, so it contained VMXE;
  teardown that claims to clear VMXE restored it (F-22).

Fix:

* `VmxInitializeForCpu()` captures CR0/CR4/RFLAGS **before** changing them and
  every partial failure calls `VmxInitializeFailure()`: VMXOFF if on, restore
  CR4/CR0/RFLAGS, clear `VmxOn`.
* `ApVmxEntry()` tears down **on the AP itself** on both failure paths:
  `VmxTeardownCpu(CpuIndex, TRUE)` after a VMLAUNCH failure (VMXOFF + restore
  + release) and `VmxTeardownCpu(CpuIndex, FALSE)` after an init failure
  (already VMXOFF'd; just release bookkeeping).
* `VmxTeardownCpu(i, FALSE)` now **refuses** to free a slot whose `VmxOn` is
  still TRUE (it cannot VMXOFF another CPU) and returns `EFI_DEVICE_ERROR`.
  The sweep marks that CPU absent, sets `mApRootStuck`, and
  `Sse42HvRefuseOrFailStop()` halts the machine (POST 0xE3) instead of
  returning to firmware with a CPU in VMX root and freeing the arena.
* The VMLAUNCH-failure AP is now `ApStateFailed` (not `InitOk`), so the sweep
  clears `Present` and the APIC map exactly like any other failed AP.

### F-05 (verified, fixed by pinning the late MADT)

Real: the entry self-start list comes from the MADT; if the MADT is not
published yet the list is empty, and a ReadyToBoot callback that later finds
an extra CPU could only record `mRefuseGuestLaunch` **after** the BSP launch.

Fix: when the callback runs post-launch (`gVmxContext[0].VmxOn`), it calls the
new `Sse42HvMadtDisableUnvirtualized()`, which clears the Enabled flag (bit 0
of the flags dword) of every type-0/type-9 processor entry whose APIC ID is
not in the virtualized map and repairs the table checksum.  The OS then never
sends that CPU an INIT-SIPI.  If fewer entries could be disabled than are
missing, the machine fails closed (POST 0xE6 + halt).  Pre-launch the existing
clean refusal is unchanged.

**Extra finding found while implementing F-05/F-16 (fixed):** the MADT type-9
layout was wrong.  ACPI 6.x Table 5.29 (and ACPICA `ACPI_MADT_LOCAL_X2APIC`)
is `+2 reserved, +4 x2APIC ID, +8 flags, +12 ACPI Processor UID`; the tree had
UID and ID swapped (ID @+8, flags @+12) in both the reader and the emitter.
That only works while firmware's Processor UID happens to equal its APIC ID
(OVMF), and targets the wrong CPU otherwise.  Reader, emitter and
`MADT_TYPE9_X2APIC_ID` KAT now use the architectural layout.

---

## 6. F-06 / F-07 / F-08 — S3 details

### F-06 (verified, fixed)

`S3BuildParkVmcs()` `break`s on a host/control/guest setup error and returns
without reloading the BSP VMCS; on VMPTRLD/VMCLEAR errors it returned
immediately.  The BSP VMCS was reloaded only on the success path, and
`S3ResumeArm()`'s failure is non-fatal, so the entry path could VMLAUNCH on
the AP's half-configured park VMCS.

Fix: one `RestoreBspVmcs` cleanup path on every error after a park VMPTRLD:
VMCLEAR the park VMCS if loaded, then VMPTRLD the BSP VMCS; the error is
returned and S3 stays disarmed.  (If the BSP VMCS cannot be reloaded the log
says so explicitly.)

### F-07 (verified, fixed fail-closed)

`S3ReArmApsForOs()`'s return value was discarded by both callers, and
`S3MarkRearmFailure()` deliberately kept resuming "bare" with a marker.
Resuming the OS with no hypervisor (or with an AP outside VMX, which the OS's
INIT-SIPI then starts natively) is exactly the silent split-brain state the S3
work exists to prevent.

Fix: both callers require `Parked == NumCpus - 1`; a shortfall writes the
`S3-REARM-FAIL` marker and halts.  `S3MarkRearmFailure()` itself now halts
(marker first, so a post-reset dump still names the failing step).  The
`S3-REARM-FAIL` marker layout is unchanged (step 6 = AP shortfall).

### F-08 (verified, fixed)

`S3WakeBuildGuestPageTables()` used `AllocateAnyPages` for the legacy-PAE
PDPT + 4 page directories.  The wake guest runs with `CR4.PAE=1, EFER.LME=0`,
i.e. legacy PAE, where CR3 is a 32-bit physical address (bits 31:5; bits 4:0
reserved, bits 63:32 must be zero).  A PDPT above 4 GiB makes VM entry fail
during the wake.

Fix: `AllocateMaxAddress` under `0xFFFFFFFF` (whole 5-page block below 4 GiB),
an explicit `S3WakePdptUsable()` predicate (32-byte aligned, block below
4 GiB), and a loud refusal (falls back to the shared identity PDPT) if the
allocation is not usable.  KAT `S3_WAKE_PDPT_BELOW_4G`.

---

## 7. Mediums

| id | verdict | action |
|---|---|---|
| F-10 | **verified, fixed** | `SipiSetupVm86Guest()` now seeds the architectural SIPI reset state: CS = vector<<8/base vector<<12, and DS/ES/SS = 0/base 0/limit 0xFFFF.  The old code copied CS into SS/DS/ES.  Trampolines that reload their own segments are unaffected (the rig AP bring-up is the test). |
| F-11 | **verified, fixed** | `HandleStringIo()` masks RSI/RDI to the in-force address size before the memory access, applies the architectural segment base (DS for OUTS, ES for INS, FS/GS override in long mode; DS/ES base 0 in long mode), and writes the stepped index back correctly (`StringIoStoreIndex`: 16-bit preserves the upper 48 bits, 32-bit zero-extends).  KAT `STRING_IO_INDEX_STORE`. |
| F-12 | **verified, fixed** | The VM86 prefix scan advances a local RIP, so the chunk-limit continuation wrote the post-prefix opcode address and re-executed without `66/67/F2/F3/segment` prefixes.  `HandleVm86Privileged` now keeps `InsnRip`/`PrefixLen`; `Vm86StringIoResumeRip()` resumes at the instruction start while a REP continues and retires at start+prefixes+1.  KAT `STRING_IO_PREFIX_RESUME`. |
| F-13 | **verified, fixed** | `XsaveXgetbv()` had no CPL check (XSETBV did).  `XsaveXgetbvAllowed()` now enforces CPL 0 + ECX 0, mirroring `XsaveXsetbvCore`.  KAT `XGETBV_CPL`. |
| F-14 | **verified, accepted** | Shipped policy is `PcdSse42HvVm86GpHalt=FALSE` / `HaltOnUnhandledExit=FALSE` (skip-and-resume).  This is the documented compatibility trade-off: injecting a real-mode `#GP` through the VM86 IVT is not viable in this design, and the audit itself calls the VM86 behaviour an explicit trade-off.  No change. |
| F-15 | **verified, fixed** | x2APIC WRMSR to TPR (0x808) forwarded to the real LAPIC but the exit path's CR8 snapshot was not updated, and the pre-resume restore wrote the old TPR back.  `VmxUpdateGuestCr8Shadow()` (CR8 = TPR[7:4]) is called after a successful forward. |
| F-16 | **verified, fixed** | In the x2APIC profile a failed/unverified MADT rewrite is now a launch refusal at entry (any error except the expected entry-time `EFI_NOT_FOUND`) and a fail-closed halt in a post-launch ReadyToBoot.  The extra type-9 layout fix above also keeps CPUID/APIC_BASE and the rewritten table consistent. |
| F-17 | **verified, accepted** | MCE/MCA are passed through in CPUID while MCG_CAP=0 / MCG_STATUS shadowed and the machine-check handler resets/halts; the model cannot deliver WHEA records.  This is a fault-reporting limitation of a CPU without MCA virtualization, not a boot-path defect.  Named, not fixed. |
| F-18 | **verified, documented** | The `_S3` byte-scan caps (128 root entries, 32 DSDT/SSDT tables, legacy FADT fields) are now named in `AcpiSleep.c` and are paired with the F-02 trust state: a scan that cannot see the tables can no longer be mistaken for "no `_S3`".  The scanner self-test now refuses the launch on failure, like the CPUID/emulator/crypto KATs. |
| F-19 | **verified, test-only, deferred** | `SelfTest.c`/`SelfTest.inf` are not in the main DSC.  The parser/lifetime defects are real but only affect the out-of-tree test loader; fixing them is unrelated to the shipped driver and was not attempted this round.  Named. |
| F-20 | **verified, fixed** | The v42 wrap fix masked the *real* record's offset but the WRAP marker was still a fixed 16-byte header at `DataSize - Pad` with `Pad` 4/8/12, writing past the data area.  The producer now wraps when fewer than `sizeof(SSE42HV_DEBUG_RECORD)` bytes remain, so `Pad >= 16` by construction (offset invariant: 0 or <= DataSize-16); `MaxRecord` is clamped to `DataSize-16`.  The ring self-test adds the short-pad scenario (264-byte record that used to end at `DataSize-8`) and checks the canary. |
| F-21 | **verified, fixed** | `Sse42HvDxe.BochsSmoke.dsc` selected `BaseSerialPortLibNull` while `DxeMain` calls the `Sse42HvDebugRing*` API, which only `Sse42HvDebugRing.c` (inside `Sse42HvSerialLib`) provides.  The smoke DSC now uses the same serial library and pins its PCDs; the smoke build compiles with 0 warnings. |
| F-22 | **verified, fixed** | Covered by F-04: CR0/CR4/RFLAGS are captured before `VmxEnableCr4`, `VmxInitializeFailure()` restores them on every partial failure, and `VmxTeardownCpu` (BSP/AP-self) restores the pre-driver value (VMXE clear). |
| F-23 | **verified, fixed** | `X86SetGpr8()` used the low-byte mask (`...FF00`) for AH/CH/DH/BH and OR-ed into bits 15:8 without clearing the old high byte.  It now clears only bits 15:8 (`...00FF`).  Dormant (no call sites) but corrected. |
| F-24 | **partly fixed, rest accepted** | `DroppedBytes` now adds the dropped payload length (CAS loop) instead of one per message.  The COM2 default is deliberate (the board is wired for COM2; changing it would lose the log entirely on the rigs) and documented.  The missing test classes named by the audit now exist: `SLEEP_IO_FORMS`, `S3_STUB_A20_ALL`, `STRING_IO_PREFIX_RESUME`, `STRING_IO_INDEX_STORE`, `S3_WAKE_PDPT_BELOW_4G`, `XGETBV_CPL`, plus the ring short-pad scenario. |

---

## 8. Builds

| profile | bytes | sha256 |
|---|---|---|
| diag (`0x7`) | 556,544 | `760A4746C40F5EAD128F7EC5728FA407C4CA367B18F4BCCB87B71034D607379A` |
| prod (`0x6`) | 554,880 | `E999370DC3B42F77A8867F20ED5E66627448CB544B41E0C0DD140F056C186201` |
| lin (`0x6`) | 554,880 | `87FA2BEF5537DD013FC598C40396C875EDD03FC04DF272575887BCD8FF4C94B6` |
| x2 (`0x6`) | 554,880 | `44F2E768E24C04B605D6800FA0D0C90F24B356454A0C3AD6330D1270BFC61582` |
| s3test (`0x7`) | 556,544 | `906DB6965C74D321734DDD5984C3902B10911C21608CE0E13AAA5CA0006EAC7B` |
| BochsSmoke DSC | 546,592 | `346AD73AB0FE425734BB10772EEB762C86D8D5A2B96D21CC00935E940F5302F3` |

All six: CLANGPDB RELEASE, build rc=0.  The five main profiles report 0 compiler
warnings.  The smoke DSC build has no compiler warning either; its only log
warning is the pre-existing `lld-link: ignoring unknown argument '-Wl,...'`
from the DSC's DLINK_FLAGS (present in every profile's link line).

Containers were repacked from the **hash-verified** v52 containers (all four
matched the v52 report before use) with the new EFI:

| container | bytes | sha256 |
|---|---|---|
| `lb_v53_kat.bin` | 35,254,544 | `3B97B1694B0B5C06A7EF5377A436AC50AA288B4BAEA8A852EFA69071708F9208` |
| `lb_v53_lin.bin` | 35,252,848 | `4461418FD28012B86993E1F65B197664CB6604A95A9F347E7130A57B4379ADD1` |
| `lb_v53_x2.bin` | 35,252,848 | `938AC8E7EECB0F667DE976B505CC9C6E9CB6DB9AAC9FAC2BAE61904654C529A8` |
| `lb_v53_s3.bin` | 35,256,557 | `2E3E86741E1A6721A34F2F27E60ABA76C6D420AF5CA5B847505CCA347C1F415A` |
| `lb_v53_win.bin` | 554,880 | prod EFI copy, `E999370D…6201` |

Every run recorded `container_unchanged=True` and `disk_unchanged=True`.

---

## 9. Evidence (rigs, KAT, Windows)

### Linux rigs (pool `v53g`, MaxWorkers 2; plus the isolated S3 probe `v53f`)

| tag | rig | result |
|---|---|---|
| `v53g_kat` | OVMF 2-CPU diag | **KAT 167/0**; 2 CPUs; `/init`; 72,000 exits; exit 0; 99.9 s |
| `v53g_lin` | OVMF 2-CPU lin | `/init`; 2 CPUs (`CPU topo: Allowing 2 present CPUs`, `nr_cpu_ids:2`); exit 0; 88.4 s |
| `v53g_x2` | OVMF 2-CPU x2 | `/init`; 2 CPUs; exit 0; 89.5 s |
| `v53g_clov` | Clover 2-CPU `/init` | KAT 167/0; `/init`; 132,000 exits; exit 0; 140.0 s |
| `v53g_s3c2` | Clover 2-CPU S3 | KAT 167/0; `S3 entry: 1/1 AP(s) parked`; `/sys/.../cpu1/online = [1`; `CPU1 is up`; `S3INIT: WAKE-OK (suspend returned 0x3)`; 134,000 exits; exit 0; 144.6 s |
| `v53g_s3c1` | Clover 1-CPU S3 | KAT 167/0; `cpu1/online = <missing>`; `S3INIT: WAKE-OK (0x3)`; 164,000 exits; exit 0; 145.5 s |
| `v53f_s3c2probe` | Clover 2-CPU S3 (isolated re-run) | KAT 167/0; `cpu1/online = [1`; `CPU1 is up`; `WAKE-OK (0x3)`; 134,000 exits; 134.1 s |

All: 0 VM-entry failures, 0 triple faults, 0 kernel panics, 0 resets,
`run_init=1`; containers and media unchanged.  The new KATs that ran in the
diag/S3 builds: `SLEEP_IO_FORMS`, `S3_STUB_A20_ALL`, `STRING_IO_PREFIX_RESUME`,
`STRING_IO_INDEX_STORE`, `S3_WAKE_PDPT_BELOW_4G`, `XGETBV_CPL` (161 → 167).

Trust evidence from the KAT rig: `ACPI sleep-state scan: 2 DSDT/SSDT
table(s), _S3 found=1, PM1a_CNT port=0xB004 PM1b_CNT port=0x0 trusted=1` and the
ReadyToBoot pass logs the disarmed contract with no fail-closed trigger.

### Windows (shipping prod image `E999370D…6201`, 2 vCPU, both media volatile)

| tag | media | result |
|---|---|---|
| `v53w_kd` | `winpe_m2_kd.img` `DDC70CE8…5F13` | KD cpuprobe at t=1306.4 s: **`KeNumberProcessors=2 Group0=2 KeMaximumProcessors=2`**, **`KeActiveProcessors (KAFFINITY_EX) Count=1 Size=32 bitmap0=0x3`**, `KiBugCheckData code=0x0` (read twice), cpu0/cpu1 PRCBs number 0/1 `idleHalt=1` with clock interrupts advancing on both, `VERDICT: installed=2 online_bitmap0=0x3`; `kd_ack` status `finished`, 28 packets / 14 acks / 1 continue.  Media hash before = after = `DDC70CE8…5F13`, container unchanged.  The wrapper ended with the known `ConvertTo-Json` `OutOfMemoryException` (exit 1) after writing all evidence — same wrapper defect as v52 (the probe output is complete). |
| `v53w_shell` | `winpe_m2_pristine.img` `55FD134B…84AD` | exit 0, wall 1500.6 s (budget), `crash_verdict=CLEAN`, media hash before = after = `55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD`, container unchanged; COM2 `0 MSR-UNKNOWN-GP`, `0 Deliver NMI`, `0 EXC#`, `0 VM86: rejected`; its COM2 exit summary (`why=ebs total=84,482`) matches the v52j Windows shell arm to within 88 exits.  The console frame capture blanked after ~530 s (no key input in that arm), so the visible-prompt frame is supplied by the key-fed arm below. |

`v53w_shell3` (same media, 900 s, key file raced in before Bochs opened it,
containing `wpeinit` + `echo NUMBER_OF_PROCESSORS=%NUMBER_OF_PROCESSORS%`) —
same result: exit 0, `crash_verdict=CLEAN`, media/container unchanged, COM2
`0 MSR-UNKNOWN-GP / 0 Deliver NMI / 0 EXC#`, EBS summary `total=84,417`;
frame capture again stops at the boot-manager splash (last changed frame 415 s
before the end), so the prompt was still not visible.  The pre-open race works
(the 59-byte file is written before `BX_KEYINJECT` is opened) but bytes typed
during firmware boot are consumed before the WinPE console reads the keyboard.

**Shell evidence, stated honestly:** the v53 shell arms prove OS handoff and a
clean, non-crashing boot of the same WinPE image (EBS reached, exit profile and
COM2 error counts identical to the KD arm), but they do **not** capture the
visible `X:\Windows\System32>` prompt this round.  The strong Windows evidence
is kernel-authoritative: `KeNumberProcessors=2`, `KeActiveProcessors bitmap0=0x3`,
`KiBugCheckData=0` from `v53w_kd`.  The visible-prompt frame from the previous
round (same image, prior driver) is `symbols/kd/v52j_shell/last_frame.png`.


### F-09 byte proof (final image)

From `Sse42HvDxe_v53_s3test.efi` (`906DB696…C7B`) through the linker map:

```
S3ParkStubTemplate    rva=0x000383f0  E4 92 A8 02 75 06 24 FC 0C 02 E6 92
S3ApStartStubTemplate rva=0x00038580  E4 92 A8 02 75 06 24 FC 0C 02 E6 92
S3WakeStubTemplate    rva=0x000386e0  E4 92 A8 02 75 06 24 FC 0C 02 E6 92
prod image: unsafe contiguous `E4 92 0C 02 E6 92` occurrences = 0
```

### Bisect note (why the final build is the one that ran)

Two intermediate candidates were rejected by the rigs and are named here so the
evidence trail is complete:

1. An F-15 edit that made the x2APIC forward conditional **dropped every
   non-TPR x2APIC MSR write** (EOI/SVR/LVT/timer); the x2 rig stopped booting
   (`BdsDxe: No bootable option`, firmware timer never fired).  Fixed by
   forwarding unconditionally and only *additionally* updating the CR8 shadow.
2. Applying the S3 policy at driver entry **before** `S3ResumeArm` renamed
   `_S3` out of a legitimately armed build; both S3 rigs then ran to budget with
   no suspend.  The entry-time policy now runs **after** `S3ResumeFinish`, when
   `S3Armed` is final (the ReadyToBoot callback remains the ordinary path).

Both regressions were caught by the rigs, not by the KATs.


---

## 10. What is knowingly not done

* F-01 isolation (accepted constraint).
* F-14 skip-and-resume policy (accepted trade-off).
* F-17 full machine-check reporting (accepted limitation).
* F-19 SelfTest loader hardening (test-only, out of the shipped path).
* F-18's AML byte-scan itself is not a full namespace parser; the caps and the
  trust coupling are the mitigation.
* Real-hardware S3 remains explicitly unvalidated (the S3 rigs are Bochs).
