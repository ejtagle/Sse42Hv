# VM86 HLT fix + entry-time-launch experiment (2026-12-06)

Question from the lead: can the whole EBS deferral be removed by emulating the
HLT effects - i.e. **never park a VM86 HLT that nothing can ever wake** - so the
entry-time launch (the historically proven arming model, no half-armed edge)
works again on DUET+CSM?

**Answer: the HLT fix is correct and does what it says, but entry-time launch
still does not complete bootmgfw.**  After the HLT is retired as a no-op,
SeaBIOS's INT 13h handler performs its **own protected-mode switch**
(`LIDT`/`LGDT`/`mov cr0`), which the VM86 thunk model necessarily interprets as
the thunk returning: it restores the UEFI long-mode snapshot while the BIOS
expects its own 32-bit protected mode, and Bochs panics on the mismatched
context.  Supporting that nested transition is the "much larger" option from
the original analysis; it is not done here.

**Decision:** keep the EBS-deferred launch as the shipped path
(`PcdSse42HvLaunchAtEntry = FALSE`), keep entry-time behind that PCD as an
experiment, and keep the HLT fix (it is a real correctness fix, KAT-pinned, and
required for any future post-VMLAUNCH thunk work).  The six rigs stay green and
the final image still loads bootmgfw.

---

## 1. The HLT fix (kept)

`VmxExit.c`, VM86 `#GP` handler, `B0 == 0xF4`:

| RFLAGS at the HLT | action | why |
|---|---|---|
| not a firmware thunk (`GuestVm86Mode=0`; SIPI VM86 guest) | unchanged | SIPI path semantics untouched |
| **IF=0 and VIF=0** | **retire as a no-op** (advance RIP, continue) | no maskable interrupt can ever be delivered; VM86 emulation has no SMI/NMI injection; parking here is the measured DUET+CSM hang (`rip=0x7D6A`, `rflags=0x30046`) |
| IF=1, or VIF=1 (VME), or both | park as before (`GUEST_ACTIVITY_HLT`) | a real idle HLT; an interrupt can wake it, so an OS/firmware idle loop keeps costing zero CPU |

The architectural test is `RFLAGS.IF | RFLAGS.VIF`, matching
`GuestCanAcceptInterruptEx` (with CR4.VME, an `sti` in the thunk sets VIF and
leaves IF=0; testing IF alone would misclassify it).

Bounded diagnostics, never park:

* first 8 no-ops are logged individually, then every 100,000;
* at 1,000,000 consecutive no-ops a one-shot `POST 0xEA` ("HLT storm") is
  emitted with a DEBUG_ERROR, and the loop continues (a stuck device stays
  visible without hanging the boot);
* the per-CPU streak is reset on a park, on VM86 enter/leave, and by context
  zeroing.

New boot KAT `VmxVm86HltPolicySelfTest` (12 pure cases, no VMCS needed),
called from `DxeMain` next to the descriptor-table KAT; failure refuses the
launch.  Measured on every rig/boot:

```
[Sse42Hv] KAT VM86 HLT policy: PASS (12/12: IF=0/VIF=0 retires, IF=1 or VIF=1 parks, skip report 1..8/100k/1M)
```

The emulator KAT count is unchanged at **171/0**.

## 2. Entry-time launch experiment (not viable on this firmware)

Built with `PcdSse42HvLaunchAtEntry=TRUE` (driver
`Sse42HvDxe_hw_entry.efi`, sha256 `0990B851…D3DF`) and the final HLT fix.

**Measured (hw profile, `entryhlt1`, 1000 s budget):** Bochs dies at 162.9 s
with host exit `0xC0000005` (access violation), right after the launcher starts
`bootmgfw.efi`; COM1 has the driver's entry launch ("launching guest",
"launch OK", "handing off") and the DxeCore `Loading driver … bootmgfw.efi`,
but never bootmgfw's own `Loading files…`.

**Diagnostic profile (`entrydiag1`, SerialLog on), 55.6 s, same crash.**  The
trace proves both halves:

```
[Sse42Hv] thunk: CR0.PE=0 -> VM86 entry (rip=0xCE …)
[Sse42Hv] VM86: LIDT virtualised at rip=0xF7 -> base=0x0 limit=0x3FF
[Sse42Hv] VM86: HLT with IF=0/VIF=0 at rip=0x7D6A -> no-op (1 consecutive, cpu0, rflags=0x30006) …
[Sse42Hv] VM86: LIDT virtualised at rip=0xCF85 -> base=0xF61BE limit=0x0
[Sse42Hv] VM86: LGDT virtualised at rip=0xCF8B -> base=0xF6180 limit=0x37
[Sse42Hv] thunk: left VM86, long-mode state restored (cr0.real=0x80010031 shadow=0x10031 requested=0x10031 …)
[Sse42Hv] CPU0: VM86 interrupt arming OFF …
```

Then Bochs:

```
MOV_RdCR0: CPL!=0 not in real mode
MOV_CR0Rd: CPL!=0 not in real mode
VMWRITE: not supported field 0x00002806
>>PANIC<< prefetch: getHostMemAddr vetoed direct read, pAddr=0x000aafa1
```

Reading: the HLT fix worked (the no-op line, then progress).  The next thing
SeaBIOS's INT 13h handler does is a **protected-mode switch of its own**
(`LIDT`, `LGDT`, `mov cr0` with PE=1).  `VmxLeaveVm86RealMode` cannot tell that
from the thunk's return, so it restores the UEFI long-mode CS/CR3/EFER while
the BIOS's 32-bit code continues at its own low-memory address; the result is a
context Bochs cannot execute (panic at `pAddr=0xAAFA1`).  This is exactly the
nested-protected-mode excursion the EBS deferral was invented to avoid.

Could this be supported?  Only by teaching the VM86 thunk model to run a
nested protected-mode phase: apply the BIOS's shadow GDT/IDT instead of
skipping them, keep its CR3/paging, re-enter VM86 when it clears PE, and
recognise the real thunk epilogue separately.  That is a large, risky change
and not attempted; the EBS deferral already avoids it.

## 3. EBS + HLT fix (shipped path) - still works

Final driver `Sse42HvDxe_hw_hw.efi` sha256 `F0C59473…FC88`, PCD FALSE, with
the HLT fix.  Image `out\Sse42Hv_DUET_csm_final.img` sha256 `C144E6AB…6F02`,
639,959,040 bytes (byte-identical to the probed `ebsref1` image).

DUET+CSM probe `ebsref1` (1000 s budget): COM1 ends with

```
Sse42Hv: firmware runs natively - VMLAUNCH deferred to ExitBootServices
…
Loading driver at 0x00010000000 EntryPoint=0x00010034B00 bootmgfw.efi
…
Loading files...
```

i.e. **bootmgfw is loaded and Windows Boot Manager runs** - the same result as
the previous EBS image.  It does not reach winload's ExitBootServices within
the Bochs budget (the BIOS-USB WIM load is very slow), so the deferred
VMLAUNCH itself is captured on the rigs, not on the CSM probe.

## 4. Six rigs with the final driver (EBS + HLT fix)

`bochstest\par\specs\fin_rigs6.json`, pool `pool_20261206_030123`, 3 workers,
wall 208.1 s:

| rig | mode | exit | stop | KAT | S3 WAKE-OK | EBS done / retry | HLT KAT |
|---|---|---|---|---|---|---|---|
| `fin_kat` | OVMF diag 2 CPU | 0 | Run /init | 171/0 | - | done / none | PASS |
| `fin_lin` | OVMF lin | 0 | Run /init | (INFO off) | - | done / none | (INFO off) |
| `fin_x2` | OVMF x2APIC | 0 | Run /init | (INFO off) | - | done / none | (INFO off) |
| `fin_clov` | Clover 2 CPU | 0 | Run /init | 171/0 | - | done / none | PASS |
| `fin_s3c2` | Clover 2 CPU S3 | 0 | WAKE-OK | 171/0 | 1/1 | done / none | PASS |
| `fin_s3c1` | Clover 1 CPU S3 | 0 | WAKE-OK | 171/0 | 1/1 | done / none | PASS |

* KAT: 171/0 plus the new standalone `KAT VM86 HLT policy: PASS (12/12)`.
* EBS: `[SELFTEST] ExitBootServices done` on the first call, **no retry** on
  any arm; the boot-services/memory-map-key audit holds for the final binary.
* Launch: `gBS->ExitBootServices hooked` + `launching BSP guest (VMLAUNCH,
  deferred)` + `VmxHost: ExitBootServices seen` in the diag/Clover logs.
* S3: both rigs reach `S3INIT: WAKE-OK` with the armed path; no regression
  from the HLT change.

## 5. Decision

* **Ship EBS-deferred launch** (`PcdSse42HvLaunchAtEntry=FALSE`, default).
  It is the only design that completes bootmgfw on this DUET+CSM firmware, it
  is allocation-free and memory-map-key neutral, and the no-EBS half-armed
  edge is the known, documented residual risk (unchanged).
* **Keep entry-time behind the PCD** (`TRUE`) as an experiment for firmware
  whose thunks are VM86-clean; it is not the default and does not work on the
  target SeaBIOS path (nested protected-mode switch).
* **Keep the HLT fix** regardless: it is architecturally right (never park an
  unwakeable HLT), it is KAT-pinned, and it removes the exact 16-bit hang from
  the record; it is simply not sufficient to make the entry launch work.
