# The enable-virtualization flow: three branches, one verified NVRAM bit

**Status:** implemented and host-tested.  The full twelve-patch Bochs build
now carries the ICH7 SPI controller and the `IA32_FEATURE_CONTROL` POST model,
and the ICH7 controller + the unmodified `VtxReadRom()` agree byte-for-byte in
the raw and reader arms.  The end-to-end menu flow is still blocked before the
menu when a PCI SPI controller is instantiated in the emulator; section 6 says
exactly where.  No board has run it yet, and nothing in this feature has written
a real CMOS byte.

This page is the contract for the boot manager's `[V]` flow.  The pure code is
`hw/release/bootmenu/Sse42HvVtxEnable.c`; the UEFI adapter is the "enable
virtualization flow" section of `hw/release/bootmenu/Sse42HvBootMenu.c`; the
host test is `tools/bios/test_vtx_enable.py`.

---

## 0. Why three branches, and why this order

The user's assumption is the right default: *the hypervisor enables the
feature itself if the firmware did not lock it out.*  Sending someone to a BIOS
screen for a bit that software may set is a support call, not a security
boundary.  So the decision tree is ordered:

| # | condition | outcome | who acts |
|---|---|---|---|
| A | CPU has the feature **and** the firmware did **not** lock it | **self-enable** in the driver, no user interaction, no reboot | `DxeMain.c` CPU gate (Intel: write `IA32_FEATURE_CONTROL=VMXON-outside-SMX\|LOCK`, read back; AMD: clear `VM_CR.SVMDIS`, read back, set `EFER.SVME`, read back) |
| B | CPU has the feature **and** the firmware **locked** it | read the ROM, derive the NVRAM bit, explain, confirm, write one bit + checksum, cold reset, report | the boot manager `[V]` flow |
| C | CPU lacks the feature | say so; no firmware change can help | the boot manager, read-only |

The order matters: an inactive hypervisor is checked **first**, so this flow
never becomes an alternate boot path, and a feature the firmware left unlocked
never produces an offer.

The three outcomes of the ROM read are kept distinct too:

* **derived bit** → the offer (branch B);
* **`NO_GATE`** → "this BIOS does not lock the feature; no NVRAM change is
  needed" (on AMD that is actionable: software can enable SVM itself);
* **refusal** → show the reason, offer nothing, and say what would be needed
  (a BIOS update or a manual setting).

## 1. What the driver reports (branch A)

`DxeMain.c` now logs one of three distinct outcomes before VMXON/VMRUN:

```
CPU gate: VT-x already enabled by firmware: IA32_FEATURE_CONTROL=0x5 ...
CPU gate: VT-x SELF-ENABLED: IA32_FEATURE_CONTROL 0x0 -> 0x5 ... read back and verified
CPU gate: REFUSE - IA32_FEATURE_CONTROL=0x... is locked with VMXON-outside-SMX clear
```

The Intel self-enable preserves the read value, sets `VMXON-outside-SMX` and
`LOCK`, and **requires the read-back to show both bits**; a write that does not
stick is refused at the CPU gate, not discovered later as an anonymous VMXON
failure.  `VmxSupported()` keeps the same sequence per CPU as a last line of
defence and now verifies it too.  The AMD half is `SvmSelfEnableVmcr()`: it
settles for `SVMDIS=0` ("already on"), refuses `LOCK=1` ("firmware-only"), and
only clears `SVMDIS` when the firmware left it writable **and** this build
could use SVM (`SSE42HV_SVM_BACKEND` or `SSE42HV_SVM_LAUNCH`); otherwise it
reports `UNLOCKABLE` without changing a machine it will refuse anyway.

A failure after a successful self-enable is named by its later stage
(`VmxEnable`, `VmxOn`, `SvmLaunch`), never folded back into "CPU gate".

## 2. The decision (branch B)

`VtxEnableDecide()` is pure: it consumes the CPU facts, the analyser result
and a 256-byte CMOS image, and reads no device.  Its outputs are one decision
value plus the derived target, the checksums, the verified sums and the plan.

| CPU / firmware state | decision | user text (short form) |
|---|---|---|
| hypervisor active | `HYPERVISOR_ACTIVE` | no flow; the gate is satisfied |
| feature bit clear | `NO_CAPABILITY` | "This CPU has no hardware virtualization." |
| Intel `FC` has `VMXON` set | `ALREADY_ENABLED` | "The firmware already enabled virtualization - no BIOS change is needed." |
| Intel `FC.LOCK=0` | `NOT_LOCKED` | "Virtualization is not locked off - no BIOS change is needed." |
| AMD `SVMDIS=0` | `ALREADY_ENABLED` | same |
| AMD `SVMDIS=1 LOCK=0` | `NOT_LOCKED` | same; the driver clears it when it has a backend |
| AMD ROM never writes `VM_CR` | `NO_GATE` | "This BIOS does not lock the feature - no NVRAM change is needed." |
| locked, ROM refused | `REFUSED` + reason | "No change is offered for this firmware." + the analyser reason |
| locked, checksum mismatch | `REFUSED` (checksum) | computed vs stored values, "nothing was written" |
| locked, valid-RAM bit clear | `REFUSED` (battery) | "the battery may be failing ... no write" |
| locked, bit already set | `ALREADY_ATTEMPTED` | "the firmware reverted the change ... the offer is not repeated" |
| locked, derived + verified | `OFFER` | the paragraph in section 3 |

The offer paragraph is built from the **derived** values (byte, bit, mask,
checksum storage, computed sum, old/new bytes), never a generic sentence.
The required wording is present verbatim:

> This firmware has locked virtualization off. The CPU supports it. The
> setting is one bit in the board's NVRAM (CMOS 0xAA bit 7). After this change
> the system will reboot, and hopefully virtualization will be enabled. This
> is best-effort: if the firmware rejects the change it will load its defaults
> and the setting will revert - no harm to your data.

The parenthesised target and the checksum sentence come from the analysis; the
`[V]` screen, `[D]` page and COM1 log all show the same string.

## 3. Verify before write (the P0 gate)

`docs/CMOS_TOGGLE_DESIGN.md` section 4.1 is implemented literally:

1. **Dump** the whole 256-byte logical CMOS to
   `\SSE42HV\CMOS_<date>_<time>.BIN` on the boot medium, with a `.TXT` sidecar
   naming the CPU, the derived target, the old/new bytes and the sums.  This
   happens before the first write, always.
2. **Recompute** every derived checksum over the **unmodified** bytes and
   require `stored == computed`.  The module supports the analyser's checksum
   records generically (AMI `0x3E/0x3F` with its exclusion table, AMI
   `0x2E/0x2F`, the Award loop window), so a byte outside coverage is the
   Award/Dell case: the existing sums are still verified, and only the data
   bit is written.
3. **Re-read** the target and checksum bytes immediately before writing and
   confirm they still hold the dry-run values; a change is a refusal, not a
   retry.
4. **Dry-run plan**, printed and logged: `byte 0xAA 0x2D -> 0xAD`, then
   `0x3E/0x3F -> 0x3AC0`, data byte first.
5. **Explicit confirmation** that names the medium, the board's core/BIOS
   version, the byte and the bit: `[Y]` writes, `[Esc]` cancels.
6. **Write** exactly those bytes, read each back, re-read the whole image and
   re-verify the checksums.  A mismatch restores the old bytes from the plan
   and reports failure.
7. **Cold reset** (`EfiResetCold`), never a warm reset: the setup help text
   says a full reset is required and a warm reset can leave the MSR as it was.
8. **After the reboot**, the menu re-reads the MSR and states what happened.
   The attempt marker `\SSE42HV\VTX_ATTEMPT.TXT` makes the report unambiguous:
   active → "the NVRAM change took effect"; bit set but still locked → "the
   firmware reverted the change - this NVRAM does not accept it this way";
   bit cleared again → "the firmware cleared the bit and reloaded defaults".
   A previous attempt **suppresses** the offer so the menu cannot loop.

The flow is read-only until step 5: the decision, the ROM read, the analysis
and the CMOS reads all happen at boot; only `[Y]` reaches the writer.  The
`[V]` key is the only way in; no timeout and no boot path can trigger it.

## 4. The Bochs model (what was missing, what was added, how far it got)

Bochs models the CMOS write: ports `0x70/0x71` and the extended bank
`0x72/0x73`, plus `cmosimage:` for a persistent 256-byte NVRAM file.  It did
**not** model the only state in which an offer exists: its
`allowVmxForFirmware()` unconditionally sets `IA32_FEATURE_CONTROL=0x5`.  Bochs
patch **0012** (`hw/bochs/patches/0012-feature-control-post-model.patch`) adds
the env-gated POST model in `cpu/init.cc` and `cpu/msr.cc`:

| `BX_FEATURE_CONTROL` | `IA32_FEATURE_CONTROL` | what it models |
|---|---|---|
| unset (every existing arm) | `0x5` | unchanged firmware behaviour |
| `locked` | `0x1` (LOCK, no VMXON) | the locked-off state → the offer |
| `unlocked` | `0x0` | the driver's self-enable (branch A) executes and is read back |

The ICH7 SPI model (patch 0009) supplies the ROM: `BX_ICH7_SPI=1` and
`BX_ICH7_SPI_FLASH=<1 MiB AMI/Award-marked fixture>` make rung 0 refuse
(SeaBIOS has no AMI marker at its top) and rung 1 read the synthetic image.

**Measured with the full twelve-patch build** (local MSVC x64:
`baseline 8012eb41a + 0001-0012`, `BX_SUPPORT_VMX=2`, `BX_SUPPORT_SVM=0`; the
series applied with `git apply`, 0010 after 0009, no conflict):

* **controller arm** (`hw/bochs/spi_probe.py --mode raw`): the emulated ICH7
  controller returns the 262144-byte SeaBIOS image byte-for-byte
  (`sha256 1f85b9…7167`), with `rcba=0xfed1c000`, `spibar=0xfed1f020`, the
  relocation check, the read-only PAGE PROGRAM refusal and the range refusal;
* **reader arm** (`--mode reader`): the **unmodified** `VtxReadRom()` runs its
  own ladder inside the guest, reaches **rung 1** (`size=0x100000`,
  `cycles=0x4001`, `vendor=8086 device=27b8`) and its 1 MiB dump is
  byte-identical to the synthetic AMI flash
  (`sha256 41fc06…fdddf`).  The gap named in the previous log ("the local tree
  has no ICH7 model") is closed at the controller level;
* **what the full menu did not do:** with `BX_ICH7_SPI=1` (and equally with
  `BX_AMD_SPI=1`) the release image boots SeaBIOS and DUET but stalls before
  the first `SSE42HV-BOOTMENU: begin` line; the last device log is
  `com1: FIFO enabled` / `ELCR2 = 0x00`.  A no-SPI control of the same image
  also did not reach the menu in 180 s; the SPI runs stall at ~26.5e9 ticks,
  and a fresh no-SPI image reached ~41e9 in a 240 s warm-up run, also without a
  menu.  Attempts with 64/128/256-byte `cmosimage`, a seeded-CMOS
  variant, 2–4 G instructions/s and a stock `OVMF.fd` all stopped before the
  menu.  This is an emulator/firmware-boot interaction, not a menu-code
  failure: the old pre-0009 log in `docs/logs/vtx-enable-bochs.txt` reached the
  menu on the same image format, and the host test still passes.  The exact
  provenance and evidence are in `docs/logs/vtx-enable-bochs-12patch.txt`.

### The confirm path's TOCTOU guard

The pre-existing "target bytes unchanged since dry run" loop compared
`Fresh[]` with `Again.Plan.Old[]`, but `Again` had just been rebuilt from
`Fresh`, so it could never fire.  The shipped confirm path now compares the
re-decided plan with the boot-time dry-run plan — data byte **and both
checksum bytes** — and refuses if any index/old/new value differs.  The
test-only autotest gained mode 3 (mutate the target and recompute its checksum
after the dry run: the plan comparison must refuse) and mode 4 (drop the first
checksum write: the read-back must fail and the restore must put the original
bytes back), plus full 256-byte before/after CMOS logging in every mode.
These modes are compiled only into the `-DSSE42HV_BOOTMENU_VTX_AUTOTEST`
build; the Bochs arm that would drive them is the one section 6 says is not
green.

## 5. The host test

`python tools/bios/test_vtx_enable.py` compiles the firmware module and the
real analyser unchanged, with a synthetic AMI image from
`tools/bios/mk_vtx_fixture.py` and a CMOS array behind the same
`VTX_ENABLE_CMOS_IO` the firmware implements over IoLib.  It asserts:

* the decision order (active > no capability > not locked > locked > offer);
* the derived target on a real fixture (extended `0x2A`, bit 7, mask `0x80`,
  two checksums, the covering one verified);
* `NO_GATE`, analyser refusal, checksum mismatch, battery, already-attempted;
* the plan is one bit plus the covered checksum bytes, data byte first, and
  the delta agrees with a full recomputation;
* the injected write path reads back and re-verifies;
* the text names the derived byte and contains the required sentence.

CI runs this in the `vtx-enable-flow` job (`verify.yml`).  The real eleven AMI
and two Award images are a local acceptance run, like the analyser's.

## 6. What is not proven

* **The end-to-end happy path in Bochs.**  The twelve-patch build now has the
  ICH7 controller (section 4 proves the reader over it byte-for-byte), but the
  DUET/SeaBIOS boot stalls before the boot menu once a PCI SPI controller is
  instantiated, so the offer → `[V]`/`[Y]` → write → cold reset → next-boot
  report sequence has **not** run end to end in emulation.  The host test
  proves the pure decision/plan/write logic and the raw/reader arms prove the
  controller and the reader; the adapter path (CMOS ports, dump, reset,
  attempt marker) is still unproven in the emulator.  That is the honest
  blocker to clear before the board run, not a reason to skip the tests.
* **Real NVRAM.**  No board has been written.  P0 makes the first board run
  safe, not proven.
* **Real flash.**  `VtxReadRom()` first executes on silicon in the board run;
  Bochs' ICH7 model is a model, not the chipset.
* **AMD in Bochs.**  The pinned Bochs is built with `BX_SUPPORT_SVM=0` and does
  not model `VM_CR`; the AMD self-enable is host-tested (decision and
  read-back logic) and awaits the SVM KAT gate.
* **The post-reboot "enabled" case in one Bochs process.**  Bochs' CMOS
  persists across an in-guest cold reset, but the FEATURE_CONTROL model is
  env-gated per process, so the intended arm is boot 1 with `=locked` (write +
  reset + "reverted" report) and a second boot with the `0x5`-equivalent state
  to show the "took effect" branch.  Neither has been observed yet because of
  the boot blocker above.
* **SHA-256 of the dump.**  The dump is written whole and named; the sidecar
  records the verified 16-bit sums, not a SHA-256 (the boot manager has no
  hash library).  The dump itself is the recovery image.

## 7. Evidence

| what | where |
|---|---|
| decision/plan/text host test | `tools/bios/test_vtx_enable.py` (CI job `vtx-enable-flow`) |
| the ICH7 controller, byte-for-byte | `hw/bochs/spi_probe.py --mode raw` (`boot-spi`) |
| the unmodified `VtxReadRom()` over ICH7, byte-for-byte | `hw/bochs/spi_probe.py --mode reader` (`boot-spi`) |
| the twelve-patch build and the boot blocker | `docs/logs/vtx-enable-bochs-12patch.txt` |
| the earlier menu log (pre-0009 tree) | `docs/logs/vtx-enable-bochs.txt` |
| the driver's self-enable log lines | `docs/logs/` (Bochs `BX_FEATURE_CONTROL=unlocked`) |
| the full flow in Bochs | **not green**; the `bootmenu-vtx` arm is not committed until it is |
| the design it implements | `docs/CMOS_TOGGLE_DESIGN.md`, `docs/ROM_SELF_ANALYSIS.md`, `docs/VTX_ROM_ANALYSER.md` |
