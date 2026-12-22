# The enable-virtualization flow: three branches, one verified NVRAM bit

**Status:** implemented, host-tested, and exercised end to end in Bochs.  The
full eighteen-patch Bochs build carries the ICH7 SPI controller, the
`IA32_FEATURE_CONTROL` POST model, the NVRAM persistence model and the
`usbswap` idle-queue fix; the ICH7
controller + the unmodified `VtxReadRom()` agree byte-for-byte in the raw and
reader arms, and the `bootmenu-vtx` arm now drives offer -> verify -> write ->
cold reset -> next-boot report in both directions (section 4 and
`docs/logs/vtx-enable-bochs-local.txt`).  No board has run it yet, and nothing
in this feature has written a real CMOS byte.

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
| A | CPU has the feature **and** the firmware did **not** lock it | **self-enable** in the driver, no user interaction, no reboot | `hw/platform/DxeMain.c` CPU gate (Intel: write `IA32_FEATURE_CONTROL=VMXON-outside-SMX\|LOCK`, read back; AMD: clear `VM_CR.SVMDIS`, read back, set `EFER.SVME`, read back) |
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

`hw/platform/DxeMain.c` now logs one of three distinct outcomes before VMXON/VMRUN:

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
only clears `SVMDIS` when the firmware left it writable and the image contains
the AMD-V back-end (compiled in unconditionally in every build);
otherwise it reports `UNLOCKABLE` without changing a machine it will refuse
anyway.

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

**NVRAM persistence (patch 0013).**  The flow needs the written CMOS to
survive the reset and be readable by the next process.  Bochs'
`cmosimage:` option cannot do it here: enabling it changes the memory map
DUET's boot depends on (measured: 4 EFI memory descriptors instead of 6, then
`Fail to load DUET images! System hang!`), and it only writes the file from
the destructor, which a killed emulator never runs.  Patch **0013**
(`hw/bochs/patches/0013-cmos-nvram-persistence.patch`) adds two env-gated
variables instead:

| variable | effect |
|---|---|
| `BX_CMOS_SEED=<path>` | after the normal CMOS init, overlay the first 256 bytes of that file, adopt its status-register modes, refresh the clock, and register the extended bank at 0x72/0x73 |
| `BX_CMOS_SAVE=<path>` | after every guest write to 0x70..0x73, write the 256-byte array to that file |

The extended-bank registration matters on its own: stock Bochs registers
0x72/0x73 only for a 256-byte `cmosimage`, so without patch 0013 the logical
bytes 0x80..0xFF this flow addresses read 0xFF.

**Measured with the then-current thirteen-patch build** (local MSVC x64:
`baseline 8012eb41a + 0001-0013`, `BX_SUPPORT_VMX=2`, `BX_SUPPORT_SVM=0`; the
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
* **the menu with the controller present:** the exact `bootmenu-pcivga`
  bochsrc (`probe_bootusb.py`, `--pci slot1=pcivga`, `--ips 1000000000`,
  600 s/300 s deadlines) reaches `SSE42HV-BOOTMENU: begin` in **135.1 s with**
  `BX_ICH7_SPI=1` and **137.8 s without** it, so the extra PCI function does
  not perturb this boot.  The previous round's stall came from a different
  bochsrc and/or `cmosimage` (measured separately: `cmosimage` breaks the DUET
  boot as above; a seed built from synthetic filler instead of the live NVRAM
  stalls SeaBIOS at tick 39,259,570);
* **the happy path (autotest mode 1):** `BX_FEATURE_CONTROL=locked` + the SPI
  flash: decision `OFFER`, ROM read rung 1 (`cmos=0xAA bit=7 mask=0x80`,
  `sum=0x05D2 verified=1`), `sums=2 verified=1 covered=1 plan=3`, plan
  `0xAA 0x00→0x80, sum 0x0053→0x00D3`; the write, read-back and cold reset
  happen, and the next boot reports `reverted` while
  `ALREADY_ATTEMPTED` refuses to write.  Byte evidence: `before`→`after-write`
  differs in exactly `0xAA 0x00→0x80` and `0x3F 0x53→0xD3`;
* **the next-boot report `took effect`:** a **second process** seeded with the
  persisted CMOS and the attempt record, with the default
  `IA32_FEATURE_CONTROL=0x5`: the driver is `ACTIVE` and the menu reports
  `virtualization: the NVRAM change took effect - hypervisor ACTIVE`;
* **refusals:** checksum mismatch, `ALREADY_ATTEMPTED` and the operator
  declining each leave bytes 0x10..0xFF identical (zero writes); the fixed
  plan-vs-dry-run comparison refuses a target mutated after the dry run; and a
  dropped checksum write fails the read-back and restores the original bytes.

Full run numbers and exact lines: `docs/logs/vtx-enable-bochs-local.txt`.
The previous round's provenance (the controller/reader arms) is in
`docs/logs/vtx-enable-bochs-12patch.txt`.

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
build; the CI `bootmenu-vtx` arm drives them and is green.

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

* **The end-to-end flow is proven only in the emulator, and the emulator is a
  model.**  The `bootmenu-vtx` arm now runs offer → verify → write → read-back
  → cold reset → next-boot report, both report branches and every refusal path
  (section 4, `docs/logs/vtx-enable-bochs-local.txt`).  What is still not
  proven is that the *board's* firmware accepts the bit: the synthetic flash is
  not vendor firmware, the ICH7 controller is a model, and no ROM is
  committed.  The adapter path is exercised, not silicon.
* **Real NVRAM.**  No board has been written.  P0 makes the first board run
  safe, not proven.
* **Real flash.**  `VtxReadRom()` first executes on silicon in the board run;
  Bochs' ICH7 model is a model, not the chipset.
* **AMD in Bochs.**  The pinned Bochs is built with `BX_SUPPORT_SVM=0` and does
  not model `VM_CR`; the AMD self-enable is host-tested (decision and
  read-back logic) and awaits the SVM KAT gate.
* **The report's "took effect" branch in one process.**  `BX_FEATURE_CONTROL`
  is env-gated per process, so boot 2 in the same process still sees the
  locked state and reports `reverted`.  `took effect` is the **second
  process** seeded with the persisted CMOS and the attempt record, with the
  default `0x5` state - which is what a board whose setup bit took effect
  hands the firmware.  Both branches are observed; neither is one process.
* **SHA-256 of the dump.**  The dump is written whole and named; the sidecar
  records the verified 16-bit sums, not a SHA-256 (the boot manager has no
  hash library).  The dump itself is the recovery image.

## 7. Evidence

## History notes

* The `bootmenu-vtx` arm's autotest run was green at commit `240d005`
  (run `48290850820`, job `148278215299`).

## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-14 | 0b7393b | hw/bochs: patch 0018 - the virtio-gpu 2D device (viogpudo binding + D3/S3) |
| 2026-12-12 | 3a757f0 | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | 97dac2c | docs: the Bochs series is seventeen patches everywhere, and NVMe is proved in the model |
| 2026-12-12 | c1899dc | docs: close the matrix contradictions; add the installer operator rig |
| 2026-12-09 | c126c0b | feat(svm): phase 5b - the IOPM at every CPL, the I/O exit proved, and the next blocker |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-09 | 72422a1 | feat(vtx): reach the menu with the ICH7 SPI controller and drive the enable flow |
| 2026-12-09 | ab84e50 | docs(vtx): correct the no-SPI control observation in the Bochs log |
| 2026-12-09 | f8bfa43 | fix(bootmenu): compare the confirm plan with the dry run; add VTX autotest modes |
| 2026-12-09 | 51696bd | feat(bootmenu,driver): self-enable virtualization, and the verified NVRAM fallback |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
