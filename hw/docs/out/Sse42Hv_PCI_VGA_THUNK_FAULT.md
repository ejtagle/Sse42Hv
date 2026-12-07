# The PCI VGA triple fault: what faults, whose code it is, and what it means for the board

Date: 2026-12-07.  Rig: Bochs 3.1.devel (the harness build,
`hw/bochs/bochs-3.1-usb-uhci-ehci-ohci.exe`) + SeaBIOS 1.16.0, the **shipped
release image** (`Sse42Hv_BootUSB.img`, SHA256
`08C75768EEC75EB71DE4A78DAAE7836727784952C45CC4448C0AD799AC6D5006`) copied to a
private snapshot so a concurrent build cannot rewrite it under the emulator.

**Verdict.**  The fault is in **DUET's own 16-bit thunk return path**, after the
PCI VGA option ROM's `INT 10h` handler has already returned.  It is *not* the
ROM image (two different VGA BIOS builds fault identically) and *not* PCI
enumeration (PCI enabled with the VGA left on the ISA adapter boots to the menu).
The mechanism is that the thunk runs the 16-bit handler's `IRET` with an
**uninitialised EFLAGS word** taken from the top of its real-mode buffer; when
that word happens to have `TF=1`, the resulting single-step trap is delivered
exactly in the two-instruction window where the CPU is already in long mode but
the thunk's **dummy real-mode IDT** is still loaded, and that delivery fault is
fatal by construction (#GP -> #DF -> triple fault).

**Status: confirmed and fixed.**  The `TF` hypothesis was confirmed by
instrumenting `DuetPkg/BiosVideoThunkDxe/LegacyBiosThunk.c` (a temporary COM1
print of the word at `RealModeBuffer + RealModeBufferSize - 2`, not shipped) and
by a seeding A/B (section 3).  The fix is **DUET patch 0007**,
`hw/duet/patches/0007-duetpkg-biosvideo-thunk-eflags.patch`: it writes `0x0202`
(the real-mode "reserved bit 1 + IF" value, `TF=0`, `NT=0`) to that word before
every `AsmThunk16`.  Rebuilt with the seven-patch series and probed with
`slot1=pcivga`, the **same image that used to triple-fault now reaches
`SSE42HV-BOOTMENU: begin`, and the menu boots a payload** - measured results,
hashes and the command lines are in sections 4-6.

| | before (shipped `08C75768...`) | after (patch 0007, `854814DE...`) |
|---|---|---|
| `slot1=pcivga`, menu | no marker; triple fault loop | `begin`, driver `ACTIVE - KAT passed`, `entries=0`, `no bootable media - halting` in **130.5 s** |
| resets in the 90 s window | 2 (one per ~5.8 G instructions on this host) | **0** - one boot, no reset |
| fault frame | `EFLAGS=0x00017102`, `CS:8b00 RIP=0x93`, `jmpf 0x0038:0x0008b09b`, `interrupt(long mode)` x3, `3rd (13)` | no `3rd (13)`, no `interrupt(long mode)` |
| `slot1=pcivga`, menu -> payload | not reachable | `entries=2`, timeout boots entry 1, `SSE42HV-PROBE-PAYLOAD: started`, `ExitBootServices returned`, `HYPERVISOR GUEST CONFIRMED` in **166.0 s** |
| ISA VGA (release-gate shape) | `begin`, `ACTIVE - KAT passed`, `entries=0`, halt | unchanged: same markers in **126.1 s**, no fault |

| artefact | before | after |
|---|---|---|
| `EFILDR20` (DUET loader) | `311E951C29A0C1CBE78CCF60DDEEDB435E32A4E8E2D0645DA0BB40359BEAB12A` | `D26888A4D7D3676D95761917D151056579AC2546C76A06EC2EC25140CF923EEE` |
| `DUETEFIMAINFV.Fv` | `7D32DA0DA60E1FFC13FBA8680C2402516DC4F09DC50B57BB3675469523A60EE6` | `E64FBF2E64000D11ADE393FA69398A2B6BC68509C1B1DC7B4CB917DA146F02E3` |
| `Sse42Hv_BootUSB.img` | `08C75768...D5006` (269,980,672 B) | `854814DEB366F4759B893B9CF9693731F890D44C9B4EF7FEE8E8FF2AE568B1A5` (269,980,672 B) |

The rebuilt FV is deterministic (`mk_bootusb.py` produces the same image hash on
two consecutive builds), and the ISA probe's marker stream is unchanged, so the
fix costs nothing on the configuration the release gate already covers.

---


## 1. The exact fault

Recorded frame (identical for the DEBUG banner image of 2026-12-06 and for the
shipped release image today):

```
[CPU0] CPU is in compatibility mode
[CPU0] CS.mode = 16 bit       SS.mode = 16 bit
[CPU0] EFER = 0x00000500: LMA LME
[CPU0] | RAX=0000000080010011  RBX=0000000000000012  RCX=00000000c0000080
[CPU0] | RSP=000000000000bfc8  RBP=000000000008c000  RSI=0000000000000000
[CPU0] | RDI=0000000000009000   R8=0000000000000038  R9=000000003f9ffba0
[CPU0] | R10=000000000008b074 R11=000000000008bffe R12=000000003f76b258
[CPU0] | R14=000000003f76b218 R15=000000000000f000
[CPU0] | EFLAGS=00017102: ... NT ... IOPL=3 ... TF ...
[CPU0] |  CS:8b00( 0001| 0|  0) 0008b000 ffffffff 1 0
[CPU0] |  DS:0000 00000000      SS:8000 00080000  ES:8000 00080000
[CPU0] | RIP=0000000000000093  CR0=0x80010011 (PG|PE)  CR3=0x3fe79000 CR4=0x628
[CPU0] 0x0000000000000093>> jmpf 0x0038:0008b09b : 66EA9BB008003800
[CPU0] interrupt(long mode): gate descriptor is not valid sys seg   (x3)
[CPU0] exception(): 3rd (13) exception with no resolution, resetting
```

* `CS base 0x8B000`, `RIP 0x93`, `66 EA 9B B0 08 00 38 00` = `jmp far
  0x0038:0x0008b09b`.  That is **MdePkg BaseLib X64 `Thunk16.nasm`'s
  `_BackFromUserCode` epilogue** (the `jmp 0:strict dword 0` at
  `_BackFromUserCode.X64JmpEnd - 8`, patched by the thunk itself: the offset
  becomes the linear continuation address, the selector is the `mov r8d, cs`
  value).  `0x8B000` is the thunk's **shadow copy** of the 16-bit trampoline; it
  is not an option-ROM mapping.
* The register set is the thunk's, not firmware code: `RAX` is the caller's
  `CR0` that the epilogue has just written, `RCX` is `0xC0000080` (EFER MSR),
  `R8` is the firmware `CS` (`0x38`), `RBP/RSP/SS` are the real-mode stack
  (`0x8B000`-`0x8C000`).  `R12/R14` still hold DXE pointers, which is the
  caller's state.
* `0x8B09B` is the instruction *after* the far jump: the jump is the standard
  "reload CS to enter 64-bit mode and continue" idiom, and the target is the
  next instruction.

So: **the 16-bit call completed and the thunk failed to return to 64-bit mode.**
The ROM's handler is not executing at the fault; it had already executed its
`IRET`/`RETF` and the thunk's epilogue was running.

## 2. Which DUET code path gets there

DUET contains **no CSM `LegacyBiosDxe`** (`DuetPkgX64.dsc`) and
`PciBusNoEnumerationDxe` only enumerates *EFI* images inside an option ROM
(`PciRomLoadEfiDriversFromOptionRomTable`).  A legacy VGA ROM is therefore never
"executed as an option ROM" by the firmware.  The only way the VGA BIOS's code
runs is `DuetPkg/BiosVideoThunkDxe`:

* `BiosVideoDriverBindingSupported` requires `EFI_PCI_IO_PROTOCOL` **and**
  `BiosVideoIsVga (PciIo)` -- i.e. it binds **only to a PCI VGA device**;
* `BiosVideoDriverBindingStart` calls `InitializeBiosIntCaller` (allocates the
  <1 MiB `RealModeBuffer`, `THUNK_ATTRIBUTE_BIG_REAL_MODE |
  THUNK_ATTRIBUTE_DISABLE_A20_MASK_INT_15`, `AsmPrepareThunk16`), installs the
  child handle (the two `InstallProtocolInterface` lines at the end of the COM1
  capture: the EDID protocols), then `BiosVideoInitialize` issues the first
  `INT 10h` (VBE `4F00`) through `LegacyBiosInt86` -> `AsmThunk16`.

The COM1 capture stops exactly after those two installs, i.e. at the first
`INT 10h`.  With the VGA on the ISA adapter there is no PCI VGA handle, the
driver never binds, and BDS completes -- which is why the ISA-VGA rig has never
exercised this path.  This is also why the fault is invisible to every existing
CI job.

## 3. Why that far jump faults

Facts that constrain the explanation:

1. **No descriptor error is logged.**  Every `#GP` site in Bochs' far-jump path
   (`fetch_raw_descriptor`, `check_cs`, `jump_protected`, `branch_far`) emits a
   `BX_ERROR` first.  The log has none: only the three
   `interrupt(long mode): gate descriptor is not valid sys seg` lines, which are
   **event-delivery** failures, not descriptor errors.
2. **`EFLAGS` at the fault is not the caller's.**  `LegacyBiosInt86` sets
   `IF=1, IOPL=3, NT=0, TF=0, CF=0`.  The fault frame has `IF=0` (the epilogue's
   `cli`), but **`TF=1` and `NT=1`**.  The only writer of those bits between the
   caller and the epilogue is the 16-bit handler's **`IRET`**.
3. **The thunk's real-mode IDT is a dummy**: `limit 0x3FF, base 0` (the
   real-mode IVT).  In real mode that is coherent; in long mode the same table
   is read as 16-byte gates and is invalid.  The `IRET` that restores `CS` also
   restores `EFLAGS` from the word at the top of the buffer --
   `RealModeBuffer + RealModeBufferSize - 2` -- because the thunk reserves only
   the 4-byte far return address (`stosd` in `InternalAsmThunk16`).  That word
   is **never initialised**.
4. The faulting instruction is the one **immediately after `mov cr0`** (which
   turns on `PE|PG` and, with `EFER.LME=1`, enters long mode).  From that
   instruction on, event delivery uses the dummy IDT as a long-mode IDT.

Mechanism that fits all four: the handler returns via `IRET`, restoring a
garbage `EFLAGS` with `TF=1`; the single-step trap is then pending and, after
the instruction that enables long mode, it is delivered through the dummy IDT
-> invalid gate -> `#GP` -> the `#GP`'s own delivery also fails -> `#DF` ->
triple fault.  The far jump that Bochs prints is simply the next instruction
(never executed).  This also explains the ROM-dependence: whether the word at
the top of the buffer has `TF` set depends on what was in that page, and the
same thunk called for `INT 13h` (our `BiosBlockIoDxe`) has a different history.

### 3.1 The confirmation (instrumented DUET, this round)

The Bochs debugger could not be used here (it stalls this guest, as the caveat
below records), so `DuetPkg/BiosVideoThunkDxe/LegacyBiosThunk.c` was temporarily
given a COM1 write of the word the handler's `IRET` will pop -
`*(UINT16 *)((UINT8 *)RealModeBuffer + RealModeBufferSize - 2)` - immediately
before `AsmThunk16`.  The shipped loader, built with that instrumentation only,
printed for the first `INT 10h` (VBE `4F00`) on every boot:

```
SSE42HV-THUNK: int=00000010 stack16=0008BFFE iret_eflags=00007361 entry_eflags=00003202
```

* `stack16=0x8BFFE` is exactly `RealModeBuffer + RealModeBufferSize - 2`
  (`RealModeBuffer=0x8B000`, 4 KiB), i.e. the word above the 4-byte far return
  address the thunk stores with `stosd`.
* `iret_eflags=0x7361` has **`TF=1`, `NT=1`, `IF=1`, `IOPL=3`**.  It is
  uninitialised memory: another build/boot printed `0x087C`, another `0x7361`.
* `entry_eflags=0x3202` is the thunk's own entry state (`IOPL=3`, `IF=1`,
  `TF=0`, `NT=0`), set by `LegacyBiosInt86` before the call.  It is *not* what
  the handler returns with, and it is not what the fault frame shows.

The fault frame that followed the same boot was unchanged from section 1:
`EFLAGS=00017102`, `CS:8b00 RIP=00000093 jmpf 0x0038:0x0008b09b`,
`interrupt(long mode): gate descriptor is not valid sys seg` x3,
`exception(): 3rd (13) exception with no resolution, resetting`.

The word printed before the call (`0x7361`) and the low word of the fault
`EFLAGS` (`0x7102`) are not bit-identical - the single-step delivery in real
mode re-enters the frame and the debug handler's own `IRET` rewrites the saved
word, which is why the value at the fault is not simply the pre-call value.
That is exactly why the confirmation is a **seeding A/B**, not a value match:
with the same instrumented build writing a distinctive word into that slot
just before `AsmThunk16`, the fault frame's `EFLAGS` becomes that word:

| word written at `RealModeBuffer + Size - 2` | result |
|---|---|
| not touched (uninitialised) | fault `EFLAGS=0x00017102` (`TF=1`, `NT=1`) |
| `0x0102` (reserved bit 1 + `TF`) | fault `EFLAGS=0x00010102` (`TF=1`, `IOPL=0`, `NT=0`) |
| `0x0202` (reserved bit 1 + `IF`; the fix) | **no fault - boots to the menu** |

`0x0102` and `0x0202` differ only in `TF`, and the outcome flips with it: the
16-bit handler's `IRET` pops that word as `EFLAGS`, `TF` in it is what produces
the fatal single-step, and clearing `TF` (and `NT`) is the fix.  The seeding
also proves the pop is not accidental: the low 16 bits of the fault `EFLAGS`
are exactly the seeded value, plus only `RF` (bit 16), which the CPU sets on
exception delivery.

This is a **DUET thunk defect**, not a Bochs one: Bochs behaves architecturally
(far jump to a 64-bit CS from compatibility mode is allowed; an invalid
long-mode IDT gate is a `#GP`), and the uninitialised `EFLAGS` is in DUET's
buffer handling.

> Caveat, stated plainly: the GDT/IDT/descriptor bytes at the fault could not be
> read back on this host.  The Bochs debugger build stalls this guest at ~21.8 M
> instructions (the patched remote-debug channel blocks on a log write once its
> client disconnects), and `BX_MEMDUMP` stalls it at the same point, so the
> `info gdt` / `sip / info idt` evidence is not in this document.  The `TF=1`
> fact, the seeded-word A/B above and "no descriptor error" are independent of
> that instrumentation and are what select the mechanism.


## 4. The discriminating matrix (measured, private image snapshot)

Rows 1-5 were measured with the shipped `08C75768...` image and its six-patch
loader; row 6 is the **same test after patch 0007**, with the rebuilt loader
`D26888A4...`.  The rig used Bochs 3.1 + SeaBIOS 1.16.0 + `VGABIOS-lgpl-latest.bin`
(2026-08-07), `--ips 1000000000`, 1 GiB.

| configuration | result |
|---|---|
| no `pci:` line (Bochs' default is PCI **enabled**, VGA on the ISA adapter) | CI probe **PASS**, menu, 21 s |
| `pci: enabled=1, chipset=i440fx` (ISA VGA, the same shape written out) | CI probe **PASS** with the line added, menu, 23.5 s |
| `pci: enabled=1, chipset=i440fx, slot1=pcivga`, `VGABIOS-lgpl-latest.bin` | **triple fault**: first at instruction 5,776,740,477 (~45 s), second at 11,548,518,475 (~90 s) = 2 resets in 90 s; `interrupt(long mode)` x3, `3rd (13)`, `EFLAGS=00017102`, `CS:8b00 RIP=0x93`; COM1 stops at BiosVideo's EDID installs.  (The earlier session recorded 12.7 G / 9 resets per 90 s for the same fault; the loop period is timing-dependent, the frame is identical.) |
| same, `VGABIOS-lgpl-latest-debug.bin` (different ROM build) | **triple fault**, 8 resets - so it is not one ROM image |
| `slot1=cirrus` (plugin not built in this binary) | no PCI VGA device -> no bind -> **menu runs** (`skip self ... entries=0`, driver `ACTIVE - KAT passed`) |
| **`slot1=pcivga` after patch 0007** (rebuilt image `854814DE...`) | **PASS**: `SSE42HV-BOOTMENU: begin`, `driver ACTIVE - KAT passed`, `splash begin mode=800x600x32 vbe base=0xFD000000`, `entries=0`, `no bootable media - halting` in **130.5 s**, **0 resets**, no `3rd (13)` in the Bochs log |
| **`slot1=pcivga` + probe payload at `\shellx64.efi` after patch 0007** | **PASS**: `entries=2`, `timeout - booting entry 1`, `boot path=\shellx64.efi`, `SSE42HV-PROBE-PAYLOAD: started`, `ExitBootServices returned`, `HYPERVISOR GUEST CONFIRMED` in **166.0 s** |
| ISA VGA after patch 0007 (release-gate shape) | **PASS**, same marker stream as row 2, **126.1 s**, 0 fault markers - no regression |

What each result rules in/out:

* PCI bus, PIIX3/ACPI and the `slot1` machinery are **not** the cause (row 2).
* A particular VGA ROM build is **not** the cause (row 4: two ROM builds, same
  fault; row 5: a different device crash is not available in this binary).
* The **presence of a PCI VGA device that `BiosVideo` can bind** is the trigger
  (rows 2 vs 3/5).
* The fault is in the **return hand-off after the ROM's handler returns**, not
  inside the ROM.
* Patch 0007 removes the fault and leaves the ISA case unchanged (rows 6-8):
  the rebuild changes only the DUET loader, not the menu or the driver.

## 5. The fix (DUET patch 0007), and what the shipped image now contains

**Patch 0007** (`hw/duet/patches/0007-duetpkg-biosvideo-thunk-eflags.patch`)
adds one initialisation in `DuetPkg/BiosVideoThunkDxe/LegacyBiosThunk.c`, in
`LegacyBiosInt86` immediately after the real-mode stack top is computed and
before every `AsmThunk16`:

```c
  //
  // The 16-bit interrupt handler is entered with a far call and returns with
  // IRET, which pops EIP, CS and EFLAGS.  The thunk reserves only the 4-byte
  // far return address ... at the top of the buffer, so the EFLAGS it pops is
  // the last two bytes of RealModeBuffer ... Give the handler a deterministic
  // real-mode EFLAGS (reserved bit 1 set, IF set, TF and NT clear).
  //
  *(UINT16 *) Stack16 = 0x0202;
```

It is applied **per call**, not once at driver start, because the value has to
be the one the next `IRET` pops regardless of what an earlier handler or the
trap path left at the top of the stack.  `0x0202` is bit 1 (always 1 on x86)
plus `IF`; `TF=0`, `NT=0`, `IOPL=0`.  The word is part of DUET's own 4 KiB
`EfiACPIMemoryNVS` allocation below 1 MiB, so the write is in bounds.

The fix was probed, not assumed:

* the seven-patch series (`0001`-`0007`) applies cleanly to a clean
  `edk2-stable201808` `cb5f4f45` checkout (LF, as CI applies it) and patch 0007
  applies on top of the six-patch CRLF Windows checkout too,
* `GenFds` + `PostBuild` with Python 2.7 / VS2019 / NASM 3.02 rebuilt the FV;
  `Efildr20` is now `D26888A4D7D3676D95761917D151056579AC2546C76A06EC2EC25140CF923EEE`
  (FV `E64FBF2E64000D11ADE393FA69398A2B6BC68509C1B1DC7B4CB917DA146F02E3`),
* the release image rebuilt from the updated `hw/blobs/duet/fv/Efildr20` is
  `854814DEB366F4759B893B9CF9693731F890D44C9B4EF7FEE8E8FF2AE568B1A5`, is
  byte-identical on a second build, and passes `verify_bootusb.py`,
* with `slot1=pcivga` it reaches the menu and boots a payload (section 4, rows
  6-7); with the ISA VGA it behaves exactly as before (row 8).

Continuing to ship the old loader would leave a known triple fault in the
release for exactly the machine topology the board has, so the loader is
rebuilt and shipped: the old "documented defect" position is no longer needed.
Removing `BiosVideoThunkDxe` from the FV was rejected - it would also remove
the only `GraphicsOutput` provider on a PCI-VGA machine, and the fault is in
DUET's buffer handling, not in having a VGA driver.

## 6. Reproducing it

```powershell
# menu: the release gate's own configuration (Bochs' default is PCI on,
# VGA on the ISA adapter).  --pci writes the same shape out explicitly:
python hw\release\probe_bootusb.py --bochs hw\bochs\bochs-3.1-usb-uhci-ehci-ohci.exe `
  --bios <bochs>\bios\SeaBIOS\bios.bin-1.16.0 --bios-addr 0xfffc0000 `
  --vgarom <bochs>\bios\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin `
  --image out\Sse42Hv_BootUSB.img --mode ata --out-dir out\probe --tag isa `
  --pci "pci: enabled=1, chipset=i440fx" `
  --require "SSE42HV-BOOTMENU: begin"

# the fault (same command, one different line).  Before patch 0007 this FAILs
# with "no SSE42HV-BOOTMENU marker"; bochs_<tag>.log carries "3rd (13)
# exception" and the frame quoted in section 1.  After patch 0007 it PASSes
# with the menu markers:
  --pci "pci: enabled=1, chipset=i440fx, slot1=pcivga" `
  --require "SSE42HV-BOOTMENU: begin" `
  --require "driver ACTIVE - KAT passed"
```

The measured runs used `--ips 1000000000` and `--seconds 240
--boot-deadline 180`; the fault loop itself is instruction-bound (5.8 G
instructions per boot on this host), so give a failing run enough wall time to
take its first fault before concluding anything.

The DUET side is rebuilt with `work\duet\build_duet_rel.cmd` (module compile;
it exits 1 at its own GenFds step, which is expected), then
`work\duet\build_fv.cmd` (Python 2.7 + GenFds + PostBuild; exits 0), then
`hw\release\mk_bootusb.py` with the resulting `Efildr20`.  `hw/duet/README.md`
has the full recipe and the toolchain pins.

## 7. What this says about the board's black screen

The board (ASUS P5G41T-M LX, G41 IGD = PCI VGA with an option ROM) ran DUET to
`WELCOME TO EFI WORLD!` and then went black.  The recorded attribution (DUET's
EHCI stack not seeing the USB stick) was **never proven**, and this fault is a
better candidate because it is *exactly* what the board's graphics topology
predicts: on that board the VGA is a PCI device, so DUET's BDS `ConnectAll`
binds `BiosVideo`, calls `INT 10h` into the IGD's VGA BIOS, and -- if the board's
VGA BIOS returns with the same kind of `IRET`/`EFLAGS` history -- triple-faults
at BDS, which is after `WELCOME TO EFI WORLD!` was printed and therefore looks
like "it printed the banner and then the screen went black".

**The discriminator needs no serial port and no debugger.**  Watch the screen
after the banner disappears:

| what the screen does | what it means |
|---|---|
| **reset loop** - the POST screen, the firmware's boot banner and `WELCOME TO EFI WORLD!` **reappear**, then go black again, repeatedly | **this thunk fault**: the triple fault resets the machine through the chipset, the BIOS re-posts, DUET runs again, reaches BDS, binds `BiosVideo`, and faults again at the same point |
| **frozen** - the banner (or the last DUET screen) stays up and nothing more happens, no re-post | **not this fault** - consistent with the USB/EHCI theory: BDS is waiting/hung in the USB path and no reset occurs |

A reset can also be confirmed without a screen by listening for the POST
beep/re-post or watching the power LED's reset blink, but the visible re-post is
enough: **if the POST screen comes back, it is this fault; if it does not, look
at USB.**

With a COM1 header the same distinction is in the text: the DUET stream
(`Enter DUET Loader...`, `WELCOME TO EFI WORLD!`, the
`Loading driver`/`InstallProtocolInterface` lines) **restarts** from
`Enter DUET Loader...` after the last `InstallProtocolInterface` of
`BiosVideo` for this fault, and simply **stops** at BDS for a hang.  A
POST-card/`0xE9`-style observation is weaker: the triple fault resets through
the chipset, so codes after the reset belong to the next POST, not to DUET.

This is now a **known and fixed** DUET defect, not just a hypothesis.  The
release image built with patch 0007 boots the PCI-VGA configuration here, so
the board test should use **that** image: if the board still black-screens, the
reset-vs-hang observation above says whether it is a different (VGA-BIOS
specific) return or the USB path.  The board's own IGD VGA BIOS has not been
observed; see section 8.

## 8. What remains untested

* **The board itself** -- no board is attached to any rig; the board's IGD VGA
  BIOS was not observed.  The mechanism only says that a `TF`-set word from its
  `INT 10h` return would have been fatal; the fix makes the popped `EFLAGS`
  deterministic, so the board no longer depends on what its VGA BIOS leaves at
  the top of DUET's buffer.  Whether the board's black screen is *this* defect
  or the USB path is answered by section 7's reset-vs-freeze observation.
* **The GDT/IDT bytes at the fault** -- see the caveat in section 3.  The
  seeding A/B does not need them, but the exact trap-delivery path inside the
  two-instruction window is inferred from the Bochs frame, not single-stepped.
* **A board serial line** -- without a COM1 header the reset-vs-hang
  distinction has to be made visually (does the POST screen come back?); that
  is the check section 7 specifies.
* **Full GfxPack round trip** -- the DUET change touches no font or boot-menu
  source; the round-trip gate is in `verify.yml`'s `tools` job and was not
  affected by this patch.  Locally the image rebuild is byte-identical
  (`854814DE...` twice), which is the determinism claim this change needs.
