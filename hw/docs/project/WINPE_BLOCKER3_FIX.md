# WinPE 25H2 blocker 3: the thunk's null call target was a null BIOS-call gate (rig defect)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-11-30 (round 3).  Repo `work/Sse42HvDxe`, HEAD `248847f` + commit **`e22d8e4`** (the
bounded `SPSTK` / `WPSRC` diagnostics; see section 6).  Rig unchanged:
OVMF (private `bochstest/OVMFW.fd`, sha256 `231C9D41…`) + Bochs 3.1 VMX=2,
2x core2_penryn_t9600, 3072 MB, guest console COM1, driver DEBUG on COM2.
WinPE ISO sha256 `F4803EC3…` (unchanged).

## 1. Which case it was: the GUEST pushed 0 — our exit handling did not move the frame

The thunk at `0x6D0F88` does `push rax / push rdx / push rcx`, then clears
CR0.PG and EFER.LME, then `pop rax / call rax`.  The pop therefore consumes the
**pushed RCX**.  Two bounded trace lines, printed by the driver from the current
tree (`bochstest/com2_w_b3a.out`, run b3a, 219.6 s, marker stop on `vec=13`;
driver `Sse42HvDxe_b3a.efi` sha256 `1962A47D…`):

```
MODE CR0w cpu0 rip=0x6D0F93 ... efer=0xD00 a=0x10033 b=0x80010033
MODE SPon cpu0 rip=0x6D0F93 ... sh0=0x10033 cr3=0xBFAFD000 sh3=0x1AB000 sp=1
SPSTK PUSH cpu0 rip=0x6D0F93 rsp=0x1A6CBC rax=0x10033 rcx=0x0 rdx=0x30000 sp=1 stk=00000000 00030000 006B372A 001A6DB8
MODE EFER cpu0 rip=0x6D0FA3 ... efer=0x800 a=0x800 b=0x900 c=0x800
SPSTK POP  cpu0 rip=0x6D0FA3 rsp=0x1A6CBC rax=0x800 rcx=0xC0000080 rdx=0x0 sp=1 stk=00000000 00030000 006B372A 001A6DB8
```

* the CR0 write and the EFER write are the only exits between the pushes and the
  pop, and **RSP is identical (0x1A6CBC) at both**, with the four dwords at RSP
  byte-identical;
* the saved slots are the caller's live values: `[RSP+4]=0x00030000` = RDX at the
  push (the size the 64-bit caller passed with `movl $0x30000,%esi`), and
  `[RSP+8]=0x006B372A` = the helper's own `mov rax,0x6B372A` continuation.  If
  the deferred-CR3/EFER machinery had lost or re-based a stack slot, RAX/RDX
  would be as suspect as RCX; they are exactly right;
* `rcx=0x0` **at the push exit** — i.e. before the pop, before the call, with the
  frame intact.

The older single-step trace (`bochstest/com2_w_b2h.out`) shows the same thing
independently: `STEP001..003` all `rsp=0x1A6CBC stk=00000000 00030000 006B372A
001A6DB8`, `STEP005` (after `call rax`) `rip=0x0` with `[0x1A6CBC]` replaced by
the call's return address `0x6D0FA8`.

**Conclusion: case A.  The guest genuinely had RCX = 0.  Our RSP/stack
bookkeeping across the CR0-write and EFER-write exits is coherent.**

## 2. Where the 0 comes from: winload.exe's BIOS-call gate is null

The blob that contains the thunk is the media's **`Windows\System32\Boot\winload.exe`**
(the 64-bit PCAT/BIOS OS loader, `SizeOfImage` 0x334000), loaded at
**base 0x557000**.  Four independent RVA matches prove it, and the relocation
delta is exact:

| guest | RVA | winload.exe at that RVA |
|---|---|---|
| thunk `0x6D0F88` | 0x179F88 | `50 52 51 0F 20 C0 25 FF FF FF 7F 0F 22 C0 …` (identical) |
| helper `0x6B3704` | 0x15C704 | `66 B8 30 00 66 8E D8 …` (identical) |
| helper continuation `0x6B372A` | 0x15C72A | file holds `0x18015C72A`; −0x180000000 +0x557000 = **0x6B372A** |
| caller `0x586C80` | 0x2FC80 | `00 10 0F 85 BB 00 00 00 48 89 5C 24 08 …` (identical) |

The caller (winload.exe+0x2FD50, its `BlFw…` BIOS-call helper) is:

```
18002fd77: movq 0x1ac8f2(%rip),%rax   # 0x1801dc670  -> guest 0x733670
18002fd86: movl $0xc000,0x30004       # INT 15h / AX=0xC000 frame at 0x30000
18002fd91: movl (%rax),%ecx           # ECX = *(u32*)gate      <-- the call target
18002fd93: callq 0x18015c700          # the 64->32 thunk, RCX = 32-bit function
```

and the one-shot dump (`WPSRC`, run b3a) reads that global in the guest:

```
WPSRC winload.exe base=0x557000 globals=0x733668 helper=0x6B3700 caller=0x586C80
  mem 0x733668: 88 0F 6D 00 00 00 00 00 | 00 00 00 00 00 00 00 00
WPSRC gate=0x0 (null: linear 0 is mapped and zeroed, so the dereference reads 0)
  mem 0x0: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
```

`0x733668` holds `0x6D0F88` (winload's own `g_ThunkEntry`, the value the helper
loads into RBX and far-returns through), and `0x733670` — the BIOS-call gate it
was handed — is **0**.  `movl (%rax),%ecx` therefore reads linear 0 (mapped and
zeroed in this guest), producing RCX = 0, and the thunk's `pop rax / call rax`
calls address 0: the guest executes the real-mode IVT area, reaches our S3 park
stub page at 0x9F000 and #GPs there (`rip=0x9F00F`), which is only where it dies.

### Why winload.exe was running at all: the rig installed the PCAT BCD as the EFI BCD

The media carries two boot configurations, and they are different files:

| ISO file | loader path inside |
|---|---|
| `\BOOT\BCD` (sha256 `BA146660…`) | `\windows\system32\boot\winload.exe` |
| `\EFI\Microsoft\Boot\BCD` (sha256 `877FA528…`) | `\windows\system32\boot\winload.efi` |

`tools/mk_winpe_usb.py` copied the **PCAT** BCD to `\EFI\MICROSOFT\BOOT\BCD`,
which is where a UEFI boot manager reads it.  So `bootmgfw.efi` loaded the
**BIOS** OS loader, which took its BIOS firmware path (`INT 15h`/`AX=0xC000`
memory-configuration call at 0x30000) expecting the BIOS-call gateway that
`bootmgr.exe` (the PCAT boot manager) would have installed.  Started by the UEFI
boot manager instead, that gateway is null → the null call target.  This is a rig
misconfiguration, not a guest or hypervisor defect: nothing the hypervisor did
touched winload's `.data` or the boot-manager handoff block.

## 3. Fix

`tools/mk_winpe_usb.py`:

* writes the media's **UEFI** BCD to `\EFI\MICROSOFT\BOOT\BCD` and keeps the
  PCAT BCD at `\BOOT\BCD` (and refuses to run if the two are identical, so a
  media change cannot silently reintroduce the bug);
* its ISO9660 lookup accepts a unique 8.3-prefix match, because this media keeps
  the long names only in its UDF bridge and the ISO9660 tree has
  `EFI/MICROSOF` (without this the EFI BCD was "not in ISO");
* pads the image to the exact bochsrc geometry (1044/16/63 → 538,804,224 B);
  the old arithmetic produced 537,919,488 B, which the rig's flat disk geometry
  does not accept.

New image `bochstest/winpe_usb3.img`, sha256
`55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD`, 538,804,224 B.

## 4. How far WinPE gets now (run b3b, production driver)

Same rig, `bc_w_disk.txt`, fixed image, canonical production driver
(`out/Sse42HvDxe_RELEASE.efi`, sha256 `E6CDD4F4…`), 480 s budget
(`bochstest/wpe_b3b.meta.txt`, wall 480.4 s, exit -1, budget exhausted,
com1 100,249 B, com2 40,177 B, Bochs log 1,385,068 B):

* the boot manager now loads the **UEFI** loader — the b2 thunk is never
  reached, no `MODE CR0w`, no `SPSTK`, no `WPSRC` line appears at all; instead
  the loader's own EFI calls switch CR3 at `rip=0x1FE324F` (app CR3 `0x1AD000` ↔
  firmware CR3 `0xBFC01000`) thousands of times;
* **the loader calls ExitBootServices**:
  ```
  [Sse42Hv] ExitBootServices callback FIRED
  [Sse42Hv] VmxHost: ExitBootServices seen - exit path runs from relocated image at 0xBED83000
  [Sse42Hv] ExitBootServices: host state is in reserved memory - VM-exits remain fully operational
  ```
  i.e. winload finished loading the OS (kernel + boot drivers from the WIM),
  built the loader block and left boot services — the last step before jumping to
  the kernel;
* **the Windows kernel then starts its AP bring-up**: an INIT ICR write
  (`INIT: exit=0x4510 CPU0 state=15`) followed by a SIPI to vector 0x87
  (`phys 0x87000`), which this driver intercepts and launches through its
  sender-side VM86 path:
  ```
  SIPI: physical delivery suppressed to 1 AP(s) the driver owns …
  CPU1: SIPI vector=0x87 -> AP self-start (sender-side launch, WAIT_FOR_SIPI in VM86)
  SIPI/VM86: CPU1 left VM86 at rip=0x35 -> protected mode (CR0=0x80000033)
  ```

## 5. The next blockers (measured)

Two, and the control run below shows which one actually ends the boot:
**(a)** the kernel stops (no more VM exits) immediately after the handoff, with
one CPU as well as two; **(b)** when two CPUs are present the kernel's AP
bring-up additionally fails in this driver's SIPI/VM86 launch.

CPU1 then leaves its own trampoline: the last exits before it dies are
`EFER` WRMSR at `rip=0xBF5E4020` and `mov cr3,0xBFC01000` at `rip=0xBF5E4043` —
firmware-range addresses — and it triple-faults:

```
*** GUEST TRIPLE FAULT *** rip=0xBF5E4046 rsp=0xFFFE cr0=0x80000033 cr3=0xBFC01000 cr4=0x2021
  ev14 cpu1 EFER rip=0xBF5E4020 a=0x800 b=0x0 c=0x800
  ev15 cpu1 CR3w rip=0xBF5E4043 a=0xBFC01000 b=0xBFAFD000
CPU1 triple fault contained: AP parked, platform NOT reset; the BSP keeps running
```

Before that, inside VM86, the 16-bit stub took two #GPs (`rip=0x2B`, `rip=0x32`,
`cs=0x8700`) which the driver re-injected.  After the containment the BSP makes
almost no further VM exits (the once-per-2000-exits histogram stops at 76,000 and
the run idles out its budget), which is the signature of a Phase-0 spin/wait with
no console yet.

There is **no Windows-side evidence of a new stage**: the 11 captured frames
(`bochstest/frames_b3b`) hash-match the b2 frames, i.e. the screen stays on the
firmware splash, and no firmware/Windows load message appears.  What is proven is
that winload.efi ran to ExitBootServices and the kernel reached its AP bring-up.

### The 1-CPU control run (b3c) — the AP path is NOT the thing that stops the boot

`bc_w_disk1.txt` (same rig, `cpu: count=1`), same fixed image and driver,
520 s budget (`bochstest/wpe_b3c.meta.txt`, wall 520.0 s, exit -1, com1 98,748 B,
com2 31,219 B):

* identical progress up to and including the same `ExitBootServices callback
  FIRED` line, then **nothing**: no INIT/SIPI (no AP exists), and the last
  `exits=` histogram is 76,000 with well under 2,000 further exits in the
  remaining ~250 s — the guest stops exiting altogether;
* the screen still ends on the firmware splash (frame hashes identical).

So the AP bring-up is a *second* defect, not the one that ends the boot: with one
CPU the kernel still goes silent immediately after the handoff.  A guest that
stops producing VM exits while taking no interrupts is the signature of
`cli; hlt` (a Windows Phase-0/Phase-1 stop), not of a wild branch (we would see a
triple fault) or of another triple-fault-style reset (Bochs log: `resetting` 0,
`PANIC` 0, `VMENTER` 0; the only `gate descriptor is not valid` pair in run b3b
is CPU1's contained fault).

### Next experiment (needs a Windows-side channel)

The kernel dies before any console exists, so the boot needs a channel that
belongs to Windows: kernel debugging over the serial port.  `bcdedit /store` on
the media's BCD copy is the standard way (`debug yes`, `debugtype serial`,
`debugport 1`, `baudrate 115200`, i.e. COM2 in this rig's numbering — COM1 is the
firmware console), but this session is **not elevated** (`bcdedit /store
tmp\BCD /enum` → `Acceso denegado`), so the KD stream could not be produced.
With KD on, the first packets (or their absence) answer the open question
directly: packets ⇒ the kernel ran and its stop reason is in the KD traffic; no
packets ⇒ winload's handoff/jump itself is wrong.  The alternative is to patch
the BCD hive offline, which needs a hive editor, not bcdedit.


## 6. Diagnostics added (commit `e22d8e4`)

* `VmxTraceIllusionStack()` (`VmxExit.c`, declared in `VmxExit.h`): one
  `DEBUG_ERROR` line per event, at most 8 per boot, printing RIP/RSP/RAX/RCX/RDX
  and the four dwords at RSP — called when the PG=0 illusion arms (after a
  thunk's pushes) and on the EFER WRMSR while it is armed (before its
  `pop/call`).  It only reads memory while the illusion is armed, i.e. while the
  guest runs on our 1:1 identity tables.  Tag `SPSTK`; on the Linux rigs it
  prints one line for the AP trampoline and changes nothing.
* `SSE42HV_WINPE_THUNK_SRC` (default **0**, `Internal.h`): rig-specific one-shot
  dump (`WPSRC`) of the three winload globals that feed the thunk's RCX, plus the
  helper and its caller.  It is what turned "the pop got 0" into "the boot
  manager handed this loader a null BIOS-call gate"; compiled out in production.

## 7. Artifacts

| file | sha256 |
|---|---|
| `out/Sse42HvDxe_RELEASE.efi` (canonical `tools/build_efi.ps1 -Target RELEASE`, production PCDs, tree at `e22d8e4`, shared `Sse42Hv` package resynced to it) — 280,640 B | `E6CDD4F4BC3E414DAB31713006CCC3292D1506AEEAC48D7418CB2494800B12A9` |
| `bochstest/Sse42HvDxe_b3b.efi` (copy of the above, exercised by the b3b/b3c WinPE runs) | `E6CDD4F4BC3E414DAB31713006CCC3292D1506AEEAC48D7418CB2494800B12A9` |
| `bochstest/lb_b3b.bin` (WinPE container, hv only) | `CBA1C49B143DB4929FC89750AA85E3813225F75646FC1091D870AF07A7DD5519` |
| `bochstest/Sse42HvDxe_b3a.efi` (diagnostic build: `WINPE_THUNK_SRC=1`, `ILLUSION_GP_TRACE=1`) | `1962A47D147BB746E57A3E3B7138E4C49A2F6E47BCA05CA5C2DB5CCA659B29AD` |
| `bochstest/lb_b3a.bin` (diagnostic container) | `269FF401D62B0B4986E972E2F0AC9AA6B7AE89344F5866C9FFEC10C3941073BB` |
| `bochstest/winpe_usb3.img` (EFI BCD fixed) | `55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` |
| `bochstest/winpe_usb2.img` (old, PCAT BCD in the EFI slot; kept for reproduction) | `98BC987DE14713442B999D6E2C19B7275311076F08BB958A0757110810D431C4` |
| WinPE ISO (`C:\WinPE_amd64\WinPE_25H2.iso`) | `F4803EC30F6F3023285F0F50339E4BD3A01CE7A31DE5686E4673D99E6424EC32` |
| `bochstest/OVMFW.fd` | `231C9D414682EA34CE8C04C4FD39215702E965F97B11715CDC53EC59FE058F82` |

Note: `winpe_usb2.img`'s on-disk sha256 is `98BC987D…`, not the `C9C28782…`
recorded in `WINPE_BOOT_STATE.md`; the file's mtime is from when it was built and
its content reproduces the b2 result, so the old record was simply wrong.

Run records (`bochstest/wpe_<tag>.meta.txt`, wall time + exit code + budget state
beside every log):

| tag | rig | wall | exit | outcome |
|---|---|---|---|---|
| `b3a` | 2 CPU, old image, diagnostic driver | 219.6 s | -1 (marker) | the `SPSTK`/`WPSRC` evidence in §1-§2; stops on the in-illusion #GP |
| `b3b` | 2 CPU, fixed image, production driver | 480.4 s | -1 (budget) | ExitBootServices, kernel AP bring-up, CPU1 triple fault contained, then silent; screen unchanged |
| `b3c` | **1 CPU**, fixed image, production driver | 520.0 s | -1 (budget) | same progress up to ExitBootServices, then silent with no AP path at all |

## 8. Linux rigs (same sources, `PcdSse42HvLinuxDropIoApic=TRUE`, package `Sse42HvW`)

| rig | wall | exit | result |
|---|---|---|---|
| OVMF 2 CPU (`run_p_Ovmf_b3ovmf`) | 85.3 s | -1 marker | `/init`, `smp: Brought up 1 node, 2 CPUs`, `x2apic: enabled by BIOS` + `physical x2apic`, KAT **76/76**, `S3 ARMED`, MADT 2 type-9, check_CR0 0, gate 0, resets 0, VM-entry failures 0, panic 0 |
| Clover 2 CPU (`run_p_Clover_b3clover`) | 111.0 s | -1 marker | `smpboot: Total of 2 processors activated`, `/init`, KAT **76/76**, `S3 ARMED (wake chain)`, MADT 2 type-9, 0 defects |
| Clover 1 CPU S3 (`run_p_Clover_b3s3_1cpu`) | 125.0 s | -1 marker | `S3INIT: WAKE-OK (suspend returned 0x3)` + `ALIVE after resume`, KAT **76/76**, `S3 ARMED` (1 CPU, stub page 0x84000), Bochs `S3 resume will start at firmware waking vector 0x00084000`, 0 resets |

Linux artifacts: driver `bochstest/Sse42HvDxe_b3wl.efi` 280,640 B sha256
`0DA33AF5387B3529E7D3B303424B0CA64A791164E4779710F1D70982DDC0C387`, containers
`lb_b3wl.bin` `3B6BF20980489E8D8BF149AAF29D587731EA3B61A47E531A782C4CF054C928D8`
and `lb_b3wls3.bin` `46AE82D7BE53D84EC07B92DBA1D7447B4DB12BEEF8062E23FBABADCA79394CD1`.
