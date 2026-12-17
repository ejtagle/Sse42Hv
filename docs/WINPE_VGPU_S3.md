# WinPE, S3 and the virtio-gpu "Graphics" blocker (measured 2026-12-16)

**Question:** does a D3-capable virtio-gpu display clear the *"An internal system
component has disabled this standby state. Graphics"* blocker that WinPE 10.0.26100.1
reports (measured in [WINPE_S3.md](WINPE_S3.md))?

**Result in one line:** the ladder runs and the guest writes its own journal, but
**the question is still unanswered**: the vendor driver (`viogpudo`) never bound
(the guest enumerated the device as `SUBSYS_1AF41100`, while `viogpudo.inf`
requires `SUBSYS_11001AF4`), so the D3-capable display was never the bound
display; `powercfg /a` still reports S3 unavailable and `SetSuspendState`
returned **rc=0 without sleeping** (no `SLP_EN` write, no suspend, no reset).
The "Graphics" blocker is unchanged and the "no display driver" state is now
measured alongside it.

The verdict is classified **from the guest's own output** - the journal the
guest writes to its disk and its screen echo - never from the Bochs log alone.
**All of this is Bochs 3.1 emulation** (`core2_penryn_t9600`, patch 0018): no
real GPU and no Windows silicon.

## 0. Verdict

Measured in CI run **49842423562** (commit `3fcf210`, WinPE S3 / VT-x cell -
then still the merged 2-CPU VT-x cell; artifacts in
`tmp\winpe-artifacts\49842423562\extracted\run\`: `vgpu-s3-journal.txt`,
`console_vtx2.png`, `com2_vtx2.out`, `assertion_vtx2.txt`,
`vgpu-driver-list.txt`, `bochsrc_vtx2.txt`).  The same run's AMD-V cell failed
before the ladder; see [SVM_IDENTITY_MAP_PDPT.md](SVM_IDENTITY_MAP_PDPT.md).

| field | value |
|---|---|
| verdict class | **(c) NO CHANGE** - the S3 blocker persists; the D3-capable display hypothesis remains **untested** because `viogpudo` did not bind |
| `powercfg /a` S3 line | `Standby (S3)` / `Windows Preinstallation Environment does not support this standby state.` / `An internal system component has disabled this standby state.` / `Graphics` - full output in §3 |
| viogpudo bound? | **no.** `viogpudo.sys ABSENT`; no `viogpudo` service key; `pnputil /enum-devices /class Display` -> `No devices were found on the system.`; `oem0.inf`/`viogpudo.inf` is present in the driver store (`vgpu-driver-list.txt`) but not bound to the device |
| subsystem ID the device presented | **`SUBSYS_1AF41100`** (`PCI\VEN_1AF4&DEV_1050&SUBSYS_1AF41100&REV_01`), while `viogpudo.inf`'s only hardware ID is `PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01` - the two 16-bit fields appear swapped (§6 finding) |
| device state | `3D Video Controller`, Problem Code **28** (`CM_PROB_FAILED_INSTALL`), Problem Status `0xC0000490` |
| did the machine sleep? | **no.** `SetSuspendState` returned rc=0; the only PM1a writes are `OUT 0xB004 <- 0x0` and `OUT 0xB004 <- 0x1`, both `SLP_TYP=0 S3=0 S5=0`, `SLP_EN` clear, `class=0`; Bochs shows no suspend-to-RAM and no reset |
| resume | n/a (nothing slept) |
| CI run | 49842423562 (VT-x cell of that run); **49913034330** is the first gated run of both cells: VT-x passes all five stages (incl. the five-marker journal), the **AMD-V** cell is red at stages 4-5 (the Windows kernel triple-faults before the console; `SVM identity map: PASS` and EBS are reached) |
| first run with the stage-5 S3 gate | **49913034330** (commit `dc623d3`, 2026-12-16): VT-x PASS, AMD-V FAIL at console/S3 ladder - run 49842423562 predates `-RequireS3` |

**What the run does prove about the ladder** (guest's own journal, read back out
of `winpe.img`): the patch-0018 device is seen by the guest, `powercfg`,
`pnputil` and `rundll32` are present, `powercfg /a` and the device probes ran,
the pre-sleep journal copy reached the disk, `VGPU-BEFORE-SLEEP` was written,
`SetSuspendState 0,1,0` was **called and returned rc=0**, `VGPU-AFTER-SLEEP
rc=0` and `VGPU-LADDER-DONE` were written, and the post-sleep journal copy
reached the disk.  The screen capture shows the same sequence
(`VGPU-S3-BEFORE` -> `[diag] sleep returned rc=0` -> `VGPU-S3-AFTER rc=0`).

**What it does not prove:** that WinPE can sleep or resume, that a bound
D3-capable display would clear the "Graphics" entry, or anything about
hardware.  The actual S3 cycle (`SLP_EN` trap -> package reset -> resume ->
`S3-OK`) is proved by the Linux arms `boot-linux-s3` / `boot-linux-amd-s3` and
the synthetic `boot-ovmf-s3` arm; see `CI.md` "The four-cell S3 matrix
(2026-12-16)" and `WINPE_S3.md`.

## 1. The two things this arm changes, and the one it does not

### 1.1 The device (patch 0018) - the subsystem ID

`hw/bochs/patches/0018-virtio-gpu-2d-device.patch` writes the PCI **subsystem**
identity after `init_pci_conf()`:

```
pci_conf[0x2C] = 0x00;   // subsystem ID 0x1100 (lo)
pci_conf[0x2D] = 0x11;   // subsystem ID 0x1100 (hi)
pci_conf[0x2E] = 0xF4;   // subsystem vendor 0x1AF4 (lo)
pci_conf[0x2F] = 0x1A;   // subsystem vendor 0x1AF4 (hi)
```

with the intent that the device presents `VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`.
Why the subsystem ID is mandatory, not cosmetic:

* **Correction to the pre-flight premise.** The earlier plan assumed the vendor INF
  carries a generic `PCI\VEN_1AF4&DEV_1050` fallback it could match without a
  subsystem ID.  **It does not.**  All sixteen `viogpudo.inf` files in virtio-win
  0.1.266 carry exactly one hardware ID
  (`H:\viogpudo\w10\amd64\viogpudo.inf` line 37):
  `%VioGpuDod.DeviceDesc% = VioGpuDod_Inst, PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`.
  Without a matching subsystem ID the device reads as `SUBSYS_00000000` (or, as
  measured, as the wrong pair) and **nothing binds** - the driver would never
  install, so the S3 question could not even be asked.
* `init_pci_conf()` memsets config space to 0 and fills only vid/did/rev/class/
  header/irq, so the subsystem bytes would be zero.
* QEMU reserves subsystem **0x1100 / vendor 0x1AF4** for its emulated virtio devices
  (docs/specs/pci-ids.rst: *"The 1100 device ID is used as PCI Subsystem ID for
  existing hardware devices emulated by qemu"*), and a real Windows host enumerates
  virtio-gpu as `SUBSYS_11001AF4`.  This mirrors that convention so the **unmodified**
  vendor driver binds.
* The device self-registers at PCI **device 5 func 0 bus 0** (`BX_PCI_DEVICE(5,0)`;
  the i440FX slot map puts physical slot 5 there) when `BX_VIRTIO_GPU=1`; no
  `bochsrc` slot entry is needed.  The env gate keeps every other cell untouched.

**Measured correction (2026-12-16).**  The guest did **not** enumerate
`SUBSYS_11001AF4`; it enumerated `PCI\VEN_1AF4&DEV_1050&SUBSYS_1AF41100&REV_01`
(journal `pnputil /enum-devices /problem` and the `Enum\PCI\...` key search).
Read as `<subsys device><subsys vendor>`, that is device `0x1AF4` / vendor
`0x1100` - the two 16-bit fields appear **swapped** relative to the intent
above (the `0x2C`/`0x2E` bytes).  The INF's hardware ID therefore does not
match and the driver does not bind.  **This is recorded as a finding and
follow-up; `hw/` was not edited by this documentation change.**  The earlier
claim in this section that "the device presents `SUBSYS_11001AF4`" was the
intent, not a measurement; the measurement is `SUBSYS_1AF41100`.

The edit is device-side only.  **The INF is not touched** - editing it would
invalidate the `.cat` signature and Windows would refuse the driver.  The driver is
injected verbatim with its catalog intact.

### 1.2 The driver (virtio-win 0.1.266, verbatim)

The arm downloads the kubevirt-pinned virtio-win ISO
(`https://storage.googleapis.com/builddeps/57b0f6dc…`, sha256
`57B0F6DC8DC92DC2AE8621F8B1BFBD8A873DE9BEDC788C4C4B305EA28ACC77CD`, 690.9 MB) **in
the job only**, verifies the sha256, mounts it read-only, and `dism /Add-Driver`
the `viogpudo\w10\amd64` folder into `boot.wim` **without editing the INF**.  The
ISO, the injected WIM and the disk image live under `_winpe\` and are never
committed or uploaded (the licence-boundary step rejects `*.iso/*.wim/*.img`).

Measured: the driver package is in the running system's driver store
(`vgpu-driver-list.txt`: `oem0.inf` / `viogpudo.inf`, Class `Display`, Red Hat
0.1.266, version `100.100.104.26600`), but the device is not bound to it
(above).

### 1.3 What this arm does NOT change

It does not change the firmware.  In particular `PcdSse42HvS3WakeChainPorts`
defaults **FALSE** and `prepare-winpe-firmware.ps1` does not set it, so on this
WinPE firmware a real SLP_EN sleep reaches Bochs as a **cold reset** (the
waking-vector ports 0x4FA–0x4FD are never published).  A firmware change is
forbidden by the task.  **A cold-reset line in the Bochs log is therefore EXPECTED
rig behaviour and is not a verdict failure** - the verdict comes from the guest's
own `powercfg /a` + the journal, not from whether Bochs reports a warm resume.
No cold reset occurred in the measured run because no `SLP_EN` was written.

## 2. The ladder the guest runs (gated on the device)

`startnet.cmd` (in the shared boot.wim) gains a ladder that is **gated on the
virtio-gpu device being present** - only the two WinPE S3 cells' guests see a
`VEN_1AF4` PCI device, so every other cell's guest takes the original marker ->
`wpeinit` -> `cmd.exe` path untouched.  The gate retries the `Enum\PCI` scan for
~45 s (in case `wpeinit` has not finished enumerating PnP yet) and
substring-matches `VEN_1AF4` (no `/e` - the instance key is
`VEN_1AF4&DEV_1050&…`, not exactly `VEN_1AF4`).

When the device is present the guest:

1. writes `… VGPU-LADDER-START` to the journal (`C:\vgpu-s3-journal.txt`) and
   COM2; the tool probe at `[startnet] enter` echoed `powercfg PRESENT`,
   `pnputil PRESENT`, `rundll32 PRESENT` in the measured run;
2. runs `powercfg /a`, `pnputil /enum-devices /class Display`,
   `pnputil /enum-devices /problem`, reads the display-class registry state and
   checks for `viogpudo.sys` / its service key;
3. **copies the journal to every lettered volume BEFORE the sleep attempt** (if
   `SetSuspendState` hangs - a real possibility in an S3 test - the end-of-ladder
   copy never runs, so the powercfg evidence must already be on disk);
4. writes `… VGPU-BEFORE-SLEEP`, prints `… VGPU-S3-BEFORE` and writes
   `VGPU-S3-BEFORE.TXT` to every lettered volume;
5. runs `rundll32 powrprof.dll,SetSuspendState 0,1,0` and records the rc;
6. writes `… VGPU-AFTER-SLEEP rc=<n>` and `… VGPU-LADDER-DONE` to the journal,
   prints `… VGPU-S3-AFTER rc=<n>`, writes `VGPU-S3-AFTER.TXT` and
   `VGPU-LADDER-DONE.TXT`, copies the journal again, and echoes
   `… VGPU-LADDER-DONE` to COM2.

The host reads the journal **back out of the disk image bytes** (the guest copies it
to every lettered volume; the host scans `winpe.img` for `=== powercfg /a ===` and
reads a 64 KiB window from the anchor).  This is the guest's own output - the
verdict source.  The read-back window also contains NUL padding and FAT
directory/file residue, so `VGPU-S3-BEFORE` / `VGPU-S3-AFTER rc=0` appear in the
raw file without being journal rows; the journal proper ends at
`VGPU-LADDER-DONE`.

## 3. The measured guest output

### 3.1 `powercfg /a` (verbatim from the journal)

```
The following sleep states are not available on this system:
    Standby (S1)
	The system firmware does not support this standby state.
	Windows Preinstallation Environment does not support this standby state.
	An internal system component has disabled this standby state.
		Graphics

    Standby (S2)
	The system firmware does not support this standby state.
	Windows Preinstallation Environment does not support this standby state.
	An internal system component has disabled this standby state.
		Graphics

    Standby (S3)
	Windows Preinstallation Environment does not support this standby state.
	An internal system component has disabled this standby state.
		Graphics

    Hibernate
	Windows does not support Hibernate during the upgrade process.
	Windows Preinstallation Environment does not support Hibernate.

    Standby (S0 Low Power Idle)
	The system firmware does not support this standby state.

    Hybrid Sleep
	Standby (S3) is not available.
	Hibernation is not available.

    Fast Startup
	Hibernation is not available.
```

The S3 entry is unchanged from [WINPE_S3.md](WINPE_S3.md) §3: WinPE itself
refuses the state, and the "Graphics" component is still listed.

### 3.2 Device and driver state (from the journal)

```
=== pnputil /enum-devices /class Display ===
No devices were found on the system.
...
Instance ID:                PCI\VEN_1AF4&DEV_1050&SUBSYS_1AF41100&REV_01\3&13c0b0c5&0&28
Device Description:         3D Video Controller
Class Name:                 Unknown
Status:                     Problem
Problem Code:               28 (0x1C) [CM_PROB_FAILED_INSTALL]
Problem Status:             0xC0000490
...
=== display class registry state (after wpeinit) ===
End of search: 0 match(es) found.
no viogpudo binding under the Display class
...
=== viogpudo driver presence ===
viogpudo.sys ABSENT
=== viogpudo service registry state ===
ERROR: The system was unable to find the specified registry key or value.
viogpudo service key ABSENT

HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\PCI\VEN_1AF4&DEV_1050&SUBSYS_1AF41100&REV_01
End of search: 1 match(es) found.
```

The display-class registry search is `0 match(es)` (no viogpudo binding); the
`1 match` is the device's own `Enum\PCI\...` key.  All quoted from
`vgpu-s3-journal.txt`.

### 3.3 The ladder and the sleep call

Journal (the guest's own file, read back from `winpe.img`):

```
WINPE-CONSOLE-REACHED-49842423562-VTX2-19089-29513 VGPU-LADDER-START
=== tool availability (where-probe results echoed at [tools]) ===
powercfg PRESENT
pnputil PRESENT
rundll32 PRESENT
...
WINPE-CONSOLE-REACHED-49842423562-VTX2-19089-29513 VGPU-POWERCFG-DONE
...
WINPE-CONSOLE-REACHED-49842423562-VTX2-19089-29513 VGPU-BEFORE-SLEEP
WINPE-CONSOLE-REACHED-49842423562-VTX2-19089-29513 VGPU-AFTER-SLEEP rc=0
WINPE-CONSOLE-REACHED-49842423562-VTX2-19089-29513 VGPU-LADDER-DONE
```

(The guest's `echo` leaves a trailing space on each journal line; it is trimmed
in the block above and does not affect the marker match.)

Screen (`console_vtx2.png`, the WinPE console window, same run):

```
[vgpu-ladder] gate VG=1 after 0 tries
[diag] ladder start, JOURNAL=C:\vgpu-s3-journal.txt
...
[diag] after pre-sleep journal copy
[diag] journal exists on disk
[diag] before S3-BEFORE marker
WINPE-CONSOLE-REACHED-49842423562-VTX2-19089-29513 VGPU-S3-BEFORE
[diag] before sleep attempt
[diag] sleep returned rc=0
WINPE-CONSOLE-REACHED-49842423562-VTX2-19089-29513 VGPU-S3-AFTER rc=0
[diag] before final journal copy
Microsoft Windows [Version 10.0.26100.1]
```

`VGPU-S3-BEFORE` / `VGPU-S3-AFTER rc=0` are the screen and `*.TXT` channel;
the journal's required rows are `VGPU-LADDER-START`, `VGPU-BEFORE-SLEEP`,
`VGPU-AFTER-SLEEP rc=0`, `VGPU-LADDER-DONE` and `=== powercfg /a ===`
(`assert-winpe.ps1`, stage 5).

**No sleep, no SLP_EN.**  The hypervisor's COM2 (`com2_vtx2.out`) shows the
policy armed for this guest (`ACPI S3 policy: ARMED - \_S3 KEPT`, `S3 ARMED:
dispatch hook at 0xBEAE8603, park page 0x9E000, 1 AP slot(s), 2 CPU(s)`) and
exactly two PM1a_CNT writes from the guest:

```
IO exit #1: port=0xB004 size=2 OUT sleepPort=0xB004 ...
S3 IO: OUT 0xB004 <- 0x0 (size 2) SLP_TYP=0 S3=0 S5=0 armed=1 chain=0 slptyp=1/1 class=0 facs=0x0 page=0x0
guest PM1a_CNT I/O exit OK: wrote 0x0000 to port 0xB004 (SLP_EN clear) and resumed
...
S3 IO: OUT 0xB004 <- 0x1 (size 2) SLP_TYP=0 S3=0 S5=0 armed=1 chain=0 slptyp=1/1 class=0 facs=0x0 page=0x0
```

Both are `SLP_TYP=0` with `SLP_EN` clear, classified `class=0` and forwarded.
There is no `SLP_EN` write, no suspend-to-RAM line in `bochs_vtx2.log`, and no
reset.  The `SetSuspendState` call returned rc=0 and the guest went back to its
console prompt - which is exactly what [WINPE_S3.md](WINPE_S3.md) measured
before the tools and the device existed.

## 4. What this proves, and what it does not

**Proved (emulator-only, by the guest's own output):**

* the patch-0018 virtio-gpu device is present in the guest as
  `VEN_1AF4&DEV_1050`, and the device-gated ladder runs only when it is present
  (`[vgpu-ladder] gate VG=1`);
* `powercfg`, `pnputil` and `rundll32` are available in the injected WinPE
  media, so the tool absence recorded in [WINPE_VGPU_S3_DEADEND.md](WINPE_VGPU_S3_DEADEND.md)
  is superseded;
* the guest ran `powercfg /a` and the device probes itself; the journal landed
  on `C:` and was read back from `winpe.img`;
* `SetSuspendState 0,1,0` was called and returned rc=0; the ladder completed;
* the guest still refuses S3 (`Windows Preinstallation Environment does not
  support this standby state`, `Graphics`), and no `SLP_EN` is written;
* `viogpudo` did not bind: `viogpudo.sys` absent, no Display-class device, the
  device is `Problem 28` (`CM_PROB_FAILED_INSTALL`) with
  `SUBSYS_1AF41100`, which does not match the INF's `SUBSYS_11001AF4`.

**Not proved:**

* **whether a bound D3-capable display would clear the "Graphics" entry** - the
  driver never bound, so the hypothesis was not exercised;
* **any S3 sleep or resume under WinPE** - no `SLP_EN` write, no reset, no FACS
  waking vector;
* **anything on real hardware** - the cell is Bochs 3.1 with a modelled
  virtio-gpu function and a modelled K8/Penryn CPU.

**What the Linux S3 arms prove instead.**  `boot-linux-s3` (VT-x) and
`boot-linux-amd-s3` (SVM) are real-OS S3 cycles: the OS writes `mem` to
`/sys/power/state`, the `SLP_EN` write is trapped and not resumed, the package
resets, the firmware/backend rebuilds and re-parks the AP, the guest resumes at
its own waking vector and brings CPU1 back (`S3INIT: WAKE-OK`,
`GUEST: S3-OK cpu1_online=1 online=[0-1]`, `GUEST: DONE`).  They are the
`Linux` half of the four-cell matrix in `CI.md`; the WinPE cells prove the
ladder and the guest's refusal (the `WinPE` half).  See `CI.md` "The four-cell
S3 matrix (2026-12-16)".

## 5. The AMD-V WinPE S3 cell

The same ladder and the same five-marker stage-5 gate run on the AMD-V cell
(`turion64_tyler`, 2 vCPUs, 3072 MB), which is required from 2026-12-16:
`REQUIRED: WinPE S3 / AMD-V: 2-CPU WinPE on turion64_tyler (AMD-V + virtio-gpu
S3, merged)`.  It has **no passing run yet**:

* runs **49817971549** and **49842423562** died at driver entry with
  `#VMEXIT SHUTDOWN (0x7F)` at `rip=0xBFB4F01C` before BDS/startnet - the
  32-bit PAE identity-map guest's PDPT did not cover the block's 1-GiB window
  (`0xBFB48000` is window 2);
* the fix in `hw/svm/Svm.c` and the fail-closed guard are documented in
  [SVM_IDENTITY_MAP_PDPT.md](SVM_IDENTITY_MAP_PDPT.md); a local 3-GiB Bochs run
  with the full-series `bochs16.exe` passed on the fixed tree (block at
  `0xBFB48000`, `SVM identity map: PASS`, Linux `GUEST: DONE` with `SMP-OK` -
  local-only, not CI, not silicon);
* the first gated AMD-V WinPE result is **run 49913034330** (commit
  `dc623d3`, 2026-12-16): **red at stages 4-5.**  Stage 1-3 pass - `SVM
  identity map: PASS`, `SVM: ExitBootServices handoff`, first `#VMEXIT` 0x72,
  `MADT enabled=2 of 2` - so the identity-map fix is CI-verified; the Windows
  kernel then triple-faults before the console: `int3` at
  `nt!RtlpBreakWithStatusInstruction` (RIP `0xFFFFF8057BE88AD0`, `cr3=0x1AD000`,
  `cr0=0x80050033`), the IDT gate is reported invalid, and the host SHUTDOWN
  handler #GPs at `0x9D008` (the S3-SVM wake page run as 64-bit code).
  Stage 4 (console) and stage 5 (journal) are missing, so the cell is red and
  stays required.  This is a new Windows-on-SVM defect, not the identity-map
  one; no passing run exists yet and the local 3-GiB Linux pass does not cover
  it.

Even when it passes, the AMD-V WinPE cell proves the same things as the VT-x
one: an SVM-booted WinPE guest, 2 CPUs, the device-gated ladder and its
journal - not a sleep and not a bound viogpudo.

## 6. Findings and follow-ups

1. **`viogpudo` never binds - subsystem IDs swapped (not fixed here).**  The
   guest enumerated `PCI\VEN_1AF4&DEV_1050&SUBSYS_1AF41100&REV_01`; the INF's
   only hardware ID is `PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`.  The
   patch-0018 writes at config `0x2C`/`0x2E` appear to have vendor and device
   swapped.  `hw/` is outside this documentation change's scope; fix the patch
   in a code change, re-run the cell, and re-measure whether the device binds
   (`viogpudo.sys` present, a Display-class device, `oem0.inf` bound).  Until
   then the "does a D3 display clear Graphics?" question stays open.
2. **The S3 blocker itself is unchanged** for the reason [WINPE_S3.md](WINPE_S3.md)
   records: WinPE power policy refuses S3 and lists `Graphics`.  A bound
   viogpudo may or may not remove the `Graphics` line; that is the experiment
   the next run can finally perform.
3. **The first gated run is 49913034330.**  The VT-x cell passes all five
   stages (the ladder and its five-marker journal); the required AMD-V cell is
   red at stages 4-5 because the Windows kernel triple-faults before the
   console (see §5 and `CI.md` "The WinPE S3 cells (2026-12-16)").  The
   `viogpudo` binding finding below is still unmeasured on AMD-V.
4. **The dead end in [WINPE_VGPU_S3_DEADEND.md](WINPE_VGPU_S3_DEADEND.md) is
   superseded** - the tools were injected later and the ladder now runs.

## 7. Files

* `hw/bochs/patches/0018-virtio-gpu-2d-device.patch` - the virtio-gpu device and
  its subsystem-ID edit (§1.1; the swap in §6).
* `hw/bochs/patches/SHA256SUMS` - the 0018 hash.
* `.github/workflows/winpe.yml` - the two WinPE S3 cells (VT-x and AMD-V):
  virtio-gpu env gate, per-cell journal read-back, `-S3Journal` + `-RequireS3`.
* `.github/scripts/assert-winpe.ps1` - stage 5 (the five journal markers).
* Captured run 49842423562: `tmp\winpe-artifacts\49842423562\extracted\run\`
  (`vgpu-s3-journal.txt`, `console_vtx2.png`, `com2_vtx2.out`,
  `assertion_vtx2.txt`, `vgpu-driver-list.txt`).
* Design/verdict history: [WINPE_S3.md](WINPE_S3.md) (the guest refuses S3),
  [WINPE_VGPU_S3_DEADEND.md](WINPE_VGPU_S3_DEADEND.md) (superseded),
  [SVM_IDENTITY_MAP_PDPT.md](SVM_IDENTITY_MAP_PDPT.md) (the AMD-V cell's first
  defect), `CI.md` "The four-cell S3 matrix (2026-12-16)".
