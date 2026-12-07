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

This is a **DUET thunk defect**, not a Bochs one: Bochs behaves architecturally
(far jump to a 64-bit CS from compatibility mode is allowed; an invalid
long-mode IDT gate is a `#GP`), and the uninitialised `EFLAGS` is in DUET's
buffer handling.

> Caveat, stated plainly: the GDT/IDT/descriptor bytes at the fault could not be
> read back on this host.  The Bochs debugger build stalls this guest at ~21.8 M
> instructions (the patched remote-debug channel blocks on a log write once its
> client disconnects), and `BX_MEMDUMP` stalls it at the same point, so the
> `info gdt` / `sip / info idt` evidence is not in this document.  The `TF=1`
> and "no descriptor error" facts above are independent of that instrumentation
> and are what select the mechanism.

## 4. The discriminating matrix (measured, shipped image, private snapshot)

| configuration | result |
|---|---|
| no `pci:` line (Bochs' default is PCI **enabled**, VGA on the ISA adapter) | CI probe **PASS**, menu, 21 s |
| `pci: enabled=1, chipset=i440fx` (ISA VGA, the same shape written out) | CI probe **PASS** with the line added, menu, 23.5 s |
| `pci: enabled=1, chipset=i440fx, slot1=pcivga`, `VGABIOS-lgpl-latest.bin` | **triple fault** at 12,699,409,54i, `interrupt(long mode)` x3, `3rd (13)`, resets every ~12.7 G instructions; COM1 stops at BiosVideo's EDID installs (319,700 B) |
| same, `VGABIOS-lgpl-latest-debug.bin` (different ROM build) | **triple fault**, 8 resets, crash point 10,681,674,35i |
| `slot1=cirrus` (plugin not built in this binary) | no PCI VGA device -> no bind -> **menu runs** (`skip self ... entries=0`, driver `ACTIVE - KAT passed`) |

What each result rules in/out:

* PCI bus, PIIX3/ACPI and the `slot1` machinery are **not** the cause (row 2).
* A particular VGA ROM build is **not** the cause (row 4: two ROM builds, same
  fault; row 5: a different device crash is not available in this binary).
* The **presence of a PCI VGA device that `BiosVideo` can bind** is the trigger
  (rows 2 vs 3/5).
* The fault is in the **return hand-off after the ROM's handler returns**, not
  inside the ROM.

## 5. Decision for the shipped image

* The shipped image and the release gate are **unchanged**: the rig boots with
  PCI enabled and the VGA on the ISA adapter (`slot1` absent).  That keeps the
  menu, the real `BX_VGA_RGB` LFB at `0xE0000000`, PIIX3/ACPI for S3 and every
  CI gate exactly as they are.
* The `pcivga` fault is **documented and reproduced by a command**, not papered
  over with a disabled option-ROM path: the trigger is DUET binding
  `BiosVideo` to a PCI VGA, not an option-ROM switch that could be turned off.
  Removing `BiosVideoThunkDxe` from the FV would also remove the only
  `GraphicsOutput` provider on a PCI-VGA machine; our boot menu does not need it
  (its graphics come from the driver's own VBE thunk), but that is a DUET
  rebuild and is not done in this round.
* **Proposed fix for the next round** (DUET, one hunk, not applied here because
  the FV rebuild is out of scope for this host session): in
  `DuetPkg/BiosVideoThunkDxe/LegacyBiosThunk.c::InitializeBiosIntCaller` (or
  before each `AsmThunk16`), initialise the word the 16-bit handler's `IRET`
  will pop as `EFLAGS`:
  `*(UINT16 *)((UINT8 *)ThunkContext->RealModeBuffer +
  ThunkContext->RealModeBufferSize - sizeof (UINT16)) = 0x0202;` (or zero --
  anything with `TF=0`).  Verify by booting the release image with
  `slot1=pcivga`: it must reach `SSE42HV-BOOTMENU: begin`.  A belt-and-braces
  second hunk is to clear `TF|NT` in `ThunkRegSet.E.EFLAGS` and re-check.

## 6. Reproducing it

```powershell
# menu: the release gate's own configuration (Bochs' default is PCI on,\n# VGA on the ISA adapter).  --pci writes the same shape out explicitly:
python hw\release\probe_bootusb.py --bochs hw\bochs\bochs-3.1-usb-uhci-ehci-ohci.exe `
  --bios <bochs>\bios\SeaBIOS\bios.bin-1.16.0 --bios-addr 0xfffc0000 `
  --vgarom <bochs>\bios\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin `
  --image out\Sse42Hv_BootUSB.img --mode ata --out-dir out\probe --tag isa `
  --pci "pci: enabled=1, chipset=i440fx" `
  --require "SSE42HV-BOOTMENU: begin"

# the fault (same command, one different line):
  --pci "pci: enabled=1, chipset=i440fx, slot1=pcivga"
# -> the probe FAILs with "no SSE42HV-BOOTMENU marker"; bochs_<tag>.log carries
#    "3rd (13) exception" and the frame quoted in section 1.
```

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

Consistency check: the USB/EHCI hypothesis predicts a **hung** BDS: the banner
stays on screen indefinitely and nothing resets.  The PCI-VGA hypothesis
predicts a **reset loop**: the machine re-posts and the banner appears again
(and disappears again) every boot.

**The single observation that discriminates them**: a **COM1 capture across the
BDS point**.  The shipped DUET prints its debug stream (`Enter DUET Loader...`,
`WELCOME TO EFI WORLD!`, the `Loading driver`/`InstallProtocolInterface` lines)
to COM1.  If the PCI-VGA fault is what happens on the board, the stream
**restarts from `Enter DUET Loader...`** after the last `InstallProtocolInterface`
of `BiosVideo` (a reset), over and over.  If the USB/EHCI theory is right, the
stream simply **stops** at BDS and never restarts.  A POST-card/`0xE9`-style
observation is weaker here: the triple fault resets the machine through the
chipset, so the POST codes after the reset belong to the firmware's next POST,
not to DUET.

## 8. What remains untested

* **The board itself** -- no board is attached to any rig; the board's IGD VGA
  BIOS was not observed.  Whether its `INT 10h` handler returns with a `TF`-set
  `EFLAGS` is unknown; the mechanism only says it would be fatal if it does.
* **The fix** -- the one-hunk `EFLAGS` initialisation is proposed, not built and
  not measured.  No DUET patch was added to `hw/duet/patches/` because the FV
  rebuild (Python 2.7 / GenFds / VS2019) was not run in this session and an
  unverified patch in the series would be worse than a proposal.
* **The GDT/IDT bytes at the fault** -- see the caveat in section 3.
* **A board serial line** -- the discriminating observation requires a COM1
  header on the board; if the board has none, the reset-vs-hang distinction has
  to be made visually (does the POST screen come back?).
