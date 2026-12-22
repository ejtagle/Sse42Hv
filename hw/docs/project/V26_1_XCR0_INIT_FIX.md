# V26-1: XCR0 must survive INIT - architectural fix, with the 0xD1 acceptance result

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Status: fix committed (`8798c5d` on branch `xcr0-init`, worktree
`work/Sse42HvDxe-xcr0`); all three rigs green (KAT 105/0).

**Acceptance outcome: the intermittent `0xD1` is NOT caused by V26-1.**  A
combined run of this build under `d1-instrument`'s instrumented KD client
reproduced the identical bugcheck (`p4 = CI.dll+0x68DC`
`SymCryptSha256AppendBlocks`, the same impossible `p2 = 0xFF`) 705.6 s into the
run, while the same boot's COM2 log shows this build active and all four new
XSAVE KATs passing (`KAT 105 passed, 0 failed`).  The fix removes a real
architectural defect (silent XMM-state loss on an AP after INIT), but it is not
the root cause of the `0xD1`.  Details in "Windows acceptance" below.

Master `work/Sse42HvDxe` was not touched (clean at `b00d079`).

## The defect

`HandleInit` (VmxExit.c) called `XsaveResetCpu (CpuIndex)` on every INIT exit,
which set the guest's virtual XCR0 shadow back to `XCR0_X87` (0x1).

That is architecturally wrong.  INIT does not reset XCR0 or IA32_XSS - only a
power-on RESET does (the SDM's INIT description lists the internal state it
resets and XCR0 is not part of it; Bochs `init.cc` resets XCR0 only on RESET).

The code demoted a guest that had established `XCR0 = 0x3` behind its back: the
next `XSAVE` computed `RFBM = XCR0 & EDX:EAX = 0x3 & 0x1 = 1`, wrote
`XSTATE_BV[1] = 0`, and never saved or restored the XMM state on that AP.  The
resulting cross-thread SSE corruption faults in whichever driver next uses XMM
registers.  The observed intermittent `0xD1`s moved between `WimFsf.sys` (heavy
hashing/memmove) and `CI.dll!SymCryptSha1AppendBlocks`, both XMM-heavy, and the
bugcheck record arrived internally inconsistent, which is what state corruption
looks like.

History worth remembering: the line came from a previous audit's claim that
"after an INIT/S3 XCR0 should be architecturally XCR0_X87 (1)".  The related
claim (that `0x1` as the *default* was impossible) was refuted at the time, but
this part was implemented.  A wrong audit claim became shipped code.

## The fix

Deleted the single `XsaveResetCpu (CpuIndex);` call at the top of `HandleInit`
and replaced its justification comment with the architecture and the V26-1
history (VmxExit.c).  Corrected `XsaveResetCpu`'s comment in Xsave.c: XCR0 is
reset by a power-on RESET only, the S3 resume paths are the one place the
driver must mirror it, and the function MUST NOT be called from the INIT exit
handler.

The two `S3Resume.c` call sites are untouched (an S3 resume genuinely is a
hardware reset).  `git diff b00d079..8798c5d -- S3Resume.c` is empty.

Remaining `XsaveResetCpu` call sites at HEAD:

| site | why |
| --- | --- |
| `S3Resume.c:2225`, `S3Resume.c:2227` | S3 re-arm entry 1 (BSP + each AP) |
| `S3Resume.c:2887`, `S3Resume.c:2889` | S3 re-arm entry 2 (BSP + each AP) |
| `EmulatorKAT.c:1510` | `XSAVE_XCR0_CONTRACT`: pins the RESET value 0x1 |

## Claims adjudicated in the same pass

Each was checked against the architecture (the SDM text for the instruction /
leaf), not assumed.

| claim | verdict | action |
| --- | --- | --- |
| V26-1: `HandleInit` demotes XCR0 | **verified bug** | fixed |
| CPUID.0DH sub-leaves 2/3 are all zero | **refuted** | comment + KAT only |
| XRSTOR header hardening incomplete | already present (v29, `901e962`); two genuine gaps found | fixed the two gaps |
| MXCSR validated "under too narrow a condition" | **verified bug** | fixed |
| XGETBV(ECX=1) returns 0 instead of #GP | **verified bug (latent)** | fixed |
| XSETBV missing the CPL!=0 #GP | **verified bug (latent)** | fixed |
| ApHltWatch parking can strand an ACKed interrupt | **latent, unreachable on this CPU class** | reported, no change |
| ApFreshLaunch zero-exit window can swallow a re-INIT | **latent, not safely fixable** | reported, no change |

### CPUID.0DH sub-leaves 2/3 - refuted

Our advertised XCR0 mask is `0x3` (x87 + SSE).  A CPUID.0DH component sub-leaf
describes state component *i*, and a sub-leaf for a component whose bit is clear
in sub-leaf 0's EDX:EAX reports zeros.  Components 2 (AVX/YMM) and 3
(MPX/BNDREGS) are not supported, so `0DH.2 = 0DH.3 = 0` is exactly what real
silicon reports for this XCR0 - whether or not Windows reads those sub-leaves.

The audit's proposed values `0DH.2 = {512, 0}` and `0DH.3 = {256, 160}` shift
the component numbering by one.  256 bytes at offset 160 is component 1 (SSE),
which lives inside the legacy FXSAVE region and is not enumerated by a sub-leaf
at all (sub-leaf 1 is the XSAVE-features leaf); `0DH.3` would describe MPX
BNDREGS, which this CPU does not have.  "Fixing" this would advertise AVX- and
MPX-sized components while AVX stays hidden in CPUID.7 and XSETBV of XCR0[2]
keeps #GP-ing - strictly worse than the zeros.

`KatCpuidLeaf0D` already pinned `0DH.2 = 0`; it now also pins `0DH.3` and
`0DH.63`, so a later "fix" that invents sizes has to delete a test.
Cpuid.c carries the rule and the component-numbering trap in the comment.

### XRSTOR - what was already there, and the two real gaps

Already present since `901e962` (v29) and unchanged: compacted form
(`XCOMP_BV[63]`) rejected with #GP because CPUID reports XSAVEC=0; any other
`XCOMP_BV` bit rejected in the standard form; header bytes 23:8 zero-checked;
`XSTATE_BV` bit outside XCR0 rejected.  Those five KATs still pass.

Gap 1 - MXCSR validation was too narrow.  It was conditioned on
`XSTATE_BV[1] = 1`, but the SDM's XRSTOR operation (Vol. 1, 13.8, standard
form) loads MXCSR from the legacy region whenever `RFBM[1] = 1` **or**
`RFBM[2] = 1`, and that load precedes the XSTATE_BV decision - with
`XSTATE_BV[1] = 0` only the XMM registers are initialized ("this step does not
initialize MXCSR").  An illegal MXCSR must therefore #GP in both cases.  (In
this driver `RFBM[2]` cannot be set: XSETBV rejects XCR0[2].)  The old test also
made save and restore asymmetric, because XSAVE already writes MXCSR on
`RFBM[1]` alone.

Gap 2 - the same pseudocode: with `XSTATE_BV[1] = 0` and `RFBM[1] = 1`,
`XsaveApplyLegacy` forced MXCSR to 0x1F80 instead of loading it from the area.
Now it loads the (validated) value and initializes only the XMM registers.

`XSAVE_XRSTOR_MXCSR` covers both illegal-MXCSR cases.

### XGETBV(ECX=1) - verified bug, fixed

`ECX = 1` selects XSS, and XGETBV with `ECX = 1` is architecturally valid only
when `CPUID.(0DH,1):EAX[2]` (XG1) is 1.  This driver reports XG1 = 0 (no XSAVES,
no IA32_XSS), and the SDM's XGETBV #GP list says explicitly that `ECX = 1` is
then an invalid XCR.  The emulator returned 0 instead of #GP; it now returns
`EFI_DEVICE_ERROR`, which the #UD dispatcher converts to #GP(0), leaving EDX:EAX
and RIP untouched.  `XSAVE_XGETBV_XSS` pins `ECX = 1` and `ECX = 2`.

### XSETBV CPL != 0 - verified bug, fixed

The SDM's first XSETBV #GP(0) condition is "the current privilege level is not
0" (real-address mode is CPL 0, so it is allowed).  The #UD exception-bitmap
intercept that dispatches XSAVE instructions fires at every CPL, so a ring-3
guest executing `0F 01 D1` could rewrite XCR0.  `EmulatorGuestCpl()` now
supplies the guest CPL from `CS.RPL` (VM86 counts as 3, the same rule
`EmulatorGetPagingState` uses for paging checks) and the write #GPs at CPL != 0.
`XSAVE_XSETBV_CPL3` pins the rejection, the unchanged XCR0 and the un-retired
RIP, plus a CPL-0 positive control.

### ApHltWatch - latent, unreachable on the target

The conversion requires `IA32_VMX_MISC` bit 8 (WAIT_FOR_SIPI activity state).
On the physical Core 2 E8400 the bit is 0, so `VmxArmApHltExiting` returns
before arming (`VmxExit.c:4277`) and `VmxApHltParkToWaitForSipi` returns FALSE
(`:5005`, re-checked at `:5033`): the path cannot run on the target hardware.

On the Bochs rig the bit is 1 (`IA32_VMX_MISC=0x401E0`, logged), the trap is
armed ("CPU1: AP HLT park armed"), and `HandleHlt` first offers a queued
(ACKed) vector to the guest (`VmxDeliverQueuedInterruptBeforeHalt`) and only
then considers the park; when the guest cannot take it (IF=0) the vector stays
queued with interrupt-window exiting armed, so the park does not discard it.
No code change.

### ApFreshLaunch - latent, not safely fixable

`ApFreshLaunch` is cleared by the dispatcher on the first exit after a SIPI
launch that is not an INIT; an INIT that *is* that first exit is treated as the
INIT the SIPI model latched while the AP was parked and is swallowed
("AP 1: INIT blocked in the wait-for-SIPI park (delivered after the SIPI
launch) - AP keeps running" appears in the v29 rig logs, so the mechanism is
exercised).  A genuine INIT that arrives before the AP takes any other exit
would be swallowed too.  INIT-SIPI-SIPI never places an INIT there (the
latched one consumes the window immediately), and no small change distinguishes
the two events safely.  No code change.

## KATs added

All 101 pre-existing KATs run unchanged; four new ones make **105**:

| KAT | pins |
| --- | --- |
| `XSAVE_XCR0_INIT_SURVIVAL` | XCR0 = 0x3 survives the per-exit FPU snapshot round trip every VM exit (INIT included) traverses, and `XSAVE(mask=3)` still writes `XSTATE_BV = 3` and the XMM bytes; the demoted-shadow case fails both checks |
| `XSAVE_XGETBV_XSS` | XGETBV ECX=1 and ECX=2 #GP; EDX:EAX and RIP untouched |
| `XSAVE_XSETBV_CPL3` | CPL-3 write #GPs and leaves XCR0 unchanged; CPL-0 write still succeeds |
| `XSAVE_XRSTOR_MXCSR` | illegal MXCSR rejected with `XSTATE_BV[1]=1` and with `XSTATE_BV[1]=0` |

The INIT exit handler itself is a STATIC VMX path in VmxExit.c with no
standalone entry point (it needs a loaded VMCS), so
`XSAVE_XCR0_INIT_SURVIVAL` pins the two observable halves of the invariant
rather than pretending to invoke the handler.

## Build

Private package `edkenv\edk2\Sse42HvXcr0` (the shared `Sse42Hv` package is
never written); sources synced from the worktree, C/H/S files byte-identical to
commit `8798c5d`.  `tools\build_xcr0.ps1 -Target RELEASE -Profile prod|lin`,
CLANGPDB, **0 warnings**.

| artifact | size | sha256 |
| --- | --- | --- |
| `bochstest\Sse42HvDxe_xcr0lin.efi` (Linux rig profile) | 309,536 B | `458AA43D03D7CC9C219FAFAC4E5CDA07CC6B984975AB246F0955FE9DE07E8D30` |
| `bochstest\Sse42HvDxe_xcr0prod.efi` (production, Windows) | 309,536 B | `871FAA70537711F283C14612CA00EA581F5C5D9099786585FDF132F1461F81AE` |
| `bochstest\lb_xcr0.bin` (normal boot) | 35,007,792 B | `CBB957A1ADBE03EEFA954431AA7614F4FFE7EE7AAC0CC7767AC29CD4943A48D9` |
| `bochstest\lb_xcr0s3.bin` (S3) | 35,009,805 B | `CD1DC799D94FCB6F0EB2E6E59577BAB784F526058BFCF0C4FB7F80D9C72FCCD3` |

Containers were repacked from `lb_v29kat.bin` / `lb_v29s3.bin` with
`tools\repack_container.py`: kernel (34,698,240 B) and initrd (0 B / 2,013 B)
bytes unchanged, only the driver blob swapped.

## Rig verification

Run by `d1-instrument` (rig owner) on the shared Bochs rig, in one serial block
after its Windows attempts; captures preserved in `symbols\kd\xcr0_*`.  I
re-counted every number below from the preserved com1/com2/bochs logs and
re-checked the `lb_sha256`/`efi_sha256` recorded in each meta file against the
artifacts above.

| rig | command | wall | runner exit | result |
| --- | --- | --- | --- | --- |
| OVMF 2 CPU | `run_p.ps1 -Mode Ovmf -Tag xcr0ovmf -Seconds 300 -Lb lb_xcr0.bin -Efi Sse42HvDxe_xcr0lin.efi` | 100.0 s | 0 | hit `Run /init`; **KAT 105 passed / 0 failed**; detected 2 logical CPUs; `S3 ARMED` (dispatch hook + ReadyToBoot); VM-entry failure 0, triple fault 0, FATAL 0, resets 0, panic 0 |
| Clover 2 CPU | `run_p.ps1 -Mode Clover -Tag xcr0clover ... lb_xcr0.bin ...` | 128.0 s | 0 | hit `Run /init`; **KAT 105 / 0**; `S3 ARMED (wake chain)`; VM-entry failure 0, triple fault 0, resets 0, `check_CR0` 0, gate flood 0, panic 0 |
| Clover 1 CPU S3 | `run_p.ps1 -Mode Clover -Tag xcr0s3c1 -Lb lb_xcr0s3.bin -Config bc_p_clover1.txt -Master clover_n_s3_master.img -StopMarker "S3INIT: WAKE-OK,Kernel panic,S3INIT: FAIL"` | 244.2 s | 0 | hit **`S3INIT: WAKE-OK`** (entry/writing/WAKE-OK = 1/1/1, `S3INIT: FAIL` 0, panic 0); **KAT 105 / 0**; detected 1 logical CPU; bochs log `suspend to ram` 1, `S3 resume, waking vector` 1, resets 0, triple fault 0 |

Bochs reports `exit -1` in all three because `run_p.ps1` kills it after the
stop marker (`budgetState = marker-stop-within-budget`) — that is the runner's
designed behaviour, not a failure.

Baseline for comparison, same rigs at v29 (`b00d079`): KAT 101/0 on all three,
same `S3 ARMED` lines, Clover-1 `WAKE-OK`.  Every pre-existing KAT still passes;
the four new ones account for 101 -> 105.

## Windows acceptance

Run by `d1-instrument` on its instrumented KD-on Windows media.  Two hypervisor
builds, three instrumented reproductions, one signature every time
(`symbols\kd\D1_VERDICT.txt`):

| run | driver | wall | `0xD1` at | `KiBugCheckData` | p4 |
| --- | --- | --- | --- | --- | --- |
| d1a | master `b00d079` | 1134.7 s | 777.7 s | `[0xD1, 0xFFFFF6030CD85000, 0xFF, 0xE6, 0xFFFFF807556468DC]` | `ci+0x68DC` |
| d1b | master `b00d079` | 923.3 s | 691.8 s | `[0xD1, 0xFFFFF28C612DC000, 0xFF, 0x66, 0xFFFFF80668E268DC]` | `ci+0x68DC` |
| **d1x** | **this build** `Sse42HvDxe_xcr0prod.efi` `871FAA70…` | **788.5 s** | **705.6 s** | `[0xD1, 0xFFFFFA8FFCAB8000, 0xFF, 0x6, 0xFFFFF806678468DC]` | `ci+0x68DC` |

`d1x` container `lb_xcr0win.bin` = 309,552 B, sha256 `EF0E0BBA6838…`, whose
309,536-byte payload is the production EFI above (`871FAA70…`).  The same boot's
COM2 log (`symbols\kd\d1x\com2_w_d1x.out`) records this build running:
`[KAT] PASS XSAVE_XCR0_INIT_SURVIVAL / XSAVE_XGETBV_XSS / XSAVE_XSETBV_CPL3 /
XSAVE_XRSTOR_MXCSR` and `[KAT] === Summary: 105 passed, 0 failed ===`, plus
`S3 ARMED` with 2 CPUs.  So the fix was active, and the `0xD1` reproduced anyway
with the same CI.dll SHA-256 instruction and the same impossible `p2 = 0xFF`.

(`d1` runs record wall time + `fatal_hits`; the runner stops the capture on the
bugcheck and does not write a Bochs exit code — `kdclient\status.txt` says
`bugcheck`, `vga_cap_rc = 0`.)

Therefore V26-1 is a real, independently justified architectural fix (INIT must
not reset XCR0) but **it is not the root cause of the intermittent `0xD1`**.
`d1-instrument`'s final sentence, quoted: *"The intermittent 0xD1 is not caused
by the xcr0-init change: the same bugcheck (same CI.dll SHA-256 instruction, same
impossible p2=0xFF) reproduced with the xcr0-init build; the three short rigs are
green (KAT 105/0, S3 WAKE-OK)."*  Its instrumentation reads the bugcheck
parameters Windows manufactures from guest state (`p2` is `mov %cr8`, i.e. the
IRQL, legally 0..15) as `0xFF` while `p1`, `CR2`, the `#PF` trap frame and `p4`
(matching the on-disk CI.dll bytes) are coherent - so the remaining defect is
guest-state/CR8 parameter corruption on the VMM side, not a driver touching
pageable memory at a real raised IRQL, and it is independent of XCR0.

No further xcr0 attempts were run once the `0xD1` reproduced with the fix: a
second clean run would not have strengthened the result, and a second crash
would not have changed it.
