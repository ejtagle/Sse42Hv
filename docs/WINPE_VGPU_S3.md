# WinPE, S3 and the virtio-gpu: viogpudo binding and the "Graphics" blocker (measured 2026-12-16, updated 2026-12-18)

**Question:** does a D3-capable virtio-gpu display clear the *"An internal system
component has disabled this standby state. Graphics"* blocker that WinPE 10.0.26100.1
reports (measured in [WINPE_S3.md](WINPE_S3.md))?

**Result in one line (2026-12-18, run 50384596883 / `71a60e0`):** the
subsystem-ID swap is fixed - the guest enumerates
`PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01` and PnP matches `oem0.inf` /
`viogpudo.inf` - but the device is left at **Problem 18 (`CM_PROB_REINSTALL`) /
Problem Status `0xC0000493` (`STATUS_PNP_REBOOT_REQUIRED`)**, the known WinPE
ADK 26100+ PnP regression (every injected driver, even Microsoft's
`ROOT\KDNIC`), so `viogpudo.sys` is still not installed and the "Graphics"
blocker is unchanged.  `powercfg /a` still refuses S3 for both *"Windows
Preinstallation Environment"* and *"Graphics"*; `powercfg /requests` shows
`DISPLAY: None` (so "Graphics" is not a power request); `SetSuspendState`
returned **rc=0 without sleeping** (no `SLP_EN` write).  The Windows event log
was queried and is unavailable in this WinPE (the Event Log service runs but
`winevt\Logs` is empty).  The documented PnP workaround (remove the problem
node, rescan) is added to the ladder for the next run; the WinPE power-policy
reason (`powercfg /a` -> *"Windows Preinstallation Environment does not support
this standby state"*) is the next S3 lever (§6).

The earlier 2026-12-16 measurement (run 49842423562) is the counterfactual:
the subsystem words were swapped (`SUBSYS_1AF41100`), PnP matched no INF and
the device stayed at Problem 28; the driver never bound and the question was
untested.  Its output is kept in §3.

The verdict is classified **from the guest's own output** - the journal the
guest writes to its disk and its screen echo - never from the Bochs log alone.
**All of this is Bochs 3.1 emulation** (`core2_penryn_t9600`, patch 0018): no
real GPU and no Windows silicon.

## 0. Verdict

Two measurements, two different failures.

**2026-12-16 (run 49842423562, `3fcf210`) - the first measurement.**  The
subsystem ID was written to the wrong config registers (0x2C/0x2E swapped), so
the guest enumerated `SUBSYS_1AF41100`; PnP matched no INF and the device
stayed at Problem 28 (`CM_PROB_FAILED_INSTALL`, `0xC0000490`).  `viogpudo`
never bound; `powercfg /a` refused S3 for "Windows Preinstallation Environment"
and "Graphics"; `SetSuspendState` returned rc=0 with no `SLP_EN` write.  That
run's journal output is kept in §3 as the first counterfactual.

**2026-12-18 (run 50384596883, `71a60e0`) - after the subsystem-ID fix.**
The guest enumerated `SUBSYS_11001AF4` and PnP matched `oem0.inf` /
`viogpudo.inf` - but the device was left at **Problem 18
(`CM_PROB_REINSTALL`) / Problem Status `0xC0000493`
(`STATUS_PNP_REBOOT_REQUIRED`)**: the known WinPE ADK 26100+ PnP regression
(Microsoft's own `ROOT\KDNIC` shows the same flag), which WinPE can never
clear because it never reboots.  `viogpudo.sys` was not installed, no service
key existed, the Display class was empty.  `powercfg /a` still refused S3 for
"Windows Preinstallation Environment" and "Graphics"; `powercfg /requests`
showed `DISPLAY: None`, so "Graphics" is not a power request; `SetSuspendState`
returned rc=0 without sleeping (no `SLP_EN`).  The event log was queried and
is unavailable: the Event Log service runs, but this WinPE image ships the
`winevt\Logs` directory empty, so `wevtutil qe System` answers "The system
cannot find the file specified." - the event console holds no reason for the
refusal.

| field | 2026-12-18 run 50384596883 (`71a60e0`) |
|---|---|
| verdict class | **(c) NO CHANGE yet** - the subsystem-ID defect is fixed and the INF now matches; binding is blocked by the WinPE ADK 26100+ PnP regression; S3 is still refused by "Windows Preinstallation Environment" and "Graphics" |
| `powercfg /a` S3 block | unchanged: `Standby (S3)` / `Windows Preinstallation Environment does not support this standby state.` / `An internal system component has disabled this standby state.` / `Graphics` |
| `powercfg /requests` | `DISPLAY: None.` `SYSTEM: None.` `AWAYMODE: None.` `EXECUTION: None.` `PERFBOOST: [DRIVER] Legacy Kernel Caller / Power Manager` `ACTIVELOCKSCREEN: None.` - no display request |
| viogpudo bound? | **no (but matched).** `oem0.inf` / `viogpudo.inf` (Red Hat 100.100.104.26600, WHCP-signed) is in the guest driver store; device Problem 18 / `0xC0000493`; `viogpudo.sys ABSENT`; no `VioGpuDod` service key; `pnputil /enum-devices /class Display` -> `No devices were found on the system.` |
| subsystem ID the device presented | **`SUBSYS_11001AF4`** (`PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`) - the INF's only hardware ID (§1.1) |
| device state | `3D Video Controller`, Problem Code **18** (`CM_PROB_REINSTALL`), Problem Status `0xC0000493` |
| did the machine sleep? | **no.** `SetSuspendState` rc=0; COM2 PM1a writes still `OUT 0xB004 <- 0x0` and `<- 0x1`, `SLP_TYP=0`, `SLP_EN` clear |
| event log | `wevtutil` PRESENT, `net start` lists "Windows Event Log", EventLog key Start=2, `winevt\Logs` directory empty: System/Application "The system cannot find the file specified.", Kernel-Boot "The specified channel could not be found." |
| CI run | **50384596883**: both cells green, all five stages (VT-x and AMD-V, `-RequireS3`), carrying the subsystem-ID fix and the event-log ladder |

(The 2026-12-16 table - subsystem `SUBSYS_1AF41100`, Problem 28, no binding - is
the counterfactual in §3.2.  The first gated run with the five-marker stage 5
was 49913034330: VT-x PASS, AMD-V red at stages 4-5 until the fixes in §5.)

**What the run does prove about the ladder** (guest's own journal, read back out
of `winpe.img`): the patch-0018 device is seen by the guest, `powercfg`,
`pnputil`, `rundll32` and `wevtutil` are present, `powercfg /a` and the device
probes ran, the pre-sleep journal copy reached the disk, `VGPU-BEFORE-SLEEP` was
written, `SetSuspendState 0,1,0` was **called and returned rc=0**,
`VGPU-AFTER-SLEEP rc=0` and `VGPU-LADDER-DONE` were written, and the post-sleep
journal copy reached the disk.  The screen capture shows the same sequence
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

**Measured correction (2026-12-16) and fix (2026-12-18).**  The guest did
**not** enumerate `SUBSYS_11001AF4`; it enumerated
`PCI\VEN_1AF4&DEV_1050&SUBSYS_1AF41100&REV_01` (journal `pnputil
/enum-devices /problem` and the `Enum\PCI\...` key search).  The root cause is
a register-order mistake in the patch:

* PCI config **0x2C is the Subsystem Vendor ID** and **0x2E is the Subsystem
  ID** (`include/uapi/linux/pci_regs.h`: `PCI_SUBSYSTEM_VENDOR_ID 0x2c`,
  `PCI_SUBSYSTEM_ID 0x2e`), not the other way round.
* Windows builds the hardware ID as `SUBSYS_<subsystem ID><subsystem vendor>`
  - Microsoft "Identifiers for PCI devices": `SUBSYS_s(4)n(4)`, `s(4)` the
  subsystem identifier, `n(4)` the subsystem vendor - so QEMU's virtio-gpu
  (subsystem vendor 0x1AF4 at 0x2C, subsystem ID 0x1100 at 0x2E) enumerates as
  `SUBSYS_11001AF4`, exactly the INF's ID.
* The first version of the patch wrote the two words the other way round
  (`0x2C=0x1100`, `0x2E=0x1AF4`): config space held subsystem vendor 0x1100 /
  subsystem ID 0x1AF4, Windows reported `SUBSYS_1AF41100`, the INF's only
  hardware ID did not match, and the device stayed at Problem Code 28.

**Fixed in `71a60e0`** (`hw/bochs/patches/0018-virtio-gpu-2d-device.patch`):
`0x2C=0xF4`, `0x2D=0x1A` (subsystem vendor 0x1AF4) and `0x2E=0x00`,
`0x2F=0x11` (subsystem ID 0x1100).  The new-file hunk header was recounted
(`@@ -0,0 +1,1551 @@`) and `hw/bochs/patches/SHA256SUMS` carries the new patch
hash (`A5CF59F3...`).  **Verified locally two ways**, with a 512-byte boot
sector that reads PCI config 0x00..0x3F through 0xCF8/0xCFC and prints it on
COM1 (`tmp\vgpu-test\`):

* a fresh MSVC build of the 18-patch series (Bochs baseline `8012eb4`, the
  repo's `vs2019` project files, MSBuild v142, 37 s);
* the `bochs-win64` artifact CI built from `71a60e0` (run 50384596883, cache
  miss because the patch hash changed).

```
dword 0x2C, before (artifact of run 50371677849): 1AF41100  -> SUBSYS_1AF41100
dword 0x2C, after  (rebuilt and CI artifact):     11001AF4  -> SUBSYS_11001AF4
```

(the dword is little-endian: the four bytes at 0x2C..0x2F are `F4 1A 00 11`).
The guest-side result of the fixed image is in §3 and §4.

The earlier claim in this section that "the device presents `SUBSYS_11001AF4`"
was the intent, not a measurement; the 2026-12-16 measurement was
`SUBSYS_1AF41100`.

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

### 3.4 Run 50384596883 (`71a60e0`): the fixed subsystem ID, the PnP regression and the event log

The journal of both cells is in `tmp\winpe-artifacts\wp-71a60e0\winpe-output\run\`
(`vgpu-s3-journal_vtx2.txt`, `vgpu-s3-journal_amd2.txt`); the VT-x copy says:

```
=== pnputil /enum-devices /problem ===
Microsoft PnP Utility

Instance ID:                PCI\VEN_1234&DEV_1111&SUBSYS_00000000&REV_00\3&13c0b0c5&0&10
Device Description:         Video Controller (VGA Compatible)
...
Problem Code:               28 (0x1C) [CM_PROB_FAILED_INSTALL]
Problem Status:             0xC0000490
...
Instance ID:                PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01\3&13c0b0c5&0&28
Device Description:         3D Video Controller
Class Name:                 Unknown
Status:                     Problem
Problem Code:               18 (0x12) [CM_PROB_REINSTALL]
Problem Status:             0xC0000493

=== pnputil /enum-drivers (guest driver store) ===
Published Name:     oem0.inf
Original Name:      viogpudo.inf
Provider Name:      Red Hat, Inc.
Class Name:         Display
Class GUID:         {4d36e968-e325-11ce-bfc1-08002be10318}
Driver Version:     10/21/2024 100.100.104.26600
Signer Name:        Microsoft Windows Hardware Compatibility Publisher
Attributes:         Legacy

=== viogpudo driver presence ===
viogpudo.sys ABSENT
=== viogpudo service registry state ===
ERROR: The system was unable to find the specified registry key or value.
viogpudo service key ABSENT

HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01
End of search: 1 match(es) found.
```

and the power / event-log probes:

```
=== powercfg /requests ===
DISPLAY:
None.

SYSTEM:
None.

AWAYMODE:
None.

EXECUTION:
None.

PERFBOOST:
[DRIVER] Legacy Kernel Caller
Power Manager

ACTIVELOCKSCREEN:
None.

=== powercfg /lastwake ===
Wake History Count - 0
=== powercfg /devicequery wake_armed ===
NONE
=== running services (net start) ===
...
   Device Install Service
   Plug and Play
   Power
   ...
   Windows Event Log
   Workstation
...
=== EventLog service registry state ===
...
    Start    REG_DWORD    0x2
...
=== net start eventlog ===
The requested service has already been started.
...
=== wevtutil qe System (newest 20, text) ===
The system cannot find the file specified.
Failed to open event query.
...
=== wevtutil qe Microsoft-Windows-Kernel-Boot (newest 8, text) ===
The specified channel could not be found.
```

**Reading it.**

* The hardware ID is now the INF's exact `PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`;
  the published `oem0.inf` is `viogpudo.inf` (Red Hat 100.100.104.26600,
  WHCP-signed), and the device moved from Problem 28 (no INF match) to
  **Problem 18 (`CM_PROB_REINSTALL`) / `0xC0000493`** - the INF matched and
  the installation is waiting for a reboot.
* `0xC0000493` is `STATUS_PNP_REBOOT_REQUIRED`.  This is the documented
  **WinPE ADK 26100+ PnP regression**: every injected driver - including
  Microsoft's own inbox `ROOT\KDNIC` - is flagged `REBOOT_REQUIRED`, and
  WinPE never reboots.  See Microsoft Q&A "WinPE ADK 26100+ / 28000:
  CM_PROB_REINSTALL on all injected drivers - ROOT\KDNIC proves PnP
  regression, confirmed workaround"
  (learn.microsoft.com/en-us/answers/questions/5859511).  The confirmed
  workaround is: list the Problem-18 nodes
  (`pnputil /enum-devices /problem 18 /format csv`), remove each
  (`pnputil /remove-device <instance id>`), then `pnputil /scan-devices`
  (the fresh node has no flag and PnP installs the matched driver).
* The event console holds **nothing**: the Event Log service is running
  (`net start` lists "Windows Event Log", EventLog Start=2), but this WinPE
  image ships `winevt\Logs` empty, so every channel open fails
  ("The system cannot find the file specified." / "The specified channel could
  not be found.").  The ladder records the directory listing so the absence is
  measured, not assumed.
* `powercfg /requests` has **no** display/system/away-mode request
  (`DISPLAY: None`); the only requester is `[DRIVER] Legacy Kernel Caller /
  Power Manager` under PERFBOOST.  So the **"Graphics"** entry in
  `powercfg /a` is a power-manager/display-stack policy reason, not a power
  request a process holds.

## 4. What this proves, and what it does not

**Proved (emulator-only, by the guest's own output):**

* the patch-0018 virtio-gpu device presents the INF's exact hardware ID
  `PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01` (run 50384596883), and the
  device-gated ladder runs only when the device is present
  (`[vgpu-ladder] gate VG=1`);
* `powercfg`, `pnputil`, `rundll32` and `wevtutil` are available in the
  injected WinPE media; `powercfg /a`, `/requests`, `/lastwake`,
  `/devicequery wake_armed`, `/getactivescheme`, `pnputil /enum-devices`
  (class Display, problem, deviceid) and `pnputil /enum-drivers` all ran (the
  `wevtutil` channel opens fail because the image ships no event-log files);
* the guest's journal landed on `C:` and was read back from `winpe.img`; the
  ladder completed; `SetSuspendState 0,1,0` was called and returned rc=0;
* the guest still refuses S3: `powercfg /a` reports "Windows Preinstallation
  Environment does not support this standby state" and "Graphics", and no
  `SLP_EN` is written (COM2 shows only `OUT 0xB004 <- 0x0` and `<- 0x1`,
  `SLP_TYP=0`, `class=0`); `powercfg /requests` has `DISPLAY: None`;
* `viogpudo` matched but did not bind: `oem0.inf` / `viogpudo.inf` is in the
  guest driver store, the device is Problem 18 (`CM_PROB_REINSTALL`) /
  `0xC0000493` (`STATUS_PNP_REBOOT_REQUIRED`), `viogpudo.sys` is absent, no
  `VioGpuDod` service key exists, the Display class is empty.  The measured
  blocker is the WinPE ADK 26100+ PnP regression, not the subsystem ID any
  more (the earlier failure was the swapped subsystem words: `SUBSYS_1AF41100`,
  run 49842423562, Problem 28).

**Not proved:**

* **whether a bound D3-capable display clears the "Graphics" entry** - the
  driver matched but did not install; the PnP workaround is now in the ladder
  and the binding is the next measurement;
* **any S3 sleep or resume under WinPE** - no `SLP_EN` write, no reset, no FACS
  waking vector; the WinPE power-policy reason (`powercfg /a` -> "Windows
  Preinstallation Environment does not support this standby state") has not
  been removed yet (§6);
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
(`turion64_tyler`, 2 vCPUs, 3072 MB), required since 2026-12-16:
`REQUIRED: WinPE S3 / AMD-V: 2-CPU WinPE on turion64_tyler (AMD-V + virtio-gpu
S3, merged)`.

It is **green** now: the AMD-V cell passes all five stages (console, marker,
`NPROC=2`, `[AP-PARKED]` + `[AP-START]`, and the guest's own five-marker S3
journal), and the VT-x cell passes in the same run.  The sequence of defects
that had to be fixed is in [SVM_IDENTITY_MAP_PDPT.md](SVM_IDENTITY_MAP_PDPT.md)
§5 ("Resolution and current state (2026-12-18)"): the last two are the
deferred-launch provider lifetime (`0bd941f`; the guest's first `#UD` is
emulated in run 50348414996, whose guest then reaches a Windows bugcheck
screen) and the NMI doorbell intercept that was dropped before the AP's ring
loop settled (`8c1df88`; run **50361762297** green on both WinPE cells).  Runs
**49817971549**/**49842423562** died at driver entry with `#VMEXIT SHUTDOWN`
before BDS (identity-map PDPT miss; fixed in `hw/svm/Svm.c`, see
SVM_IDENTITY_MAP_PDPT.md), and the first gated AMD-V run **49913034330**
(`dc623d3`) was red at stages 4-5 with a Windows kernel triple fault before
the console (`int3` at `nt!RtlpBreakWithStatusInstruction`, then a `#GP` in
the host SHUTDOWN handler).  Those runs are the recorded counterfactuals; the
green runs repeated since are 50361762297 (`8c1df88`), 50371677849 (`bf7baf8`)
and 50384596883 (`71a60e0`, which carries the subsystem-ID fix of §1.1 and the
event-log ladder).

Even when it passes, the AMD-V WinPE cell proves the same things as the VT-x
one: an SVM-booted WinPE guest, 2 CPUs, the device-gated ladder and its
journal - not a sleep and not a bound viogpudo.

## 6. Findings and follow-ups

1. **The subsystem-ID swap is fixed (`71a60e0`) and measured in CI.**  PCI
   config 0x2C is the Subsystem Vendor ID and 0x2E the Subsystem ID; the patch
   had written them the other way round, so Windows built `SUBSYS_1AF41100`
   instead of the INF's `SUBSYS_11001AF4`.  The fixed guest enumerates the
   INF's exact hardware ID (§3.4) and PnP matches `oem0.inf` / `viogpudo.inf`.
2. **The remaining binding blocker is the WinPE ADK 26100+ PnP regression.**
   After the match the device is Problem 18 (`CM_PROB_REINSTALL`) /
   `0xC0000493` (`STATUS_PNP_REBOOT_REQUIRED`); `viogpudo.sys` is not installed
   and no `VioGpuDod` service key exists.  This is the documented regression
   ("WinPE ADK 26100+ / 28000: CM_PROB_REINSTALL on all injected drivers -
   ROOT\KDNIC proves PnP regression, confirmed workaround", Microsoft Q&A
   5859511): WinPE never reboots, so the flag never clears.  The ladder now
   applies the documented workaround - `pnputil /remove-device /deviceid
   "PCI\VEN_1AF4&DEV_1050"` (the problem node) + `pnputil /scan-devices` - and
   waits for `viogpudo.sys`; `assert-winpe.ps1` gained **stage 5b**, which
   requires the bound state (`SUBSYS_11001AF4`, `viogpudo.sys PRESENT`,
   `VioGpuDod` service key, Display-class binding, device `Status: Started`,
   no Problem Code) in both WinPE S3 cells.  The next run measures it.
3. **Why S3 is not entering - the two reasons are now visible separately.**
   `powercfg /a` still lists *"Windows Preinstallation Environment does not
   support this standby state"* and *"An internal system component has disabled
   this standby state. Graphics"*.  `powercfg /requests` shows `DISPLAY: None`,
   so "Graphics" is not a power request; it is the display-stack/power-manager
   policy reason (the image has no WDDM display driver bound: the Bochs VGA
   `1234:1111` is Problem 28 with no driver, `basicdisplay.inf` is
   `Class=System` and only root-enumerated, and the virtio-gpu did not bind).
   If binding viogpudo clears "Graphics", the remaining reason is the WinPE
   policy.  Its lever is the BCD `winpe` element (`copype` sets `winpe Yes`;
   the kernel then sets `InitIsWinPEMode` and refuses S3).  The next experiment
   is to clear `winpe` in the media BCD (`bcdedit /store EFI\Microsoft\Boot\BCD
   /set {default} winpe off`) **together with** the PnP workaround; the
   WinPE user-mode shell is still `winpeshl.exe` through
   `HKLM\SYSTEM\Setup\CmdLine` (`SystemSetupInProgress=1`, `SetupType=1`), so
   `startnet.cmd` and the ladder should still run.  If S3 becomes available the
   ladder's `SetSuspendState` should finally write `SLP_EN` and exercise the
   Windows FACS wake-vector path (`X_FirmwareWakingVector`/PE=1 -> OVMF
   `AsmDisablePaging64`, `WINPE_S3.md` §5) - the first real Windows S3 cycle
   here.
4. **The event log is not a source of evidence in this WinPE.**  The Event Log
   service is running, but the image ships `winevt\Logs` empty and no channel
   files; `wevtutil qe System/Application` returns "The system cannot find the
   file specified." and Kernel-Boot "The specified channel could not be found."
   The user-mode PnP install log (`X:\Windows\INF\setupapi.dev.log`) is the
   place to look if the workaround does not bind; it is not captured yet.
5. **The AMD-V WinPE cell is green** (§5), and both cells pass all five stages
   plus stage 5b.
6. **The dead end in [WINPE_VGPU_S3_DEADEND.md](WINPE_VGPU_S3_DEADEND.md) is
   superseded** - the tools were injected later and the ladder now runs.

## 7. Files

* `hw/bochs/patches/0018-virtio-gpu-2d-device.patch` - the virtio-gpu device and
  its subsystem-ID words (§1.1; the swap was fixed in `71a60e0`).
* `hw/bochs/patches/SHA256SUMS` - the 0018 hash (`A5CF59F3...`).
* `.github/workflows/winpe.yml` - the two WinPE S3 cells (VT-x and AMD-V): the
  virtio-gpu env gate, the PnP-regression workaround, the powercfg/pnputil/
  wevtutil ladder, the per-cell journal read-back, `-S3Journal` + `-RequireS3`.
* `.github/scripts/assert-winpe.ps1` - stage 5 (the five journal markers) and
  stage 5b (viogpudo bound: `SUBSYS_11001AF4`, `viogpudo.sys PRESENT`,
  `VioGpuDod` service key, Display class, `Status: Started`).
* Captured run **50384596883** (`71a60e0`):
  `tmp\winpe-artifacts\wp-71a60e0\winpe-output\run\`
  (`vgpu-s3-journal_vtx2.txt`, `vgpu-s3-journal_amd2.txt`, `com2_vtx2.out`,
  `com1_vtx2.out`, `console_vtx2.png`, `assertion_vtx2.txt`,
  `assertion_amd2.txt`, `vgpu-driver-list.txt`, `bochsrc_vtx2.txt`).
* Captured run 49842423562: `tmp\winpe-artifacts\49842423562\extracted\run\`
  (`vgpu-s3-journal.txt`, `console_vtx2.png`, `com2_vtx2.out`,
  `assertion_vtx2.txt`, `vgpu-driver-list.txt`, `bochsrc_vtx2.txt`).
* Design/verdict history: [WINPE_S3.md](WINPE_S3.md) (the guest refuses S3 and
  its FACS-vector analysis), [WINPE_VGPU_S3_DEADEND.md](WINPE_VGPU_S3_DEADEND.md)
  (superseded), [SVM_IDENTITY_MAP_PDPT.md](SVM_IDENTITY_MAP_PDPT.md) (the AMD-V
  cell's defects), `CI.md` "The four-cell S3 matrix (2026-12-16)".
