# WinPE, S3 and the virtio-gpu: viogpudo binding and the "Graphics" blocker

**Question:** does a D3-capable virtio-gpu display clear the *"An internal system
component has disabled this standby state. Graphics"* blocker that WinPE 10.0.26100.1
reports (measured in [WINPE_S3.md](WINPE_S3.md))?

**Outcome:** S3 works in WinPE on both back-ends, and every WinPE cell runs
three suspend/resume cycles - the four required cells (ramdisk VT-x/AMD-V and
flat `winpe off` VT-x/AMD-V) are green; the flat cells complete the full
`SetSuspendState` -> `SLP_EN` -> platform reset -> hypervisor re-arm -> guest
resume cycle three times (§0, §3).  The "Graphics" blocker is cleared by the
virtio-vga handoff; under a WIM boot the kernel's WinPE power policy alone
refuses S3, which is why the flat cells are where the real cycle runs.

The verdict is classified **from the guest's own output** - the journal the
guest writes to its disk and its screen echo - never from the Bochs log alone.
**All of this is Bochs 3.1 emulation** (`core2_penryn_t9600` for VT-x,
`turion64_tyler` for AMD-V, patch 0018): no real GPU and no Windows silicon.

This page states the current state only.  The run-by-run measured record, with
its project dates, commit hashes and CI run IDs, is in **History notes** at the
end of the page.

## 0. Verdict

**S3 works in WinPE, on both back-ends, and every WinPE cell runs three
suspend/resume cycles.**  The four required cells are green with **three**
cycles each: the two ramdisk cells and the two flat (`winpe off`) cells.  Each
`assertion_*.txt` reports `WINPE ASSERTION: PASS`, and each journal carries the
**nine** ladder markers (`VGPU-BEFORE-SLEEP` / `VGPU-AFTER-SLEEP rc=0` for
cycle 1..3, `VGPU-LADDER-START`, `VGPU-LADDER-DONE`, `powercfg /a`); the flat
cells do three real `SetSuspendState` round-trips.  The flat (non-ramdisk,
`winpe off` + offline `Control\MiniNT`) 2-CPU cells complete the full
`SetSuspendState` -> `SLP_EN` -> platform reset -> hypervisor re-arm -> guest
resume cycle, and their asserts are required in `winpe.yml`:
`assertion_flat.txt` (VT-x) and `assertion_flatamd.txt` (AMD-V).  The AMD-V leg
needs the wake-VMCB CS selector, the host NMI gate on resume and, for the
repeated cycles, the wake-page rebuild at each S3 entry.  The four-cell S3
matrix (Linux VT-x/AMD-V + WinPE VT-x/AMD-V) and the two flat WinPE S3 cells
are green; the gate is in `docs/CI.md`.

The subsystem-ID words are in the right registers, and the WinPE PnP workaround
binds viogpudo.  The **ramdisk** WinPE cells prove only the ladder and the
sleep *call* - under a WIM boot the kernel's WinPE power policy refuses S3 - so
the flat cells are where the real cycle runs.

| cell | boot | `powercfg /a` S3 | `SetSuspendState` | required assert |
|---|---|---|---|---|
| WinPE VT-x | ramdisk (WIM) | WinPE policy only, no "Graphics" | rc=0, no `SLP_EN`; three ladder cycles | `assertion_vtx2.txt` |
| WinPE AMD-V | ramdisk (WIM) | WinPE policy only, no "Graphics" | rc=0, no `SLP_EN`; three ladder cycles | `assertion_amd2.txt` |
| flat WinPE VT-x | flat NTFS disk, `winpe off` | **Standby (S3)** available (no WinPE line) | three real S3 resumes | `assertion_flat.txt` |
| flat WinPE AMD-V | flat NTFS disk, `winpe off` | **Standby (S3)** available (no WinPE line) | three real S3 resumes | `assertion_flatamd.txt` |

In every cell the device and driver state is: the patch-0018 virtio-vga
enumerates `PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`, the PnP workaround
binds viogpudo (`oem0.inf`, `Status: Started`), and the virtio-gpu stack is up
(`queue 0/1 enabled`, `DRIVER_OK`, scanout shows the console).  Details are in
§1.4 and §3; the per-run evidence behind these statements is in History notes.

## 1. The two things this arm changes, and the one it does not

### 1.1 The device (patch 0018) - the subsystem ID

`hw/bochs/patches/0018-virtio-gpu-2d-device.patch` writes the PCI **subsystem**
identity after `init_pci_conf()`:

```
pci_conf[0x2C] = 0xF4;   // subsystem vendor 0x1AF4 (lo)
pci_conf[0x2D] = 0x1A;   // subsystem vendor 0x1AF4 (hi)
pci_conf[0x2E] = 0x00;   // subsystem ID 0x1100 (lo)
pci_conf[0x2F] = 0x11;   // subsystem ID 0x1100 (hi)
```

so the device presents `VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`.  PCI config
**0x2C is the Subsystem Vendor ID** and **0x2E is the Subsystem ID**
(`include/uapi/linux/pci_regs.h`: `PCI_SUBSYSTEM_VENDOR_ID 0x2c`,
`PCI_SUBSYSTEM_ID 0x2e`), and Windows builds the hardware ID as
`SUBSYS_<subsystem ID><subsystem vendor>` - Microsoft "Identifiers for PCI
devices": `SUBSYS_s(4)n(4)`, `s(4)` the subsystem identifier, `n(4)` the
subsystem vendor - so QEMU's virtio-gpu (subsystem vendor 0x1AF4 at 0x2C,
subsystem ID 0x1100 at 0x2E) enumerates as `SUBSYS_11001AF4`, exactly the
INF's ID.

Why the subsystem ID is mandatory, not cosmetic:

* **The vendor INF carries no generic fallback.**  All sixteen `viogpudo.inf`
  files in virtio-win 0.1.266 carry exactly one hardware ID
  (`H:\viogpudo\w10\amd64\viogpudo.inf` line 37):
  `%VioGpuDod.DeviceDesc% = VioGpuDod_Inst, PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`.
  Without a matching subsystem ID the device reads as `SUBSYS_00000000` (or a
  wrong pair) and **nothing binds** - the driver would never install, so the
  S3 question could not even be asked.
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

The values are verified from the guest's own enumeration (the INF's exact
hardware ID; §3 and §4) and locally two ways, with a 512-byte boot sector that
reads PCI config 0x00..0x3F through 0xCF8/0xCFC and prints it on COM1: a fresh
MSVC build of the 18-patch series (the repo's `vs2019` project files, MSBuild
v142, 37 s) and the `bochs-win64` CI-built artifact.  Both show the dword at
0x2C = `11001AF4` -> `SUBSYS_11001AF4` (the bytes at 0x2C..0x2F are
`F4 1A 00 11`).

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

The driver package is in the running system's driver store
(`vgpu-driver-list.txt`: `oem0.inf` / `viogpudo.inf`, Class `Display`, Red Hat
0.1.266, version `100.100.104.26600`), and PnP binds it to the device after the
remove/rescan workaround (§1.4, §3).

### 1.3 What this arm does NOT change

It does not change the firmware.  In particular `PcdSse42HvS3WakeChainPorts`
defaults **FALSE** and the WinPE firmware build leaves it off, so the WinPE
guest's resume goes through the FACS 16-bit transfer / PI boot-script dispatch
wake path (the private waking-vector ports 0x4FA–0x4FD are not published).  A
firmware change is forbidden by the task.  The verdict comes from the guest's
own `powercfg /a` + the journal, not from a Bochs log line.

### 1.4 The virtio-vga: one display device, viogpudo takes the boot display over

**Why the virtio-vga.**  A 3D-class virtio-gpu leaves two display drivers
active at once: `ROOT\BasicDisplay\0000` (Microsoft Basic Display Driver,
`basicdisplay.inf`, Class System) on the Bochs VGA's firmware framebuffer and
the virtio-gpu's viogpudo.  The "Graphics" S3 reason survives a bound, started
viogpudo: the boot display is still the Microsoft Basic Display path.  The
ladder disables `ROOT\BASICDISPLAY` before its sleep attempts and re-enables it
afterwards, journaling both states; the handoff below is what makes viogpudo
the display.

**The handoff viogpudo needs.**  viogpudo's `CheckHardware` does
`SetVgaDevice(Header.SubClass == PCI_SUBCLASS_VID_VGA_CTLR)`, and `StartDevice`
only calls `DxgkCbAcquirePostDisplayOwnership` when `IsVgaDevice()`; the driver
also sets `SupportNonVGA = IsVgaDevice()` (WDK: TRUE means the driver supports
releasing the POST display ownership via
`DxgkDdiStopDeviceAndReleasePostDisplayOwnership`).  With class `0x030200`
(3D controller) none of that applies: viogpudo is a second, non-VGA adapter and
MSBDD stays the boot display.

**What the firmware needs.**  OVMF's `QemuVideoDxe` has the table entry
(class VGA, 1AF4:1050) -> "QEMU VirtIO VGA" (`QEMU_VIDEO_BOCHS_MMIO`): it
drives the Bochs VBE DISPI at **BAR2** (registers at 0x500) and maps **BAR0**
as the GOP's linear framebuffer.  OVMF's `Virtio10Dxe` deliberately skips
VGA-class 0x1050 ("leave virtio-vga to QemuVideoDxe, support only
virtio-gpu-pci here").  So a virtio-vga needs exactly a Bochs VBE DISPI plus a
linear framebuffer - which is what the Bochs VGA (`vga.cc`) already implements
for OVMF today.

**The change (patch 0018 rewritten as a virtio-vga; WinPE cells only).**

* PCI: 1AF4:1050, class **0x030000** (VGA), SUBSYS_11001AF4, rev 01.
* BAR0 = 16 MiB linear framebuffer (32-bit prefetchable); BAR1 = 16 KiB modern
  virtio MMIO (the four caps point at BAR1); BAR2 = 4 KiB Bochs VBE DISPI
  MMIO (VBE regs at 0x500, ID reads `0xB0C5`, `VIDEO_MEMORY_64K` = 256, the
  EDID region reads 0xff so OVMF's magic check falls back to its built-in
  mode list).
* A periodic capture (`BX_VIRTIO_GPU_RGB`, `BX_VGA_GEOM` geometry): the
  virtio-gpu scanout resource once the driver has set one, otherwise the VBE
  linear framebuffer (firmware boot manager, MSBDD, the WinPE console).
* The WinPE cells' bochsrc **drops `slot1=pcivga`** (there is one display
  device, the virtio-vga); `BX_VIRTIO_GPU_RGB` replaces `BX_VGA_RGB`; the
  `BX_VIRTIO_GPU=1` gate is unchanged.
* Ladder: a `VGPU-CONSOLE-SNAPSHOT` marker before the PnP workaround (with a
  ~15 s ping wait) so the host copies the console from the VBE framebuffer
  **before** the handoff; the MSBDD snapshot is kept as a late frame
  (evidence only); `ROOT\BASICDISPLAY` is journaled before and after the
  workaround.
* Boot steps: the early snapshot is the stage-4 screen frame (the console on
  the boot framebuffer); the late frame is rendered to `console_*_late.png`.

**What the guest reports.**  OVMF's QemuVideoDxe binds the virtio-vga and the
BDS console comes up on the VBE framebuffer; viogpudo binds the device as the
VGA-class primary display and takes the POST display over.  `powercfg /a` then
lists S3 with **only** "Windows Preinstallation Environment does not support
this standby state" on the ramdisk cells (no "Graphics"; S1/S2 too), and
`Standby (S3)` as available on the flat cells.  `ROOT\BasicDisplay\0000` still
reports `Status: Started`; it is not a blocking display path.  The console
frame comes from the virtio-gpu scanout once the driver has set one (and from
the VBE LFB before the handoff).

**The virtio-gpu emulation.**  The device brings up the full virtio stack:
`QueueSize` reports the device maximum (128) until the driver writes the
allocated size; `device_feature` honours `device_feature_select` (word 0 = 0,
word 1 = `VIRTIO_F_VERSION_1`); up to 64 descriptors, 128 KiB commands and 4096
attach entries; a `backing_read()` walks the attached page list for
`TRANSFER_TO_HOST_2D` (QEMU's per-row/full-width offset semantics); the
capture has two independent outputs (`BX_VIRTIO_GPU_RGB` = the VBE linear
framebuffer, `BX_VIRTIO_GPU_SCANOUT_RGB` = the virtio-gpu scanout resource);
the PCI status register carries the Capabilities List bit
(`pci_conf[0x06] = 0x10`); the config vector is stored and `full_reset()`
rebuilds the device config (including `num_scanouts`); the display-info
response uses 24-byte entries / 408 bytes.  `assert-winpe.ps1`
stage 5b requires `virtio-gpu: queue 0 enabled`, `queue 1 enabled` and
`virtio-gpu: DRIVER_OK` in the Bochs log: a bound device whose virtio stack
is dead is a red cell.

**Snapshots and frame selection.**  The host snapshots off the **disk journal**
(COM2 carries only the driver's debug lines, never the guest's `echo ... 1>>COM2`),
so the early snapshot lands inside the ladder's ~15 s wait before the PnP
workaround, and the MSBDD marker is journaled; the frame is chosen by non-black
pixel fraction among `pre` (LFB before the handoff), `late_scan`/`srgb` (scanout
after it) and the final captures, and the best non-chosen frame is rendered as
`console_*_late.png`.

**Validated locally**: OVMF-winpe.fd + the new device, no pcivga, no disk:
`QemuVideo: QEMU VirtIO VGA detected`, `Using mmio bar @ 0x81004000`, BochsID
accepted, VBE modes 640x480 then 1280x800, and the BDS console was captured
from the VBE framebuffer (TianoCore logo + "No bootable option").

## 2. The ladder the guest runs (gated on the device)

`startnet.cmd` (in the shared boot.wim) gains a ladder that is **gated on the
virtio-gpu device being present** - only the WinPE S3 cells' guests (the two
ramdisk and two flat cells) see a `VEN_1AF4` PCI device, so every other cell's
guest takes the original marker -> `wpeinit` -> `cmd.exe` path untouched.  The
gate retries the `Enum\PCI` scan for ~45 s (in case `wpeinit` has not finished
enumerating PnP yet) and substring-matches `VEN_1AF4` (no `/e` - the instance
key is `VEN_1AF4&DEV_1050&…`, not exactly `VEN_1AF4`).

When the device is present the guest:

1. writes `… VGPU-LADDER-START` to the journal (`C:\vgpu-s3-journal.txt`) and
   COM2; the tool probe at `[startnet] enter` echoes `powercfg PRESENT`,
   `pnputil PRESENT`, `rundll32 PRESENT`;
2. runs `powercfg /a`, `pnputil /enum-devices /class Display`,
   `pnputil /enum-devices /problem`, reads the display-class registry state and
   checks for `viogpudo.sys` / its service key; then copies the journal to every
   lettered volume;
3. echoes `VGPU-MSDD-SNAPSHOT`, waits ~15 s for the host's late frame, disables
   `ROOT\BASICDISPLAY` (`pnputil /disable-device /deviceid
   "ROOT\BASICDISPLAY" /force`), journaling `pnputil /enum-devices` before and
   after and `powercfg /a` + `powercfg /requests` with MSBDD disabled;
4. runs **three** sleep cycles (`CYCLE=1..3`): writes `… VGPU-BEFORE-SLEEP
   cycle=N`, prints `… VGPU-S3-BEFORE cycle=N` and writes `VGPU-S3-BEFORE.TXT`
   to every lettered volume, copies the journal to every volume (**before** the
   sleep attempt), runs `rundll32 powrprof.dll,SetSuspendState 0,1,0` and latches
   its exit code.  Cycles 1 and 2 write `… VGPU-AFTER-SLEEP rc=<rc> cycle=N` to
   the journal and COM2 and loop; cycle 3 falls through to the once-only
   post-sleep evidence (event-log query, MSBDD re-enable with its
   `pnputil /enum-devices` and `powercfg /a`, the `VGPU-FINAL-START` snapshot);
5. before any stop marker is echoed, writes the clean one-pass snapshot to every
   volume: `VGPU-FINAL-START`, the whole journal, the cycle-3
   `VGPU-AFTER-SLEEP rc=<rc> cycle=3` line and `VGPU-LADDER-DONE`
   (`vgpu-s3-final.txt`); then echoes the cycle-3 `VGPU-AFTER-SLEEP` and
   `VGPU-LADDER-DONE` to the journal and COM2, prints `… VGPU-S3-AFTER rc=<rc>`,
   writes `VGPU-S3-AFTER.TXT` and `VGPU-LADDER-DONE.TXT` and copies the journal
   again.

The host reads the journal **back out of the disk image bytes** (the guest copies it
to every lettered volume; the host scans the cell's image for `=== powercfg /a ===`
and reads a 64 KiB window from the anchor) - the ramdisk cells' `winpe.img`, and
the flat cells' FAT32 ESP mounted at `S:`.  This is the guest's own output - the
verdict source.  The read-back window also contains NUL padding and FAT
directory/file residue, so `VGPU-S3-BEFORE` / `VGPU-S3-AFTER rc=0` appear in the
raw file without being journal rows; the journal proper ends at
`VGPU-LADDER-DONE`.  The host anchors on `VGPU-FINAL-START` when present
(falling back to `VGPU-LADDER-START` for the early-snapshot scan).

## 3. The measured guest output

The verdict is the guest's own journal (read back from the disk image bytes) and
its screen echo.  The current passing cells report:

* **Device and driver**: the device enumerates
  `PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`; after `pnputil /remove-device
  /deviceid "PCI\VEN_1AF4&DEV_1050"` + `pnputil /scan-devices` it is the *Red
  Hat VirtIO GPU DOD controller*, Display class, `Status: Started`, `Driver
  Name: oem0.inf`; `viogpudo.sys PRESENT`; the `VioGpuDod` service exists
  (`ImagePath=\SystemRoot\System32\drivers\viogpudo.sys`, Start=3, Owners
  `oem0.inf`); the Display class key carries `InfSection=VioGpuDod_Inst` and
  `MatchingDeviceId=PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`.
* **`powercfg /a`, ramdisk cells**: `Standby (S3)` is listed with
  *"Windows Preinstallation Environment does not support this standby state."*
  only - no "Graphics" line; `powercfg /requests` is `None` for DISPLAY/SYSTEM/
  AWAYMODE/EXECUTION.
* **`powercfg /a`, flat cells**: `The following sleep states are available on
  this system: Standby (S3)`; S1/S2 (firmware), Hibernate, S0 Low Power Idle,
  Hybrid Sleep and Fast Startup are unavailable for the usual reasons; no
  "Windows Preinstallation Environment" line.  `SystemStartOptions =
  NOEXECUTE=OPTOUT  FVEBOOT=2650112  NOVGA` (no MININT),
  `SystemSetupInProgress = 0x1`.
* **Journal markers**: every cell carries the **nine** markers
  `VGPU-BEFORE-SLEEP cycle=1/2/3`, `VGPU-AFTER-SLEEP rc=0 cycle=1/2/3`,
  `VGPU-LADDER-START`, `VGPU-LADDER-DONE` and `=== powercfg /a ===`, plus the
  clean one-pass snapshot header `VGPU-FINAL-START`; every `assertion_*.txt`
  reports `WINPE ASSERTION: PASS`.
* **The flat cells really sleep and resume three times**: flat VT-x has 3x
  `S3 IO: OUT 0xB004 <- 0x2401`, `S3 ENTRY: parking 1 AP(s)`, `S3 RESUME:
  boot-script dispatch`, `S3 resume: 1/1 AP(s) parked`, `S3 resume: BSP
  re-launched into VMX non-root` and the ring-0 16-bit transfer / VM86
  wake-guest entry; flat AMD-V has 3x `S3 WAKE: stage 3`, `S3-SVM: post-reset
  entry`, `S3-SVM: AP re-park: 1/1 AP(s)`, `S3-SVM: VMRUN -> guest at CS:IP
  0100:0000` and `gdt2=0xCF93000000FFFF` in the publish read-back; each has one
  `banner:` (a single boot, no reboot).
* **The ramdisk cells** run the same three-cycle ladder; under the WIM boot
  `SetSuspendState` returns rc=0 without an `SLP_EN`; their journals and
  asserts carry the nine markers too.

**`rc=0` is rundll32's exit code, not `SetSuspendState`'s return value.**  On
the host's `powrprof.dll` (Server 2025 - the same binary the WinPE media gets
injected) `SetSuspendState(Hibernate, Force, WakeupEventsDisabled)` at RVA
0x4480 calls `NtInitiatePowerAction(PowerActionSleep=2, PowerSystemSleeping1=2,
Flags=0x80000003, FALSE)` (0x1800044d8-0x180004502) and returns TRUE only when
that returns 0; otherwise it converts the NTSTATUS to a Win32 error, calls
SetLastError and returns FALSE (0x18000451a-0x18000453e).  `rundll32` does not
propagate the BOOLEAN - its process exit code is 0 either way - so
`VGPU-AFTER-SLEEP rc=0` says the rundll32 call returned, not that the sleep
succeeded.  The refusal evidence is the absence of an `SLP_EN` PM1a write (and
the kernel's own `powercfg /a` reasons); the ladder's rc is a completion
marker only.

The historical `powercfg /a`, driver-state and journal captures behind these
statements are in History notes §§3.1-3.22.

## 4. What this proves, and what it does not

**Proved (emulator-only, by the guest's own output):**

* the patch-0018 virtio-vga presents the INF's exact hardware ID
  `PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`, and the device-gated ladder
  runs only when the device is present (`[vgpu-ladder] gate VG=1`);
* `powercfg`, `pnputil`, `rundll32` and `wevtutil` are available in the
  injected WinPE media; `powercfg /a`, `/requests`, `/lastwake`,
  `/devicequery wake_armed`, `/getactivescheme`, `pnputil /enum-devices`
  (class Display, problem, deviceid) and `pnputil /enum-drivers` all ran (the
  `wevtutil` channel opens fail because the image ships no event-log files);
* **`viogpudo` binds**: after `pnputil /remove-device /deviceid
  "PCI\VEN_1AF4&DEV_1050"` + `pnputil /scan-devices` the device is the *Red Hat
  VirtIO GPU DOD controller*, Display class, `Status: Started`, `Driver Name:
  oem0.inf`; `viogpudo.sys PRESENT`; the `VioGpuDod` service exists; the
  Display class key carries `InfSection=VioGpuDod_Inst` and
  `MatchingDeviceId=PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`;
* **the virtio-gpu stack is up**: both queues enabled, `DRIVER_OK`, the VGA
  handoff, and a scanout resource painted with the desktop/console; stage 4
  screen and stage 5b pass;
* **the "Graphics" blocker is cleared by the virtio-vga handoff**:
  `powercfg /a` on the ramdisk cells lists S3 with only the WinPE policy
  reason, and on the flat cells offers `Standby (S3)`; `powercfg /requests`
  has `DISPLAY: None`; MSBDD still reports `Status: Started` and is not a
  blocking display path;
* **the flat cells complete real S3 cycles three times on both back-ends**:
  `SLP_EN`+`SLP_TYP=1`, platform reset, hypervisor re-arm, AP re-park, guest
  resume, `VGPU-AFTER-SLEEP rc=0`, `VGPU-LADDER-DONE`, `WINPE ASSERTION: PASS`;
  the verdict is the guest's own journal, and the guest runs a single boot
  (one `banner:`);
* the **ramdisk cells** pass the three-cycle ladder (nine markers) on both
  back-ends; under the WIM boot `SetSuspendState` returns rc=0 and writes no
  `SLP_EN`, so they prove the bound device and the ladder/sleep call, not a
  resume.

**Not proved:**

* **any S3 sleep or resume under WinPE on the ramdisk cells** - a WIM boot
  cannot clear the kernel's WinPE sleep policy: their three cycles are ladder
  calls with rc=0 and no `SLP_EN`.  The flat (`winpe off`) cells do complete
  real S3 cycles on both back-ends;
* **anything beyond three suspend/resume cycles per cell**;
* **a full Windows installation** - every cell is WinPE;
* **anything on real hardware** - the cells are Bochs 3.1 with a modelled
  virtio-gpu function and a modelled Penryn/K8 CPU.

**What the Linux S3 arms prove instead.**  `boot-linux-s3` (VT-x) and
`boot-linux-amd-s3` (SVM) are real-OS S3 cycles: the OS writes `mem` to
`/sys/power/state`, the `SLP_EN` write is trapped and not resumed, the package
resets, the firmware/backend rebuilds and re-parks the AP, the guest resumes at
its own waking vector and brings CPU1 back (`S3INIT: WAKE-OK`,
`GUEST: S3-OK cpu1_online=1 online=[0-1]`, `GUEST: DONE`).  They are the
`Linux` half of the four-cell matrix in `CI.md`; the WinPE cells prove the
ladder, the bound virtio-gpu driver and (on the flat cells) the real WinPE S3
cycle (the `WinPE` half).  See `CI.md` "The four-cell S3 matrix".

## 5. The AMD-V WinPE S3 cell

The same ladder and the same five-marker stage-5 gate run on the AMD-V cell
(`turion64_tyler`, 2 vCPUs, 3072 MB), required:
`REQUIRED: WinPE S3 / AMD-V: 2-CPU WinPE on turion64_tyler (AMD-V + virtio-gpu
S3, merged)`.

It is **green**: the AMD-V ramdisk cell passes all five stages (console,
marker, `NPROC=2`, `[AP-PARKED]` + `[AP-START]`, and the guest's own S3 journal
- nine markers for the three-cycle ladder), and the flat AMD-V cell adds the
real S3 cycle on SVM.  Both AMD-V WinPE cells and both VT-x cells pass three
cycles each: the wake page is rebuilt in place at every S3 entry (without
touching the root stack) and the journal is read from a clean one-pass
snapshot (`VGPU-FINAL-START`).  The flat AMD-V wake path depends on:

* `SvmS3BuildWakeVmcb` setting the real-mode wake `CS.selector = (vector >> 4)
  & 0xFFFF` alongside `CS.base = vector & 0xFFFF0` and `IP = vector & 0xF` -
  the same real-mode CS a reset entry and the AP SIPI give;
* `SvmHostInstallNmiGate` treating "installed" as the **live** IDTR being the
  gate copy (not the RAM `mSvmHostNmiReady` flag), and admitting the wake
  stub's `base 0 / limit 0xFFFF` sentinel, so the AP's NMI doorbell after
  resume is taken through a valid long-mode gate;
* the flat AMD-V assert passing `-SvmMode` so stage 1/3 use the SVM evidence
  (gate SELECTED=SVM, identity map, EBS handoff, MADT pin, first #VMEXIT)
  rather than the VT-x KAT/VMX lines.

The **ramdisk** AMD-V WinPE cell proves the same things as the VT-x one: an
SVM-booted WinPE guest, 2 CPUs, the device-gated ladder and its journal.  The
**flat AMD-V cell** proves the full S3 cycle on SVM, with viogpudo bound and
the guest's own journal; the ramdisk cell stays required as the ladder/device
cell.  The AMD-V identity-map and deferred-launch history is in
[SVM_IDENTITY_MAP_PDPT.md](SVM_IDENTITY_MAP_PDPT.md) and in History notes §5.

## 6. Findings and follow-ups

1. **Device binding.**  The subsystem-ID words are in the right registers; the
   guest enumerates the INF's exact hardware
   ID and PnP matches `oem0.inf` / `viogpudo.inf`.  The WinPE ADK 26100+ PnP
   regression leaves the device at Problem 18 (`CM_PROB_REINSTALL`) /
   `0xC0000493` (`STATUS_PNP_REBOOT_REQUIRED`); the documented workaround
   (`pnputil /remove-device /deviceid "PCI\VEN_1AF4&DEV_1050"` + `pnputil
   /scan-devices`, then a 60 s poll for `viogpudo.sys` with a `drvload`
   fallback) installs it.  `assert-winpe.ps1` **stage 5b** requires the bound
   device in both WinPE S3 cells.
2. **The "Graphics" display-stack blocker is removed by the virtio-vga
   handoff**, not by binding viogpudo alone.  "Graphics" is not a power request
   (`powercfg /requests` is `DISPLAY: None`): with the boot display on the
   Microsoft Basic Display path it stays; once viogpudo is the VGA-class
   primary display and takes the POST display over, it is gone.  MSBDD still
   reports `Status: Started`, but it is not a blocking display path.
3. **S3 in WinPE**: under the WIM/ramdisk boot the kernel's WinPE power policy
   (`InitIsWinPEMode` from the BCD `winpe` element) alone refuses S3, and
   `winpe off` on the ramdisk boot bugchecks (STOP 0xF8
   `RAMDISK_BOOT_INITIALIZATION_FAILED`).  The working route is a flat
   (non-ramdisk) WinPE boot: the WIM is applied to an NTFS partition and booted
   from there with `winpe off`; the kernel and drivers stay genuine (no
   `InitIsWinPEMode` patch, no kernel hook, no KD flag flip).  The image's
   userland runs `startnet.cmd` via the `Winlogon\Shell` cmd; the real session
   binaries are in the image, only `explorer.exe` is absent.  The flat cells
   are the real WinPE S3 cycle; the ramdisk cells stay required as the
   device/ladder cells.
4. **The event log is not a source of evidence in this WinPE.**  The Event Log
   service is running, but the image ships `winevt\Logs` empty and no channel
   files; `wevtutil qe System/Application` returns "The system cannot find the
   file specified." and Kernel-Boot "The specified channel could not be found."
   The user-mode PnP install log (`X:\Windows\INF\setupapi.dev.log`) is the
   place to look for future PnP failures; it is not captured yet.
5. **The virtio-gpu emulation is complete for this arm**: queue size maximum
   128, select-aware feature word, 64 descriptors / 128 KiB / 4096 attach
   entries, `backing_read()` transfer with QEMU's offset semantics, dual
   LFB/scanout capture outputs, the PCI status Capabilities List bit, the
   config vector and `num_scanouts` on reset, and 24-byte display-info entries.
   `assert-winpe.ps1` stage 5b requires the queues and `DRIVER_OK`.
6. **`rc=0` from the ladder is completion, not proof of sleep** (§3).  The
   verdict on a real cycle is the `SLP_EN` write and the guest's resume and
   journal, not rundll32's exit code.

**Open follow-ups:**

* anything beyond three suspend/resume cycles per cell, a full Windows
  installation, and real hardware (silicon);
* capture `X:\Windows\INF\setupapi.dev.log` for future PnP failures in WinPE.

The run-by-run findings and follow-up history - including the defects fixed
along the way - is in History notes §6.

## 7. Files

* `hw/bochs/patches/0018-virtio-gpu-2d-device.patch` - the virtio-gpu device
  as a **virtio-vga** (1AF4:1050 class 0x030000; BAR0 16 MiB linear
  framebuffer, BAR1 virtio MMIO, BAR2 Bochs VBE DISPI; `BX_VIRTIO_GPU_RGB`
  = VBE LFB, `BX_VIRTIO_GPU_SCANOUT_RGB` = scanout resource; §1.4) with its
  subsystem-ID words (§1.1) and the queue-size / feature / backing / transfer /
  status / config-vector fixes (§1.4).
* `hw/bochs/patches/SHA256SUMS` - the 0018 hash (`15E46E94...`).
* `.github/workflows/winpe.yml` - the two ramdisk WinPE S3 cells (VT-x and
  AMD-V) and the two flat (`winpe off`) cells: the virtio-gpu env gate, the
  PnP-regression workaround (remove + rescan + poll + `drvload` fallback), the
  powercfg/pnputil/wevtutil ladder with the ROOT-bus / MiniNT / Winlogon-Shell
  probes, the virtio-vga display-stack experiment (no pcivga;
  `BX_VIRTIO_GPU_RGB` + `BX_VIRTIO_GPU_SCANOUT_RGB` captures; journal-driven
  `VGPU-CONSOLE-SNAPSHOT` early frame inside its 15 s wait and journaled
  `VGPU-MSDD-SNAPSHOT` late frame; `ROOT\BASICDISPLAY` before/after the PnP
  workaround; the MSBDD disable/re-enable probe; frame selection by non-black
  pixel fraction; `console_*_late.png` as the other source), the per-cell
  journal read-back, `-S3Journal` + `-RequireS3`, the three-cycle ladder
  (`VGPU-BEFORE-SLEEP cycle=N` / `VGPU-AFTER-SLEEP rc=<rc> cycle=N`), the
  clean one-pass read-back snapshot (`VGPU-FINAL-START` + journal + cycle-3
  AFTER-SLEEP + `VGPU-LADDER-DONE` written to every volume before any stop
  echo), `Find-DiskJournal` anchoring on `VGPU-FINAL-START` first, and the
  60 s grace on the COM2 cycle-3 AFTER-SLEEP fallback.  The flat cells' journal
  read-back is the FAT32 ESP mounted at `S:`; the BCD `winpe off` option is
  used only by the flat cells (on the ramdisk boot it bugchecks, STOP 0xF8).
* `hw/svm/SvmS3.c` - `SvmS3BuildWakeVmcb` wakes the guest at its stashed vector
  with `CS.selector = vector >> 4` (plus base/IP), matching the AP SIPI and
  reset shape.
* `hw/svm/SvmHost.c` - `SvmHostInstallNmiGate` rebuilt from the **live IDTR**
  (not the RAM `mSvmHostNmiReady` flag), admitting the wake stub's
  base-0/limit-0xFFFF sentinel.
* `hw/s3/S3Resume.c` - `S3WakeChainPublishEx` rebuilds the wake page in place at
  every S3 entry (`S3WakeBuildPage(..., Fresh=FALSE)`: stub code/far pointers,
  GDT, GDTR, IDTR, stack field, PML4) without zeroing it: the OS overwrites the
  GDT copy between cycles and the BSP root stack IS the page's stack area after
  a wake-chain resume; `S3WakeChainEntry` restores the FACS to the guest's
  vectors; the PI re-arm / AP park fixes are in `docs/S3_VTX_AP_RESUME.md` §8.
* `.github/scripts/assert-winpe.ps1` - stage 5 (the nine journal markers:
  `VGPU-LADDER-START`, `BEFORE-SLEEP` / `AFTER-SLEEP rc=0` for cycles 1, 2, 3,
  `VGPU-LADDER-DONE`, `=== powercfg /a ===`) and stage 5b (viogpudo bound:
  `SUBSYS_11001AF4`, `viogpudo.sys PRESENT`, `VioGpuDod` service key,
  Display-class binding, `Status: Started`, no Problem Code, and the virtio
  stack up: `virtio-gpu: queue 0 enabled`, `queue 1 enabled`,
  `virtio-gpu: DRIVER_OK` in the Bochs log).  The flat AMD-V assert passes
  `-SvmMode` so stage 1/3 use the SVM evidence (gate SELECTED=SVM, identity
  map, EBS handoff, MADT pin, first #VMEXIT), not the VT-x KAT/VMX lines.
* The flat WinPE S3 cells in `winpe.yml` are `REQUIRED` (flat VT-x and flat
  AMD-V, no `continue-on-error`); the two ramdisk WinPE cells and both Linux S3
  arms stay required.
* Design/verdict references: [WINPE_S3.md](WINPE_S3.md) (the guest refuses S3
  and its FACS-vector analysis),
  [WINPE_VGPU_S3_DEADEND.md](WINPE_VGPU_S3_DEADEND.md) (the earlier dead-end
  verdict), [SVM_IDENTITY_MAP_PDPT.md](SVM_IDENTITY_MAP_PDPT.md)
  (the AMD-V cell's defects), `CI.md` "The four-cell S3 matrix".
* Captured artefacts from the CI runs: see History notes §7.

## History notes

This section is the provenance record for the current-state body: the project
dates, commit hashes and CI run IDs the body no longer carries, the run-by-run
measured narrative that established it, and the older text of the sections this
cleanup replaced.  Sections here keep the numbering they had when they stood in
the body (`§3.4`, `§5`, ...), so references in the preserved text resolve within
this section.  The text is historical: where it says "current", "now" or
"open", it describes the state at the time, not the current state.

### Provenance moved out of the body

The run table that summarised every run, first to last, and the dated narrative
that followed it in the body:

| run (commit) | subsystem ID | PnP state | `powercfg /a` S3 | `SetSuspendState` |
|---|---|---|---|---|
| 49842423562 (`3fcf210`), 2026-12-16 | `SUBSYS_1AF41100` (swapped) | Problem 28, no INF match | WinPE + Graphics | rc=0, no sleep |
| 50384596883 (`71a60e0`), 2026-12-18 | `SUBSYS_11001AF4` | matched `oem0.inf`, Problem 18 / `0xC0000493` | WinPE + Graphics | rc=0, no sleep |
| 50394889870 (`958365b`), 2026-12-18 | `SUBSYS_11001AF4` | **bound**: Red Hat VirtIO GPU DOD controller, Display class, Status Started, `oem0.inf`; `viogpudo.sys` + `VioGpuDod` service | **WinPE + Graphics** (unchanged) | rc=0, no sleep (no `SLP_EN`) |
| 50403529153 (`656e5b6`), 2026-12-18 (BCD `winpe off`) | `SUBSYS_11001AF4` | ladder never ran: STOP 0xF8 `RAMDISK_BOOT_INITIALIZATION_FAILED` | n/a | n/a |
| 50409122606 (`52cb41c`), 2026-12-18 | `SUBSYS_11001AF4` | bound, Started; MSBDD Started alongside | WinPE + Graphics | rc=0, no sleep |
| 50420990579 (`00538b9`), 2026-12-19 | `SUBSYS_11001AF4` | bound, Started; runtime MSBDD disable needs a reboot | WinPE + Graphics | rc=0, no sleep |
| 50431021911 (`dc9449b`), 2026-12-19 (virtio-vga) | `SUBSYS_11001AF4` | bound, Started; VGA-class handoff; MSBDD node still Started | **WinPE only** (Graphics cleared) | rc=0, no sleep |
| 50435039825 (`31fb78d`), 2026-12-19 | `SUBSYS_11001AF4` | bound, Started; VGA-class handoff; stage 4 screen **PASS**; stage 5b **FAIL** (no queue/DRIVER_OK: PCI status lacked Capabilities List) | **WinPE only** (Graphics cleared) | rc=0, no sleep |
| 50437537090 (`2960fe9`), 2026-12-19 | `SUBSYS_11001AF4` | bound, Started; stage 4 **PASS**; stage 5b **FAIL** (virtual stack reached the modern path: reset then FAILED; no queue: msix_config read-back 0xffff, num_scanouts zeroed) | **WinPE only** | rc=0, no sleep |
| 50439536429 (`e320212`), 2026-12-19 | `SUBSYS_11001AF4` | bound, Started; **virtio-gpu works**: queues, `DRIVER_OK`, handoff, scanout shows the console; stage 4 **PASS**; ladder **stalls after the PnP workaround** (journal stops at `Scan complete.`; stage 5/5b FAIL) | **WinPE only** | n/a (ladder did not reach it) |
| 50443489227 (`a7baabf`), 2026-12-19 | `SUBSYS_11001AF4` | VT-x cell **GREEN** (stages 1-5, 5b; queues + `DRIVER_OK`; no scanout this run); AMD-V: ladder done, boot step failed on a PowerShell self-copy in the alt-frame code | **WinPE only** (Graphics cleared) | rc=0, no sleep |
| 50446117702 (`bed0483`), 2026-12-19 | `SUBSYS_11001AF4` | VT-x: **stall + 1 GB log flood** (5,478,166 `used push q=0 head=0 len=0` at one emulated timestamp): the **vring_desc flags/next offsets** were 2 bytes off, so command chains stopped at the head, the responses were never written and the driver retried; stage 5/5b FAIL | **WinPE only** | n/a |
| 50452014013 (`2f8476f`), 2026-12-19 | `SUBSYS_11001AF4` | VT-x: **flood persists** after the ring-offset fix (1,047 MB artifact; 5,477,712 used pushes at one timestamp; heads 2310/31992 then 0; no `ctrl cmd`; stage 5/5b FAIL; 1824 s) | **WinPE only** | n/a |
| 50456890810 (`0a32b37`), 2026-12-19 | `SUBSYS_11001AF4` | VT-x: stage 5b PASS (bounded drain; **hollow**: the dump shows q0 `desc=avail=used=0xbfee0000` - the queue address masks dropped bytes 0-1); AMD-V: boot green, stage 5b FAIL (the driver never touched the device: no virtio-gpu register access in the log; later shown to be the host stopping the guest before the driver ran - §3.18) | **WinPE only** | rc=0, no sleep |
| 50460062730 (`8dd24a9`), 2026-12-19 | `SUBSYS_11001AF4` | VT-x: **green** (stages 1-5, 5b; the mask fix works: the ring is right, `SET_SCANOUT`... n/a, `ctrl cmd 0x0100` processed, ISR read; no `CreateResource` yet - the handoff does not run); AMD-V: boot green, stage 5b FAIL (no virtio-gpu access; same stale-journal early stop - §3.18) | **WinPE only** | rc=0, no sleep |
| 50508833570 (`807aa67`), 2026-12-19 | `SUBSYS_11001AF4` | VT-x: **green**; AMD-V: stage 5b FAIL - the "bound, Started, `oem0.inf`" evidence was the VT-X journal in the shared `winpe.img`'s freed clusters (the AMD-V capture: one AMD2 line, then the VTX2 journal); the host stopped the AMD-V guest at `+829 s`, 2 s after the ladder started, before the PnP workaround (the driver never ran). §3.18 | **WinPE only** | n/a |
| 50548118050 (`23d23d4`), 2026-12-20 (flat VT-x) | `SUBSYS_11001AF4` | flat boot: **full S3 cycle PASS** - `Standby (S3)` offered, `SLP_EN`+`SLP_TYP=1`, platform reset, VMX re-arm, AP re-park, guest resumes; `VGPU-AFTER-SLEEP rc=0`, `VGPU-LADDER-DONE`; `WINPE ASSERTION: PASS` (assert still `continue-on-error`) | **Standby (S3)** (no WinPE line) | rc=0; real S3 resume |
| 50579646840 (`36bd96b`), 2026-12-20 (flat AMD-V) | `SUBSYS_11001AF4` | flat AMD-V: entry + FACS 16-bit transfer + wake chain + AP re-park + `VMRUN` ok; guest **triple-faults** at `rip=0x675` (`GDTR 0x0/0x0`): wake VMCB `CS.selector=0`; stage 4 + 5b PASS, stage 5 FAIL; also `-SvmMode` missing from the flat AMD-V assert. §3.21 | **Standby (S3)** | rc=0; resume died in the guest |
| 50632822206 (`43c46a1`), 2026-12-20 (flat AMD-V, required assert) | `SUBSYS_11001AF4` | flat AMD-V (wake selector `d24a76c` fixed): guest **resumes** (`VMRUN` at 0x1000, PM1 `0xB004<-0x1`, Windows idle on both CPUs) and the OS starts the AP; the host **resets** in the AP NMI doorbell (`AsmSvmStgi` with IDTR `0/0xFFFF`, stale `mSvmHostNmiReady`) - stage 4 + 5b PASS, stage 5 FAIL (journal lacks 3 markers), boot step success. §3.21 | **Standby (S3)** | rc=0; guest resumed; host reset during AP start |
| 50643103693 (`10b8e22`), 2026-12-20 (flat AMD-V, NMI gate fix) | `SUBSYS_11001AF4` | flat AMD-V: **full S3 cycle PASS** - wake, guest resumes, AP doorbell through the rebuilt host gate (`[AP-RUN]`, `[AP-VV]`, `[AP-START]`), `VGPU-AFTER-SLEEP rc=0`, `VGPU-LADDER-DONE`; `WINPE ASSERTION: PASS` (flat VT-x and flat AMD-V asserts required) | **Standby (S3)** | rc=0; real S3 resume |
| 50714417951 (`fd88f7d`), 2026-12-21 (all four cells, **three cycles**) | `SUBSYS_11001AF4` | ramdisk VT-x/AMD-V and flat VT-x/AMD-V all **PASS**: nine-marker journals (BEFORE/AFTER cycle 1..3 + LADDER-START/DONE/powercfg), three real S3 resumes on the flat cells; clean one-pass journal snapshot (`VGPU-FINAL-START`) fixes the raw-window read-back; flat AMD-V wake page rebuilt in place at each S3 entry - never zeroing the root stack. §3.22 | **Standby (S3)** | rc=0; **3** real S3 resumes (flat) |

**2026-12-16 (run 49842423562, `3fcf210`) - the first measurement.**  The
subsystem ID was written to the wrong config registers (0x2C/0x2E swapped), so
the guest enumerated `SUBSYS_1AF41100`; PnP matched no INF and the device
stayed at Problem 28 (`CM_PROB_FAILED_INSTALL`, `0xC0000490`).  `viogpudo`
never bound; `powercfg /a` refused S3 for "Windows Preinstallation Environment"
and "Graphics"; `SetSuspendState` returned rc=0 with no `SLP_EN` write.  That
run's journal output is kept in §3.2/§3.3 as the first counterfactual.

**2026-12-18a (run 50384596883, `71a60e0`) - the subsystem-ID fix.**  The guest
enumerated `SUBSYS_11001AF4` and PnP matched `oem0.inf` / `viogpudo.inf` - but
the device was left at **Problem 18 (`CM_PROB_REINSTALL`) / Problem Status
`0xC0000493` (`STATUS_PNP_REBOOT_REQUIRED`)**: the known WinPE ADK 26100+ PnP
regression (Microsoft's own `ROOT\KDNIC` shows the same flag), which WinPE can
never clear because it never reboots.  `viogpudo.sys` was not installed, no
service key existed, the Display class was empty.  `powercfg /a` still refused
S3 for "Windows Preinstallation Environment" and "Graphics"; `powercfg
/requests` showed `DISPLAY: None`; `SetSuspendState` returned rc=0 without
sleeping.  The event log was queried and is unavailable in this WinPE (the
Event Log service runs, the `winevt\Logs` directory is empty).  The documented
PnP workaround - remove the problem node, rescan - was added to the ladder.

**2026-12-18b (run 50394889870, `958365b`) - the workaround binds viogpudo.**
`pnputil /remove-device /deviceid "PCI\VEN_1AF4&DEV_1050"` + `pnputil
/scan-devices` made PnP install the matched driver: the device is **Red Hat
VirtIO GPU DOD controller**, Class Display, `Status: Started`, `Driver Name:
oem0.inf`; `viogpudo.sys PRESENT`; the `VioGpuDod` service exists (Type 1,
Start 3, `\SystemRoot\System32\drivers\viogpudo.sys`, Owners `oem0.inf`); the
Display class key `{4d36e968-...}\0000` carries `InfSection=VioGpuDod_Inst`
and `MatchingDeviceId=PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`.  Both
WinPE cells passed **stage 5b** (§4).

**2026-12-18c (run 50403529153, `656e5b6`) - clearing the BCD `winpe` flag breaks the WinPE boot.**
With `bcdedit /store EFI\Microsoft\Boot\BCD /set {default} winpe off` the guest passed stages 1-3 and then
bugchecked before any user mode: the screen shows *"Stop code: RAMDISK BOOT INITIALIZATION FAILED"*
(0xF8), the disk marker was never written, and no journal exists.  The `winpe` element (it
puts the WinPE marker into the load options and sets the kernel's `InitIsWinPEMode`) is required
for the ramdisk/WIM boot, so the WinPE power-policy reason cannot be removed under a WIM boot.
The BCD experiment was reverted; the ladder now journals the root devices, `Control\MiniNT` and the
Winlogon `Shell` so the remaining paths can be chosen with evidence (§6).

**2026-12-18d (run 50409122606, `52cb41c`) - green, with the display-stack probes.**
The BCD experiment is reverted; both WinPE cells pass stages 1-5 and stage 5b.
The new probes show **MSBDD started** (`ROOT\BasicDisplay\0000`, Microsoft
Basic Display Driver, Class System, `basicdisplay.inf`), **viogpudo started**
on the virtio-gpu, the runtime `Control\MiniNT` key present (empty) and the
Winlogon `Shell` = `cmd.exe /k start cmd.exe` (§3.7).  So "Graphics"
coexists with both display drivers started; it is not cleared by binding
viogpudo.

**2026-12-18e (run 50431021911, `dc9449b`) - the virtio-vga handoff clears "Graphics".**
The WinPE cells now drop `slot1=pcivga`; patch 0018 is a virtio-vga (class
0x030000, BAR0 16 MiB linear framebuffer, BAR1 virtio MMIO, BAR2 Bochs VBE
DISPI) and OVMF's `QemuVideoDxe` binds it as "QEMU VirtIO VGA".  In the
guest viogpudo binds as the VGA-class primary display and takes the POST
display over: `powercfg /a` now lists **Standby (S3) -> "Windows
Preinstallation Environment does not support this standby state." only** -
the "An internal system component has disabled this standby state.
Graphics" reason is **gone** (S1/S2 too).  `ROOT\BasicDisplay\0000` still
shows `Status: Started`, but it is not a blocking display path.
The sleep attempt still writes no `SLP_EN`: with "Graphics" cleared, the
**WinPE power policy alone** refuses S3 under the WIM boot (the `winpe` BCD
flag, `InitIsWinPEMode`; `winpe off` bugchecks the ramdisk boot, 50403529153).
The stage-4 screen frame was **black**, which exposed a real defect in the
virtio-gpu emulation: the driver's virtio stack never came up (the device
read `QueueSize` 0 before the driver wrote it, so
`vio_modern_query_vq_alloc` returned `STATUS_NOT_FOUND`; no `queue_enable`,
no `DRIVER_OK`, no scanout) - and had it come up, the resource backing
(4096 pages) and `TRANSFER_TO_HOST_2D` (read from guest physical `offset`
instead of the attached pages) were wrong, and the capture preferred the
scanout resource over the VBE framebuffer (`UsePhysicalMemory=0` in the
viogpudo INF: the driver renders into its own memory, so the VBE
framebuffer the capture read was black).  This commit fixes the emulation
(queue size maximum, feature-word select, 64-descriptor/128 KiB commands,
4096 attach entries, backing-list transfer, dual LFB/scanout capture), makes
the host snapshots journal-driven (COM2 does not carry the guest's cmd
echoes) and makes stage 5b require the virtio queues and `DRIVER_OK`
(`§3.8`).

**The S3 refusal is unchanged, and viogpudo did not clear "Graphics".**
`powercfg /a` still lists `Standby (S3)` ->
`Windows Preinstallation Environment does not support this standby state.`
and `An internal system component has disabled this standby state.` /
`Graphics`; `powercfg /requests` is still all `None` for DISPLAY/SYSTEM/
AWAYMODE/EXECUTION; the ladder's `SetSuspendState 0,1,0` returned rc=0 and
COM2 still shows only the two non-sleep PM1a writes (`SLP_TYP=0`, no
`SLP_EN`).  The "Graphics" reason is therefore not about the virtio-gpu
driver being absent or unbound (it is bound and started) - it is the
display-stack/power-manager policy reason (the boot display is the Microsoft
Basic Display path on the Bochs VGA, not a D3-capable full WDDM driver; §6).
The WinPE policy reason has a clear lever: the BCD `winpe` element (§6).

**What the ladder proves** (guest's own journal, read back out of
`winpe.img`): the patch-0018 device is seen by the guest, `powercfg`,
`pnputil`, `rundll32` and `wevtutil` are present, `powercfg /a` and the device
probes ran, the PnP workaround removed and re-enumerated the device, the
pre-sleep journal copy reached the disk, `VGPU-BEFORE-SLEEP` was written,
`SetSuspendState 0,1,0` was **called and returned rc=0**, `VGPU-AFTER-SLEEP
rc=0` and `VGPU-LADDER-DONE` were written, and the post-sleep journal copy
reached the disk.

**What it does not prove:** that WinPE can sleep or resume, that a different
display configuration would clear the "Graphics" entry, or anything about
hardware.  The actual S3 cycle (`SLP_EN` trap -> package reset -> resume ->
`S3-OK`) is proved by the Linux arms `boot-linux-s3` / `boot-linux-amd-s3` and
the synthetic `boot-ovmf-s3` arm; see `CI.md` "The four-cell S3 matrix
(2026-12-16)" and `WINPE_S3.md`.

### Old §1 text (including the run record in §1.4)

The old §1.1-§1.4 as written before this cleanup:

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

### 1.4 The virtio-vga (2026-12-19): one display device, viogpudo takes the boot display over

**Why.**  Run 50409122606 (`52cb41c`) showed two display drivers started at
once: `ROOT\BasicDisplay\0000` (Microsoft Basic Display Driver,
`basicdisplay.inf`, Class System) on the Bochs VGA's firmware framebuffer and
the virtio-gpu's viogpudo.  The "Graphics" S3 reason survived a bound, started
viogpudo.  The runtime attempt to disable MSBDD (run 50420990579, `00538b9`) is
a dead end: `pnputil /disable-device /deviceid "ROOT\BASICDISPLAY" /force`
answers "System reboot is needed to complete configuration operations!", the
device stays `Status: Started`, `powercfg /a` is unchanged and the sleep
attempt still writes no `SLP_EN` (§3.7); re-enable then says "Device is
already enabled".  WinPE cannot stop the boot display without a reboot.

**The handoff viogpudo never got.**  viogpudo's `CheckHardware` does
`SetVgaDevice(Header.SubClass == PCI_SUBCLASS_VID_VGA_CTLR)`, and `StartDevice`
only calls `DxgkCbAcquirePostDisplayOwnership` when `IsVgaDevice()`; the driver
also sets `SupportNonVGA = IsVgaDevice()` (WDK: TRUE means the driver supports
releasing the POST display ownership via
`DxgkDdiStopDeviceAndReleasePostDisplayOwnership`).  With the old class
`0x030200` (3D controller) none of that ran: viogpudo was a second, non-VGA
adapter and MSBDD stayed the boot display.

**What the firmware needs.**  OVMF's `QemuVideoDxe` has the table entry
(class VGA, 1AF4:1050) -> "QEMU VirtIO VGA" (`QEMU_VIDEO_BOCHS_MMIO`): it
drives the Bochs VBE DISPI at **BAR2** (registers at 0x500) and maps **BAR0**
as the GOP's linear framebuffer.  OVMF's `Virtio10Dxe` deliberately skips
VGA-class 0x1050 ("leave virtio-vga to QemuVideoDxe, support only
virtio-gpu-pci here").  So a virtio-vga needs exactly a Bochs VBE DISPI plus a
linear framebuffer - which is what the Bochs VGA (`vga.cc`) already implements
for OVMF today.

**The change (patch 0018 rewritten as a virtio-vga; WinPE cells only).**

* PCI: 1AF4:1050, class **0x030000** (VGA), SUBSYS_11001AF4, rev 01.
* BAR0 = 16 MiB linear framebuffer (32-bit prefetchable); BAR1 = 16 KiB modern
  virtio MMIO (the four caps point at BAR1); BAR2 = 4 KiB Bochs VBE DISPI
  MMIO (VBE regs at 0x500, ID reads `0xB0C5`, `VIDEO_MEMORY_64K` = 256, the
  EDID region reads 0xff so OVMF's magic check falls back to its built-in
  mode list).
* A periodic capture (`BX_VIRTIO_GPU_RGB`, `BX_VGA_GEOM` geometry): the
  virtio-gpu scanout resource once the driver has set one, otherwise the VBE
  linear framebuffer (firmware boot manager, MSBDD, the WinPE console).
* The WinPE cells' bochsrc **drops `slot1=pcivga`** (there is one display
  device, the virtio-vga); `BX_VIRTIO_GPU_RGB` replaces `BX_VGA_RGB`; the
  `BX_VIRTIO_GPU=1` gate is unchanged.
* Ladder: a `VGPU-CONSOLE-SNAPSHOT` marker before the PnP workaround (with a
  ~15 s ping wait) so the host copies the console from the VBE framebuffer
  **before** the handoff; the MSBDD snapshot is kept as a late frame
  (evidence only); `ROOT\BASICDISPLAY` is journaled before and after the
  workaround.
* Boot steps: the early snapshot is the stage-4 screen frame (the console on
  the boot framebuffer); the late frame is rendered to `console_*_late.png`.

**What the next run has to show.**  The firmware path is validated locally
(OVMF-winpe.fd + the new device, no pcivga, no disk): `QemuVideo: QEMU VirtIO
VGA detected`, `Using mmio bar @ 0x81004000`, BochsID accepted, VBE modes
640x480 then 1280x800, and the BDS console was captured from the VBE
framebuffer (TianoCore logo + "No bootable option").  In the guest the
questions are: does viogpudo (now VGA-class) take the POST display over and
does `ROOT\BasicDisplay` leave `Started`; does "Graphics" leave `powercfg /a`;
does the sleep attempt then write `SLP_EN` (or does the WinPE policy alone
still refuse - the WinPE policy is the other, separate reason, §6).

**Run 50431021911 (`dc9449b`): the handoff works; the driver's virtio stack
did not.**  OVMF bound the device (`QemuVideo: QEMU VirtIO VGA detected`,
BAR0 0xc0000000 / BAR1 0xc1000000 / BAR2 0xc1004000, `BochsID accepted`, VBE
640x480 then 1280x800, `FrameBufferBase: 0xC0000000`), viogpudo bound as
*Red Hat VirtIO GPU DOD controller* (Display, Started, `oem0.inf`), the VGA
handoff ran, `ROOT\BasicDisplay\0000` stayed `Started`, and `powercfg /a`
lost the "Graphics" reason (only the WinPE policy remains; §3.8).
The console frame was **black** because the driver's virtio init had failed
before it ever set a scanout: the Bochs log had no `virtio-gpu: queue N
enabled` and no `virtio-gpu: DRIVER_OK` line.  Root causes, all in patch
0018: (1) the common config read of `queue_size` returned the driver-written
value (0 before the driver writes it) instead of the device maximum, so
`vio_modern_query_vq_alloc` answered `STATUS_NOT_FOUND` and
`VioGpuAdapterInit` bailed out; (2) the device offered `VIRTIO_F_VERSION_1`
in feature word 0 instead of word 1 (masked only because the select was
ignored); (3) `RESOURCE_ATTACH_BACKING` capped at 16 entries while viogpudo
attaches the whole framebuffer as 4096 pages, and chains were capped at 8
descriptors / 4 KiB commands; (4) `TRANSFER_TO_HOST_2D` read guest physical
`offset` instead of walking the attached pages and double-counted the rect
origin on partial presents; (5) the capture preferred the scanout resource,
but `UsePhysicalMemory=0` in the viogpudo INF means the driver renders into
its own memory and only presents through the scanout - the VBE framebuffer
the old capture fell back to is black, and the resource had neither backing
nor transfer.

**The fix in this commit.**  Patch 0018: `QueueSize` reports the device
maximum (128) until the driver writes the allocated size; `device_feature`
honours `device_feature_select` (word 0 = 0, word 1 = `VIRTIO_F_VERSION_1`);
up to 64 descriptors, 128 KiB commands and 4096 attach entries; a
`backing_read()` walks the attached page list for `TRANSFER_TO_HOST_2D`
(QEMU's per-row/full-width offset semantics); and the capture has two
independent outputs: `BX_VIRTIO_GPU_RGB` = the VBE linear framebuffer,
`BX_VIRTIO_GPU_SCANOUT_RGB` = the virtio-gpu scanout resource.  Workflow:
the host snapshots off the **disk journal** (COM2 carries only the driver's
debug lines, never the guest's `echo ... 1>>COM2`; measured in this run), so
the early snapshot lands inside the ladder's ~15 s wait before the PnP
workaround, and the MSBDD marker is journaled; the frame is chosen by
non-black pixel fraction among `pre` (LFB before the handoff), `late_scan` /
`srgb` (scanout after it) and the final captures, and the best non-chosen
frame is rendered as `console_*_late.png`.  `assert-winpe.ps1` stage 5b now
also requires `virtio-gpu: queue 0 enabled`, `queue 1 enabled` and
`virtio-gpu: DRIVER_OK` in the Bochs log: a bound device whose virtio stack
is dead is a red cell.

**What the next run must show.**  `virtio-gpu: queue 0/1 enabled` and
`virtio-gpu: DRIVER_OK` in the Bochs log; a scanout resource with the WinPE
console; stage 4 screen PASS from the pre-handoff LFB frame and/or the
post-handoff scanout frame; stage 5b PASS with both cells green.  S3 itself
is expected to stay refused by the WinPE policy under the WIM boot; the
remaining lever for S3 in WinPE is the WinPE mode itself (a flat non-ramdisk
boot with `winpe off`, §6).

**Run 50435039825 (`31fb78d`): the console frame is captured from the boot
framebuffer; the virtio stack still did not come up.**  The journal-driven
early snapshot fired inside the 15 s wait (`+512 s: early console snapshot
taken`) and the stage-4 screen **passed** with the pre-handoff frame:
`console frame scores: console_vtx2_pre.rgb=58% -> chosen:
console_vtx2_pre.rgb`, *WinPE desktop with a console window: 49.9% desktop,
42.8% console client, 1.22% text, 94 text rows* - the console on the VBE
linear framebuffer (MSBDD).  The late snapshot failed (no scanout resource:
`$srgb` never appeared), the stop came from the ladder's own disk journal at
+614 s, and `powercfg /a` again listed S3 with only the WinPE reason.  The
new stage-5b check did its job: **FAIL** - no `virtio-gpu: queue N enabled`
and no `virtio-gpu: DRIVER_OK` in the Bochs log, i.e. the driver's modern
virtio layer still never reached its queues.  Root cause: **the PCI status
register had no Capabilities List bit**.  `init_pci_conf()` memsets config
space to 0 and Bochs devices with a capability list set status bit 4
themselves; viogpudo's `find_first_pci_vendor_capability()`
(`VirtIOPCIModern.c`) returns 0 unless `PCI_STATUS_CAPABILITIES_LIST` is set,
so `vio_modern_initialize()` answered `STATUS_DEVICE_NOT_CONNECTED`, the
driver fell back to the legacy path with BAR0 (the framebuffer) as the
legacy register block, and no modern queue, `DRIVER_OK` or scanout ever
reached the device - while the device still bound/started and the VGA
handoff ran.  The fix is one register write: `pci_conf[0x06] = 0x10` after
`init_pci_conf()` (this commit).  **What the next run must show:**
`virtio-gpu: queue 0/1 enabled` and `DRIVER_OK`; a scanout resource with the
console (`late_scan`/`srgb` frames); stage 4 and stage 5b PASS; both WinPE
cells green.

### Run-by-run measured output (old §3.1-§3.22)

The measured guest output of every run, from the first counterfactual to the
three-cycle passing cells, as it stood in the old §3:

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

**Note (2026-12-18): `rc=0` is rundll32's exit code, not `SetSuspendState`'s
return value.**  On the host's `powrprof.dll` (Server 2025 - the same binary
the WinPE media gets injected) `SetSuspendState(Hibernate, Force,
WakeupEventsDisabled)` at RVA 0x4480 calls
`NtInitiatePowerAction(PowerActionSleep=2, PowerSystemSleeping1=2,
Flags=0x80000003, FALSE)` (0x1800044d8-0x180004502) and returns TRUE only when
that returns 0; otherwise it converts the NTSTATUS to a Win32 error, calls
SetLastError and returns FALSE (0x18000451a-0x18000453e).  `rundll32` does not
propagate the BOOLEAN - its process exit code is 0 either way - so
`VGPU-AFTER-SLEEP rc=0` says the rundll32 call returned, not that the sleep
succeeded.  The refusal evidence is the absence of an `SLP_EN` PM1a write (and
the kernel's own `powercfg /a` reasons); the ladder's rc is a completion
marker only.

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

### 3.5 Run 50394889870 (`958365b`): the PnP workaround binds viogpudo

The journal (`tmp\winpe-artifacts\wp-958365b\winpe-output\run\vgpu-s3-journal_vtx2.txt`;
both cells show the same binding state) records the whole sequence:

```
=== virtio-gpu device state before the PnP workaround ===
Instance ID:                PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01\3&13c0b0c5&0&28
Device Description:         3D Video Controller
Class Name:                 Unknown
Status:                     Problem
Problem Code:               18 (0x12) [CM_PROB_REINSTALL]
Problem Status:             0xC0000493

=== pnputil /remove-device /deviceid "PCI\VEN_1AF4&DEV_1050" ===
Removing device:          PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01\3&13c0b0c5&0&28
Device removed successfully.

=== pnputil /scan-devices ===
Scanning for device hardware changes.
Scan complete.

=== virtio-gpu device state after the PnP workaround ===
Instance ID:                PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01\3&13c0b0c5&0&28
Device Description:         Red Hat VirtIO GPU DOD controller
Class Name:                 Display
Class GUID:                 {4d36e968-e325-11ce-bfc1-08002be10318}
Manufacturer Name:          Red Hat, Inc.
Status:                     Started
Driver Name:                oem0.inf

=== viogpudo driver presence ===
viogpudo.sys PRESENT
=== viogpudo service registry state (INF service name is VioGpuDod) ===
HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\VioGpuDod
    Type    REG_DWORD    0x1
    Start   REG_DWORD    0x3
    ErrorControl    REG_DWORD    0x0
    ImagePath    REG_EXPAND_SZ    \SystemRoot\System32\drivers\viogpudo.sys
    Owners    REG_MULTI_SZ    oem0.inf
...
=== display class registry state (after wpeinit and the PnP workaround) ===
HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\0000
    InfSection    REG_SZ    VioGpuDod_Inst
...
    MatchingDeviceId    REG_SZ    PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01
```

`VioGpuDod` is the INF's `AddService` name (the ServiceBinary is
`viogpudo.sys`), so the service-key check queries both names.  The `/d` in the
Display-class `reg query` is required: `VioGpuDod` and `VEN_1AF4` appear in
value DATA (`Service`, `MatchingDeviceId`), not in key or value names.

The `powercfg` probes are unchanged from run 50384596883:

```
=== powercfg /a ===
...
    Standby (S3)
	Windows Preinstallation Environment does not support this standby state.
	An internal system component has disabled this standby state.
		Graphics
...
=== powercfg /requests ===
DISPLAY:
None.
...
```

`powercfg /lastwake`: `Wake History Count - 0`; `powercfg /devicequery
wake_armed`: `NONE`.  The Bochs VGA `1234:1111` is still Problem 28 and
`ACPI\PNP0400` still Problem 31; neither involves the virtio-gpu.

### 3.6 Run 50403529153 (`656e5b6`): `winpe off` breaks the ramdisk boot (STOP 0xF8)

The experiment cleared the BCD `winpe` element on the media's EFI BCD before
assembling the image (`bcdedit /store EFI\Microsoft\Boot\BCD /set {default}
winpe off`; the element puts the WinPE marker into the load options and makes
the kernel set `InitIsWinPEMode`).  Result: stages 1-3 pass (KAT 269/265, BDS,
`exit-summary why=ebs`), and then the guest bugchecks before any user mode:

* the framebuffer (`console_vtx2.png`) shows the recovery screen:
  *"Your device ran into a problem and needs to restart."* /
  **`Stop code: RAMDISK BOOT INITIALIZATION FAILED`** (0xF8);
* `assert-winpe.ps1`: stage 4 screen FAIL ("0.1% desktop, 0.0% dark, 1.09%
  bright, 0 text rows"), stage 4 marker FAIL (no marker in the 513.8 MB disk
  image), stage 5 FAIL (no S3 journal); stage 5b reports "the journal has no
  viogpudo binding sections";
* COM2 shows the Windows kernel running (AP1 CR4/CR3 accesses, the driver's
  `S3 ARMED` policy) and only the two benign PM1a writes, then the bugcheck;
  the boot step stopped at `ebs+1500s` (29 min wall).  No `startnet.cmd`, no
  ladder, no journal.

STOP 0xF8 is `RAMDISK_BOOT_INITIALIZATION_FAILED`: the kernel's ramdisk boot
initialization fails without `InitIsWinPEMode` (the WinPE flag is what makes
the WIM/ramdisk boot path valid; `InitWinPEModeType` bit 0x80000000 is the
`INRAM` form, 1 the flat form).  So the WinPE power-policy reason
(*"Windows Preinstallation Environment does not support this standby state"*)
cannot be removed by clearing the BCD flag while booting the WIM.

The BCD step was therefore reverted.  The only way left to stop the kernel
treating the guest as WinPE is a **non-ramdisk (flat) WinPE boot** - the image
applied to a partition and booted from it with `winpe off` (and the user-mode
shell arranged to run `startnet.cmd`) - a different media layout, not in this
round.  The ladder now probes the root-enumerated devices (`pnputil
/enum-devices /bus ROOT`), `HKLM\SYSTEM\CurrentControlSet\Control\MiniNT` and
the Winlogon `Shell` to size that path and the "Graphics" path (§6).

### 3.7 Run 50409122606 (`52cb41c`): green, and the display-stack probes

The BCD step was reverted; this run is the `958365b` ladder plus the new probes.
Both WinPE cells pass stages 1-5 and **stage 5b**:

```
stage 5 viogpudo  : PASS  (SUBSYS_11001AF4, viogpudo.sys present, VioGpuDod bound to the Display class, device Status: Started)
```

The probes answer the display-stack question:

```
=== ROOT\BASICDISPLAY device (Microsoft Basic Display) ===
Instance ID:                ROOT\BasicDisplay\0000
Device Description:         Microsoft Basic Display Driver
Class Name:                 System
Class GUID:                 {4d36e97d-e325-11ce-bfc1-08002be10318}
Manufacturer Name:          (Standard display types)
Status:                     Started
Driver Name:                basicdisplay.inf

=== pnputil /enum-devices /bus ROOT ===
ROOT\volmgr\0000, ROOT\BasicDisplay\0000 (Started, basicdisplay.inf),
ROOT\vdrvroot\0000, ROOT\spaceport\0000, ROOT\KDNIC\0000,
ROOT\Ramdisk\0000 (Windows RAM Disk Controller, Started),
ROOT\UMBUS\0000, ROOT\ACPI_HAL\0000, ROOT\BasicRender\0000
(Microsoft Basic Render Driver), ...

=== WinPE markers (MiniNT, Winlogon Shell) ===
(nothing printed for the MiniNT query - reg query returns 0 with a blank line
for an existing empty key, so HKLM\SYSTEM\CurrentControlSet\Control\MiniNT
EXISTS at runtime; it is absent from the pristine WIM hive)
HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon
    Shell    REG_SZ    cmd.exe /k start cmd.exe
```

So at the moment the S3 probes run, the guest has:

* **MSBDD started** as the boot-display driver (`ROOT\BasicDisplay\0000`,
  `basicdisplay.inf`, Class System) plus the Basic Render Driver;
* **viogpudo started** on the virtio-gpu (`Red Hat VirtIO GPU DOD controller`,
  Display class, `Status: Started`);
* the runtime WinPE `MiniNT` key and the WinPE `Setup` values
  (`CmdLine=winpeshl.exe`, `SystemSetupInProgress=1`, `SetupType=1`).

The "Graphics" reason therefore coexists with both a started MSBDD and a
started viogpudo: binding the virtio-gpu driver is not what clears it.  The
next diagnostic (not run) is to disable the Basic Display device and re-read
`powercfg /a`; if "Graphics" is MSBDD, it may disappear, but the console then
moves to the viogpudo adapter (not visible in the Bochs VGA LFB the stage-4
screen check reads, unless a pre-sleep framebuffer snapshot is taken), and
viogpudo is a display-only driver itself, so S3 is not guaranteed.

### 3.8 Run 50431021911 (`dc9449b`): the virtio-vga handoff, the cleared "Graphics" reason and the black console frame

The first run of the virtio-vga change (the run started at 02:20 UTC; the
VT-x cell booted 02:28-02:44, the AMD-V cell was skipped because the VT-x
assertion failed; the run is red on stage 4 only).

**Firmware and display.**  `com1_vtx2.out`: `QemuVideo: QEMU VirtIO VGA
detected`, `Using mmio bar @ 0xC1004000`, `QemuVideoBochsModeSetup:
AvailableFbSize=0x1000000`, `QemuVideoBochsEdid: magic check failed` (the
EDID region reads 0xff, so QemuVideoDxe uses its built-in mode list),
`InitializeBochsGraphicsMode: 640x480 @ 32`, `FrameBufferBase: 0xC0000000,
FrameBufferSize: 0x12C000`, then `InitializeBochsGraphicsMode: 1280x800 @
32`, `FrameBufferBase: 0xC0000000, FrameBufferSize: 0x3E8000`.  The Bochs
log: `virtio-vga: BAR0 LFB at 0xc0000000 (16 MiB)`, `BAR1 virtio MMIO at
0xc1000000 (16 KiB)`, `BAR2 VBE MMIO at 0xc1004000 (4 KiB)`, `virtio-vga:
VBE mode 640x480 @ 32 bpp, pitch 2560` and `virtio-vga: VBE mode 1280x800 @
32 bpp, pitch 5120` (no later mode set: the Windows boot kept the OVMF
mode).

**The guest: the device and the handoff.**  Stage 1 (KAT), 2 (bootmgr),
3 (EBS) PASS.  The journal (`vgpu-s3-journal_vtx2.txt`): before the PnP
workaround the device is `PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`,
Class Unknown, Problem 18 / `0xC0000493`, and `ROOT\BasicDisplay\0000`
(Microsoft Basic Display Driver, Class System, `basicdisplay.inf`) is
`Status: Started`.  After `pnputil /remove-device` + `/scan-devices` the
device is **Red Hat VirtIO GPU DOD controller**, Class Display, `Status:
Started`, `Driver Name: oem0.inf` (stage 5b PASS).  `ROOT\BasicDisplay\0000`
still reports `Status: Started` after the bind.

**`powercfg /a` after the handoff (the point of the change):**

```
    Standby (S3)
	Windows Preinstallation Environment does not support this standby state.
```

No "An internal system component has disabled this standby state.
Graphics" line - not for S3 and not for S1/S2.  The "Graphics" blocker is
cleared by the virtio-vga handoff.  `powercfg /requests` is still
`DISPLAY: None`, `SYSTEM: None`, PERFBOOST `[DRIVER] Legacy Kernel Caller`.
The ladder's `SetSuspendState` attempt still writes no `SLP_EN`: COM2 shows
only the two non-sleep PM1a writes (`SLP_TYP=0`, `0x0`/`0x1`; the same as
50420990579).  With "Graphics" cleared, the **WinPE power policy alone**
refuses S3: `powercfg /a`'s "Windows Preinstallation Environment does not
support this standby state", i.e. the kernel's WinPE mode from the BCD
`winpe` element (§6).

**The black console frame.**  Stage 4 screen FAIL: 0.0% desktop, 100.0%
dark, 0.00% bright, 0 text rows - the frame (`console_vtx2.png`) is solid
black.  The marker, NPROC, ladder and stage 5/5b all PASS.  What the host
observed:

* **COM2 has no guest cmd echoes.**  `com2_vtx2.out` holds only the driver's
`[Sse42Hv]` debug lines; none of `VGPU-LADDER-START` / `VGPU-CONSOLE-SNAPSHOT`
/ `VGPU-MSDD-SNAPSHOT` / `VGPU-AFTER-SLEEP` reaches it (the `echo %MARK% ...
2>nul 1>>COM2` lines do not work on this media).  The host's COM2-triggered
early and late snapshots therefore never fired; the run stopped on the disk
journal (`ladder-done-disk` at +990 s).  The ladder's journal does show the
15 s ping wait working: `console snapshot wait start 2:30:17.48` / `end
2:30:32.61`.
* **The driver's virtio stack never came up.**  The Bochs log has no
`virtio-gpu: queue N enabled` and no `virtio-gpu: DRIVER_OK` line (in any
run to date, including the earlier non-VGA ones).  `viogpudo`'s modern
virtio layer (`VirtIOPCIModern.c`) reads the selected queue's `queue_size`
and treats 0 as `STATUS_NOT_FOUND`; patch 0018 returned the driver-written
size, which is 0 at that point, so `vio_modern_query_vq_alloc` failed,
`VioGpuAdapterInit` bailed out before `DRIVER_OK`, and no resource, scanout
or transfer command ever reached the device.  (The 0.1.266 `StartDevice`
still reported success and the VGA handoff ran, which is why the device was
`Status: Started` and "Graphics" cleared while the console stayed black.)
* **Even with the queue up, the presentation path was broken.**  The
viogpudo INF sets `UsePhysicalMemory = 0`, so the driver allocates its own
framebuffer segment (`VioGpuAdapterInit`: `fb_pa` zeroed -> system memory),
renders the desktop there and presents through the scanout resource: it
attaches the framebuffer as **4096 page entries** (16 MiB / 4 KiB) and calls
`TRANSFER_TO_HOST_2D` with QEMU's offset semantics.  Patch 0018 rejected
`RESOURCE_ATTACH_BACKING` above 16 entries (and truncated chains to 8
descriptors / 4 KiB commands), and its `TRANSFER_TO_HOST_2D` read guest
physical `offset` instead of walking the attached page list (and
double-counted the rect origin on partial presents).  The VBE framebuffer
the capture read is never written by viogpudo, so the fallback frame was
black.

**Fix in this commit.**  Patch 0018: `QueueSize` reads the device maximum
(128) until the driver writes the size; `device_feature` honours
`device_feature_select` (word 0 = 0, word 1 = `VIRTIO_F_VERSION_1`); 64
descriptors, 128 KiB commands, 4096 attach entries; `backing_read()` walks
the attached page list for `TRANSFER_TO_HOST_2D`; capture writes the scanout
resource to `BX_VIRTIO_GPU_SCANOUT_RGB` and the VBE LFB to
`BX_VIRTIO_GPU_RGB`.  Workflow: journal-driven early snapshot (the ladder
writes `console snapshot wait start` before the PnP workaround and waits
~15 s), journaled `VGPU-MSDD-SNAPSHOT` late snapshot, both LFB and scanout
frames kept, and the stage-4 frame picked by non-black pixel fraction
(`pre` LFB -> `late_scan`/`srgb` scanout -> `pre_scan` -> `late` LFB ->
`rgb`), with the best other frame rendered as `console_*_late.png`.
`assert-winpe.ps1` stage 5b now also requires `virtio-gpu: queue 0 enabled`,
`queue 1 enabled` and `virtio-gpu: DRIVER_OK` in the Bochs log.  Local
rebuild + OVMF smoke test re-validated the LFB capture (`vga.rgb` 4,096,000
bytes from the OVMF BDS console).

**What the next run must show.**  `queue 0/1 enabled` and `DRIVER_OK` in the
Bochs log; a scanout resource holding the console; `console_*_pre.png` (the
console on the VBE framebuffer before the handoff) and/or the post-handoff
scanout frame; stage 4 PASS, stage 5b PASS, both cells green.  S3 is
expected to remain refused by the WinPE policy under the WIM boot.

### 3.9 Run 50435039825 (`31fb78d`): the console frame passes; the PCI Capabilities List bit was missing

**Stage 4 screen: PASS** for the first time with the virtio-vga: the frame
chosen was `console_vtx2_pre.rgb` (the pre-handoff VBE-LFB frame, content
score 58%; the only candidate with content - no scanout resource existed),
and the assertion reports *WinPE desktop with a console window: 49.9%
desktop, 42.8% console client, 1.22% text, 94 text rows*.  The journal-driven
early snapshot was taken at +512 s inside the ladder's 15 s wait; the
`VGPU-MSDD-SNAPSHOT` late snapshot failed (no `$srgb`); the run stopped on
the disk journal at +614 s (`ladder-done-disk`, 10.2 min boot wall - the
every-poll journal scan also cut ~6 min off the previous 990 s).

**Stage 5b: FAIL** (the check added in `31fb78d` caught it): the Bochs log
had no `virtio-gpu: queue 0 enabled`, `queue 1 enabled` or `DRIVER_OK`; the
journal shows the device bound, `Status: Started`; `powercfg /a` again had
only the WinPE reason for S3.

**Root cause: the PCI status register did not set the Capabilities List
bit.**  `init_pci_conf()` zeroes the config space; Bochs devices that carry
a capability list set status bit 4 (`0x10`) themselves (e.g. the i440BX AGP
device next to its `pci_conf[0x34] = 0xa0`).  viogpudo's
`find_first_pci_vendor_capability()` (`VirtIOPCIModern.c`) reads the status
and returns 0 when `PCI_STATUS_CAPABILITIES_LIST` is clear, so
`find_pci_vendor_capabilities()` found none of COMMON/NOTIFY/ISR/DEVICE and
`vio_modern_initialize()` returned `STATUS_DEVICE_NOT_CONNECTED`.  The
driver's `virtio_device_initialize()` then tried `vio_legacy_initialize()`
with BAR0 (the framebuffer) as the legacy register block: no modern queue
was ever enabled, no `DRIVER_OK`, no resource or scanout; the driver still
reported success enough for `StartDevice` to run the VGA handoff (`Status:
Started`, "Graphics" cleared) - which is exactly the state measured in
50431021911 and earlier.

**Fix (this commit).**  Patch 0018 sets `pci_conf[0x06] = 0x10`
(CAPABILITIES_LIST) right after `init_pci_conf()`; local MSVC rebuild OK
(`bochs.exe` rebuilt, 5.8 s).  The queue-size/backing/transfer/capture fixes
from `31fb78d` are unchanged and remain needed for the scanout path.

**What the next run must show.**  `virtio-gpu: queue 0/1 enabled` and
`DRIVER_OK` in the Bochs log; a scanout resource holding the WinPE console
(`late_scan`/`srgb` after the handoff, with the `pre` LFB frame as the
before-handoff pair); stage 4 PASS, stage 5b PASS, both WinPE cells green.

### 3.10 Run 50437537090 (`2960fe9`): the modern virtio path is reached; the config-vector probe and the reset of num_scanouts stop it

Stage 4 screen PASS again (the pre-handoff LFB frame; 49.9% desktop, 42.8%
console client, 1.22% text, 94 rows); stage 5b FAIL.  The PCI status fix
worked: the driver's modern virtio layer now finds the caps and runs.
The Bochs log shows the sequence in full:

```
149457571596i[VIRTIO] virtio-gpu: status=0, full reset (D3/S3 entry)
149472385639i[VIRTIO] virtio-gpu: FAILED, tearing down
```

No `queue N enabled` between them: `VioGpuAdapterInit` failed after the
reset, before the queue setup.  Two device defects explain it:

1. **`msix_config` read-back.**  viogpudo's `vdev_get_msix_vector(-1)`
   returns `VIRTIO_GPU_MSIX_CONFIG_VECTOR` = 0 (not `VIRTIO_MSI_NO_VECTOR`),
   so `virtio_find_queues()` calls `set_config_vector(0)`: it writes
   `msix_config = 0` and reads it back; the device answered `0xffff` (no
   MSI-X), which the driver reads as `VIRTIO_MSI_NO_VECTOR` ->
   `STATUS_DEVICE_BUSY` -> `goto error_find` -> `STATUS_FAILED`.
2. **`full_reset()` zeroed `num_scanouts`.**  The driver resets the device
   (status=0) at the start of init; `full_reset()` memsets `config[]` and did
   not rebuild it, so `num_scanouts` read 0 and the driver's scanout/mode
   loops (`m_u32NumScanouts`) would have been empty.

**Fix (this commit):** store the config vector in a `msix_config` register
(0xffff until the driver writes it) and rebuild the device config in
`full_reset()` (`build_config()`: num_scanouts = 1); reset
`device_feature_select` there too (the ctor's duplicate assignment is
cleaned).  One-shot init logging is added (status writes, common-config
reads/writes and device-config reads with offset/len/value; not the queue
hot path) so the next init step is visible in the Bochs log.

**What the next run must show.**  status writes 0x01/0x03/0x0b/0x0f,
`virtio-gpu: queue 0 enabled`, `queue 1 enabled`, `DRIVER_OK`; then a
scanout resource with the console (`late_scan` / `srgb` frames) and stage 4
+ 5b PASS, both cells green.

### 3.11 Run 50439536429 (`e320212`): the virtio-gpu works; the ladder stalls after the PnP workaround

**The virtio-gpu is alive end to end.**  The Bochs log shows the whole modern
init: status writes `0x01`/`0x03`/`0x0b`/`0x0f`, features word 0 = 0 and word
1 = 1, `msix_config` write 0 / read 0, `queue 0 enabled (size=128)`,
`queue 1 enabled (size=128)`, `DRIVER_OK, status=0x0f`, `num_scanouts` = 1.
The VGA handoff then runs and the scanout resource is created, backed and
painted: **`console_vtx2_late.png`** (the `BX_VIRTIO_GPU_SCANOUT_RGB` capture
= the post-handoff display) shows the WinPE desktop with the console window
and the ladder's output (`[startnet] ... [vgpu-ladder] gate VG=1 ... [diag]
ladder start ...`).  Stage 4 screen PASS (chosen `console_vtx2_pre.rgb`,
58%, the pre-handoff LFB frame; 49.9% desktop / 42.8% console / 1.22% text /
94 rows) and the pre-handoff frame is unchanged.  So the display stack now
really is one virtio-vga with viogpudo driving the scanout.

**The new failure: the guest stalls after the PnP workaround.**  The journal
stops at `Scan complete.` (the `pnputil /scan-devices` output): no `after`
device listing, no `powercfg /a`, no `VGPU-BEFORE-SLEEP`, no `VGPU-LADDER-DONE`
- the ladder stopped right after the scan installed and started viogpudo and
the display moved to the scanout.  The boot step ran out the `ebs+1500s`
grace (boot wall 1867 s; EBS at +362 s; early snapshot +794 s).  Stage 5 and
5b are red because the journal never reached the sections they read.  The
COM2 AP1 CR3 lines are normal (they are in the 2960fe9 run too; only the
kernel addresses differ); no Bochs panic/reset and no virtio-gpu error.

**Diagnosis committed here:** device-side logging of every ctrl and cursor
command (`type`, `len`, response, `resp_len`), every used-ring push (queue,
head, len, idx) and every non-zero ISR read, to see whether the driver's
commands continue after the handoff (OS alive, ladder/cmd stalled) or stop
(driver/OS hung), whether the responses reach the used ring and the driver
reads the ISR, and where in the sequence it ends (e.g. the cursor commands,
or the 256-slot `VioGpuBuf` pool filling up if responses are never
dequeued).  The run is `head`+1; next step after the trace: fix the
device/handoff interaction, or confirm an OS-side WinPE display-handoff
stall.

### 3.12 Run 50443489227 (`a7baabf`): the VT-x cell is green; the AMD-V step tripped on an alt-frame copy

**VT-x cell: PASS** (the first full green with the working virtio-gpu init):
stage 4 screen/marker/nproc PASS (chosen `console_vtx2_pre.rgb`, 58%: 49.9%
desktop, 42.8% console, 1.22% text, 94 rows), stage 5 ladder PASS, stage 5b
PASS ("virtio queues enabled and DRIVER_OK").  Boot step: early snapshot
+513 s, late snapshot FAILED (no scanout resource this run), stop
`ladder-done-disk` at +639 s.  The Bochs log shows the init (status
0x01/0x03/0x0b/0x0f, both queues, `DRIVER_OK`) and then **no ctrl commands**:
the driver never created a framebuffer/scanout resource; the handoff still
stopped MSBDD (the LFB is blank after it - no `late` frame with content) and
the DOD stayed Started; the desktop was therefore not repainted on the
scanout in this run, but the ladder completed and the journal has all five
S3 markers.  `powercfg /a`: S3 with only the WinPE reason; the sleep attempt
still writes no `SLP_EN` (COM2: the two non-sleep PM1a writes).

**AMD-V cell: the ladder completed** (early snapshot +529 s, stop
`ladder-done-disk` at +531 s, `console_amd2_pre.rgb` 57% chosen, the console
on the pre-handoff LFB) but the **boot step failed** after the frame was
rendered: `Copy-Item $altSrc (Join-Path $root 'console_amd2_late.rgb')` -
the `late` candidate *is* `console_amd2_late.rgb` (the late snapshot wrote
it from the LFB), so PowerShell answered "Cannot overwrite the item ... with
itself" and the step exited 1 (the assert was skipped, the journal read-back
never ran).  Fixed in this commit: the alt copy is skipped when the source is
already `console_*_late.rgb`.  The AMD-V bochs log is 60 MB because Bochs's
SVM debug output logs every #UD/I-O exit (`SVM VMEXIT: event vector 0x06`
721k lines, `SVM VMEXIT: I/O port` 100k: the COM2 status polls/0x2fd etc.);
it is a log-size nuisance, not a failure.

**The two runs disagree on the scanout**, with the same device code (a7baabf
only adds the logging): e320212 created and painted the scanout (the `late`
frame shows the desktop/console) and then the guest **stalled** after the
handoff; a7baabf created no scanout (no ctrl commands) and the ladder ran to
completion.  The DOD bring-up/display handoff is therefore racy against this
device (or the stall and the missing scanout share a cause in the driver's
post-`DRIVER_OK` path).  The device now logs every ctrl/cursor command, used
push and ISR read; the next run's trace decides.  Until that is understood
the VT-x green may be flaky.

### 3.13 Run 50446117702 (`bed0483`): the vring_desc offsets; the real root cause of the stall

**The log flood and the stall.**  The VT-x boot ran 30 min and ended at
`ebs+1500s` (the ladder stalled again after the handoff); the
`winpe-output` artifact is **1,033 MB** because `bochs_vtx2.log` is ~1 GB.
A partial read of the log (15 MB of the artifact zip -> 375 MB of text):
**5,478,166** lines of `virtio-gpu: used push q=0 head=0 len=0 idx=N` at a
single emulated timestamp (`148905401680i`), no `ctrl cmd` line at all, and
the first two used pushes with `head=33992`/`head=35652` (>= queue size).

**Root cause: the descriptor flags/next offsets in `ring_pop`.**  The driver's
`struct vring_desc` (`VirtIORing.c`) is addr(0) len(8) **flags(12) next(14)**;
our `ring_pop` read flags at `+10` and next at `+12` - 2 bytes early, so the
flags came from the high half of `len` (0 for every command) and the chain
walk always stopped after the head descriptor:

* `out_dir` was never the WRITE flag -> the response descriptors were treated
  as command data and `write_response()` never wrote a response;
* the 16 data descriptors of `RESOURCE_ATTACH_BACKING` (the 4096 pages) were
  never read -> the attach always failed, so no resource image existed and
  the scanout capture `$srgb` was never produced (the `late` snapshots
  "FAILED" in every run);
* the driver's response commands (`AskDisplayInfo`/`AskEdidInfo`, from
  `GetDisplayInfo`/`GetEdids`) read garbage responses and retried in a tight
  loop, filling the used ring while the emulated time stood still: the
  5.4M used pushes and the ~1 GB log, i.e. the **stall** measured in
  `e320212` and `bed0483` (the run without any ctrl command, `a7baabf`,
  never entered that loop and completed).

**Correction to §3.11/3.12:** the `console_vtx2_late.png` seen in
`e320212` was the `late` candidate (the LFB at the VGPU-MSDD-SNAPSHOT
marker, copied by the late snapshot), not the scanout resource: the scanout
capture never existed because the attach failed.  The virtio-gpu's init
(`DRIVER_OK`, queues) was real; its command/resource data path was not.

**Fix (this commit):** read the flags at `desc_buf + 12` and the next at
`desc_buf + 14` in `ring_pop` (comment names the driver struct and the
measured symptom).  Local MSVC rebuild OK; SHA256SUMS 0018 ->
`15E46E94...`.

**What the next run must show.**  ctrl commands (`RESOURCE_CREATE_2D`,
`RESOURCE_ATTACH_BACKING` 4096 entries, `SET_SCANOUT`, `TRANSFER_TO_HOST_2D`,
`RESOURCE_FLUSH`) each with a response; a real scanout resource image; the
`late_scan`/`srgb` frame (the console painted by viogpudo on the scanout);
both cells green and no flood.

### 3.14 Run 50452014013 (`2f8476f`): the ring offsets were not the loop; the ring bytes seen are wrong

With the descriptor flags/next fix in, the flood is **unchanged**: the
`winpe-output` artifact is **1,047 MB**; the VT-x boot ran 1824 s and ended
at `ebs+1500s`; the partial log reads 5,477,712 `used push q=0` lines, all at
the single emulated timestamp `149029361392i` (the first used push at
149029361392: 255 us after `DRIVER_OK`), no `ctrl cmd`, no `cursor cmd`, no
ISR read.  Heads: `2310`, `31992`, then `0` for the rest, with `31992` again
at used `idx` 6 and 22 (ring slots 1, 5, 21 - a sparse, run-specific pattern).

Facts and their reading:

* The timestamps freeze because Bochs ticks advance per guest instruction:
  5.48M log lines at one `time_nsec()` mean the emulator is inside the
  device's notify handler without a single guest instruction between them.
* The loop is self-sustaining: `ring_pop` must see `avail_idx != last_avail`
  every iteration although `last_avail = avail_idx` at the end.  With
  `q[0]` as registered (desc 0xbfeea000, avail 0xbfeea800, used 0xbfeea940)
  neither used-ring write (0xbfeea942 and 0xbfeea944+8k) can touch
  avail->idx (0xbfeea802), so either the in-device addresses differ from
  the register log or the read is not the driver's ring.
* The heads are not the driver's command: the first command of
  `AskDisplayInfo` (GET_DISPLAY_INFO, 1 out + 1 in descriptor) has head 0
  and a 24-byte desc[0]; the device read `head=2310` then `31992` (both >=
  queue size 128) and `desc[0]` empty/garbage for the `head=0` entries.  So
  the bytes at the avail ring the device reads are **not** the ring the
  driver wrote (the driver's ring holds ring[0]=0, desc[0]={cmd PA, 24,
  flags 1, next 1}).
* The ring-offset fix (3.13) remains a real defect fix (responses and the
  AttachBacking data descriptors need it) but it is not what loops.

**Diagnostic committed here** (so the next run answers where the addresses
come from and cannot spin): one-shot dump at the first ctrl kick of the
q0/q1 desc/avail/used addresses, size, last_avail and next_used, plus 32
raw bytes at avail, 32 at desc and 16 at used; the first 24 `ring_pop`
calls log the queue, the three addresses, size, `avail_idx`, `last_avail`,
ring offset and head; the ctrl drain is capped at 16 entries per kick (the
guest can run between kicks and the log stays small); chains with an
out-of-range head (`count == 0`) are skipped **without** a used push (a
garbage used id would make viogpudo index `opaque[]`/`desc[]` out of
bounds), and the drain end is logged.  SHA256SUMS 0018 -> `15E46E94...`.

### 3.15 Run 50456890810 (`0a32b37`): the root cause - the queue-address byte masks

**The dump found it on the first run.**  The bounded drain let the VT-x cell
finish and pass all stages (the first full-green WinPE VT-x assertion with
the new code), and the one-shot dump printed:

```
q0 desc=0xbfee0000 avail=0xbfee0000 used=0xbfee0000 size=128 en=1 last=0 next_used=0;
q1 desc=0xbfee0000 avail=0xbfee0000 used=0xbfee0000 size=128 en=1
avail[0..31]=1400160020d8a67708000a0000d8a67700000200bc5ba67718001a0038d8a677
pop q=0 avail_addr=0xbfee0000 used_addr=0xbfee0000 desc=0xbfee0000 size=128 avail_idx=22 last=0 ring_off=4 head=55328
```

All three queue addresses collapsed to `0xbfee0000`: the **low 16 bits were
lost**, even though the register log showed the driver writing `0xbfeea000`,
`0xbfeea800`, `0xbfeea940` (bytes 00 a0 ee bf etc.).  The `mem_write` byte
loop handles a 32-bit address write as four byte lanes; the `+2` case of
DESC/AVAIL/USED masked with `0xffff00ff00000000ULL` instead of
`0xffffffff00ffffffULL`, clearing bytes 0-2 (and byte 4) instead of only
byte 2.  Byte 0 and byte 1 set before it were wiped, byte 3 then set:
`0xbfeea000` became `0xbfee0000` for all three (- the low 16 bits of every
queue address).

What that did:

* the device read the **guest page at 0xbfee0000** as desc and avail (the
  dump's avail/desc/used bytes are that page's contents; `avail_idx=22` and
  `head=55328` are garbage from it) - never the driver's ring at
  0xbfeea000/0xbfeea800;
* the used-ring writes went to 0xbfee0000+2 and 0xbfee0000+4+8k: the
  `used->idx` write landed on the device's own "avail->idx" read address
  and the used elements on its "avail->ring[]", so every push made
  `avail_idx != last_avail` again: the **self-sustaining used-push loop**
  at one emulated timestamp (5.48M pushes, the 1 GB log, the frozen guest).
  It also **corrupted the guest's page at 0xbfee0000**;
* no ctrl command was ever processed: the chains read from the garbage page
  had heads >= 128 or empty desc[0], `copied < 24`, so the driver's
  GET_DISPLAY_INFO/GET_EDID/... got no response and timed out (the
  `AskDisplayInfo`/`AskEdidInfo` 1 s waits); the `CreateResource` etc.
  were queued but never seen, so no scanout ever existed (`$srgb` always
  missing) - the `console_vtx2_late.png` of `e320212` was the `late` LFB
  frame, as corrected in §3.13;
* in `a7baabf` the garbage page read 0 for avail->idx, so `ring_pop`
  returned false and no command was ever attempted: that VT-x green had
  the virtio-gpu completely dead (and the device was silent).

**Fix (this commit):** the three `+2` masks are `0xffffffff00ffffffULL`
(comment at the DESC_LO case records the collapse and both symptoms).
Local MSVC rebuild OK; SHA256SUMS 0018 -> `15E46E94...`.  The dump, the
per-pop log, the 16-entry drain cap and the malformed-head skip stay for
the next run.

**AMD-V cell: the driver never touched the device - later found to be the
host stopping the guest, not the driver (§3.18).**  The run's AMD-V boot was
green at stage 2/3/4 (the `console_amd2_pre` early snapshot 57%) and stage 5b
failed on all three virtio checks: the AMD-V Bochs log contains **no
`virtio-gpu:` register access at all** (only the init line "Sse42Hv
virtio-gpu 2D present at device 5").  The "bound, Started, IRQ 10 routed"
evidence was read from a journal capture that was the VT-x cell's stale
journal: in this and every later run the host stopped the AMD-V guest 2 s
after the ladder started, before the PnP workaround, so the driver never
ran.  See §3.18.

### 3.16 Run 50460062730 (`8dd24a9`): the command path works; the handoff does not run yet

With the byte masks fixed the ring is finally the driver's: the dump reads
`q0 desc=0xbfeea000 avail=0xbfeea800 used=0xbfeea940`, `avail[0..31] =
00000100...` (idx 1, ring[0] = 0), `desc[0] = {0x0878cd48, len 24, flags 1,
next 1}`, desc[1] = `{0x0def0570, len 0x198=408, flags 2, next 2}`, the first
pop `avail_idx=1 last=0 head=0`, then **`ctrl cmd 0x0100 len=24 -> resp
0x1101 resp_len=324`** (GET_DISPLAY_INFO) and **`ISR read 0x01 (cleared)`**:
the command was read, dispatched, answered and the driver's ISR ran.  The
VT-x cell is green: stages 1-5 and 5b ("virtio queues enabled and
DRIVER_OK").

**The response layout was wrong** (fixed here): the driver's `GPU_DISP_ONE`
is `{GPU_RECT r (16); ULONG enabled; ULONG flags;}` = **24 bytes** and its
`sizeof(GPU_RESP_DISP_INFO)` = **408** (the in-descriptor length 0x198 in
the dump).  Our `cmd_get_display_info` wrote 20-byte entries and, while
`scanout_resource_id` was 0, omitted `pmodes[0]` altogether: `resp_len`
= 324.  Now: 408 bytes, 16 entries of 24, `pmodes[0]` always present
(enabled only with a scanout resource, as QEMU reports it).

**But only one command was ever processed.**  No `RESOURCE_CREATE_2D`,
`ATTACH_BACKING`, `SET_SCANOUT`, `TRANSFER_TO_HOST_2D` or `RESOURCE_FLUSH`:
the DOD's `CommitVidPn` path never reaches `SetSourceModeAndPath` ->
`SetCurrentMode` -> `CreateFrameBufferObj`.  The journal shows
`ROOT\BASICDISPLAY` still **Started**, so MSBDD is still the active
display and the console stays on the LFB (`console_vtx2_pre.rgb`, 58%; the
late snapshot FAILED at +1010..+1068 s because `$srgb` needs the scanout
resource; boot wall 1068 s, stop `ladder-done-disk`).  What the device now
does differently: `SET_SCANOUT` calls `notify_config_change()` (the
`VIRTIO_GPU_EVENT_DISPLAY` event), so that a real scanout change reaches the
driver's `ThreadWork`/`ConfigChanged` (`GetDisplayInfo` +
`UpdateChildStatus(TRUE)`); that path had no caller before.  It cannot fire
until a scanout exists, so it is not by itself the reason the first
`CommitVidPn` does not run.

**AMD-V: still no virtio-gpu register access at all** (run 50460062730; the
AMD-V capture was again the VT-x journal - the host stopped the AMD-V guest
2 s after the ladder started, §3.18 - and the dump is never printed because
the driver never ran).  Added diagnostics in this commit: the first 12 BAR0
LFB accesses with offset < 0x40 (the legacy virtio header window at
BAR0+0x00..0x14: a driver that falls back to legacy virtio reads/writes
there), the first 8 BAR2 VBE accesses, and the existing BAR assignment
lines.  That separates the three possibilities: legacy fallback (LFB
low-offset access), modern init failing before the first status write
(neither), or the DOD never calling HWInit.

### 3.17 Flat (non-ramdisk) WinPE with `winpe off`: the S3 route (experiment in CI)

**Why.**  `powercfg /a` refuses S3 for "Windows Preinstallation
Environment does not support this standby state": that is the kernel's WinPE
power policy, keyed on the BCD `winpe` element (winload passes WINPE in the
load options; the kernel sets `InitIsWinPEMode`).  Clearing it on the
*ramdisk* boot breaks that boot (`winpe off` -> STOP 0xF8 RAMDISK BOOT
INITIALIZATION FAILED, run 50403529153): the WinPE flag is what makes the
ramdisk/WIM boot valid.  A **flat** (non-ramdisk) WinPE boot does not need
it: the same injected `boot.wim` is applied to an NTFS partition with a real
flat BCD and `winpe off`, so the kernel and the drivers stay genuine Windows
while the WinPE power-policy reason can disappear.  The userland is free to
adapt (the WinPE image's `Setup\CmdLine = winpeshl.exe` and the ladder stay
the same).  This is the route agreed for "S3 works in WinPE".

**What was added to `winpe.yml` this commit** (the ramdisk cells are
untouched):

* **Build the flat WinPE disk** (after the FAT32 image build): a fixed
  3024 MiB VHD via `diskpart` (ESP 100 MB FAT32 S:, MSR 16 MB, the NTFS OS
  partition W:), `dism /Apply-Image` of the same injected
  `media-root\media\sources\boot.wim` (index 1), `bcdboot W:\Windows /s S:
  /f UEFI` (the real flat BCD: `device`/`osdevice` partition,
  `\Windows\System32\boot\winload.efi`), `bcdedit /store
  S:\EFI\Microsoft\Boot\BCD /set <loader-id> winpe off` on every Windows
  Boot Loader entry (the BCD before/after is printed), then the VHD is
  detached, its 512-byte VHD footer stripped and the raw disk written to
  `winpe-flat.img` at exactly 6144*16*63*512 B (`WINPE_FLAT_MB` 3024,
  `WINPE_FLAT_CHS` 6144,16,63).
* **EXPERIMENT: WinPE S3 / flat** (2-CPU VT-x): a copy of the VT-x boot
  cell's bochsrc/loop/snapshots with the flat disk, the same OVMF-winpe +
  virtio-vga + `BX_VIRTIO_GPU=1`, the same ladder, the disk journal read
  back from the flat image (`Find-DiskJournal` raw scan; the journal is now
  on the NTFS OS partition), the same `_flat` output names.
* **EXPERIMENT: WinPE S3 / flat: assert** (`continue-on-error: true`):
  `assert-winpe.ps1` on the flat cell's files (console frame, marker,
  NPROC, five S3 markers, virtio-gpu queues/DRIVER_OK).
* The upload list carries the `_flat` evidence files; the flat image stays
  in `_winpe` and is deleted with it (licence boundary unchanged: no
  image in the artifact set).

**What the first run has to show**: that the flat image boots (stages 1-3),
that `winpeshl`/`startnet.cmd` still run the ladder under `winpe off` (the
flat image has no ramdisk), the console frame (stage 4), `powercfg /a` (does
the WinPE S3 reason disappear? is S3 available now?), the real sleep attempt
(`SetSuspendState` -> `SLP_EN` in the device's PM1a trap -> the hypervisor's
S3 entry -> the FACS wake vector -> resume), and the virtio-gpu state
(stage 5b).  The `s3legacy` rig arm proves the FACS wake chain on Linux; the
Windows 32-bit FACS vector branch (`X_FirmwareWakingVector`, PE=1) is
inferred, not yet measured, and this cell is where it would be measured.

**Second run (50522226672 / `9bdd775`): the `Control\MiniNT` marker makes the
flat `winpe off` boot reach userland; the flat S3 evidence was lost (see the
follow-up below).**

* The flat build restored `ControlSet001\Control\MiniNT` offline in the flat
  image's SYSTEM hive (reg load/add/unload/reload/query) before `bcdboot`.
  The flat cell then booted to the WinPE desktop with a console: flat stage 4
  screen PASS (49.9% desktop, 41.6% console client, 97 text rows) and the
  ladder ran (`VGPU-LADDER-START` ... `VGPU-LADDER-DONE`, the MSBDD snapshot,
  the PnP workaround sections).  The SCM/WUDF bugcheck is gone.
* **Correction (see the follow-up below):** the `powercfg /a` lines and
  `VGPU-LADDER-DONE` attributed to the flat cell here are the VT-X **ramdisk**
  cell's journal.  The flat cell's own journal was never written to disk (the
  flat boot's OS volume is `X:` and `JOURNAL=C:` does not exist), so the flat
  cell's `powercfg /a` is unmeasured.  The flat ladder did run and its
  `SetSuspendState` also returned rc=0 with no `SLP_EN`; the gate analysis
  below says `winpe off` already clears `InitIsWinPEMode`, so the flat's
  refusal reason has to come from the next run's flat journal, not from the
  ramdisk's.
* Two CI wiring bugs from `d784673` showed up in the same run and are fixed
  here: (1) `assert-winpe.ps1`'s `Find-DiskMarker` still had `[int]$fs.Length`
  (the earlier `[int64]` edit had hit the framebuffer copy at line 335, not
  this one at line 441) - the flat assert crashed on the 3.17 GB image after
  its stage 4 PASS; (2) the flat-journal edit had swapped the VT-x assert's
  `S3Journal`/`$journalPath` to `vgpu-s3-journal_flat.txt` and the flat
  assert's to `vgpu-s3-journal.txt`, so the VT-x assert failed stage 5 (no
  `_flat` journal).  Both are corrected: VT-x -> `vgpu-s3-journal.txt`,
  AMD-V -> `_amd2`, flat -> `_flat`; both `[int64]`.
* The AMD-V cell was skipped (the VT-x assert failure comes before it).

**Follow-up (2026-12-19b): the second run's "flat" `powercfg /a` is the VT-X
ramdisk journal; the WinPE reason is `InitIsWinPEMode`, which `winpe off`
already clears; the flat journal path is the bug that hid the measurement.**

* The 50522226672 artifact's `vgpu-s3-journal.txt` and
  `vgpu-s3-journal_vtx2.txt` are **byte-identical** (65,538 B, same SHA-256),
  and there is no `vgpu-s3-journal_flat.txt`; the job log's flat cell prints
  `no S3 journal in the disk image` and `stop=ebs+1500s ladder_done=False`.
  The flat cell's own journal was never written: the ladder sets
  `JOURNAL=C:\vgpu-s3-journal.txt`, but the flat (non-ramdisk) boot's OS
  partition is **X:** (flat console: `Administrator:
  X:\Windows\system32\cmd.exe - startnet.cmd`, prompt `X:\Windows\System32>`)
  and **C: does not exist** (console: `[diag] journal MISSING on disk`, many
  "The system cannot find the path specified.").  The flat ladder did run
  (`[diag] MSBDD disabled, sleep attempt follows`, `sleep returned rc=0`,
  `VGPU-S3-BEFORE`/`VGPU-S3-AFTER rc=0`, final copy), but every journal write
  failed.  So the quoted `powercfg /a` lines and `VGPU-LADDER-DONE` were the
  **VT-X ramdisk (`winpe on`)** cell's journal.
* **The gate, read off the WIM's `ntoskrnl` (10.0.26100.1).**
  `PoInitSystem` (`0xbfa42d`) logs the WinPE sleep-disabled reason **iff
  `InitIsWinPEMode`**: `PopLogSleepDisabled(0x10, 0x0F, NULL, 0)` at
  `0xbfa443` (state mask 0xF = S1/S2/S3/S4).  The reason records are the
  nodes `PopLogSleepDisabled` (`0x9d2138`) links into `0x140f0aa80`;
  `NtPowerInformation(23)` returns them via `PopLoggingInformation`
  (`0xa3d610`); `PopCheckDisabledState` (`0x9d3648`) clears the capability
  flags, and `powercfg /a` maps each record to a MUI string (on the host's
  26H2 `powercfg` the MUI id is `code + 0x450` for standby / `code + 0x3ED`
  for hibernate, i.e. code 0x10 -> 1120/1021 = "Windows Preinstallation
  Environment does not support this standby state"/"... Hibernate", code
  0x0F -> 1020 = "Windows does not support Hibernate during the upgrade
  process"; the guest's 26100 `powercfg` produces the same strings for the
  same kernel record; the kernel reason code is 0x10 either way).  The 0x0F
  record comes from `PopUpdateUpgradeInProgress` (`0x6fbc36`) via
  `HKLM\SYSTEM\Setup\SystemSetupInProgress`; 0x12/0x13 from
  `PopInitPlatformSettings`; 0x07 from `PopFilterCapabilities` (S4 firmware
  only); 0x0D from `PopLogDisabledSleepReason`.  No Pop code reads
  `Control\MiniNT`, `SystemStartOptions` or the WinPE version key.
  `InitIsWinPEMode` has one writer: `Phase1InitializationDiscard` `0xba7282`,
  from `strstr(LoadOptions, "MININT")`.  `winload` emits `/MININT` only when
  BCD `BcdOSLoaderBoolean_WinPEMode` (0x26000022) is true: the option
  serializer's `/MININT` case at `0x1801753b3` is element 0x26000022 (its
  neighbours are `/NOLOWMEM` = 0x26000030 and `/VSMLAUNCHTYPE` = 0x25000142).
  The flat build's job log shows `{default}` `winpe No`
  (`18:35:32.729`), so no `/MININT`, `InitIsWinPEMode=0`, and `PoInitSystem`
  does **not** log the WinPE reason in the flat boot.  (`NtPowerInformation`
  (24), the only other reason-logging site, has no caller in this image's
  System32 or drivers; every `NtPowerInformation`/`ZwPowerInformation` user
  was scanned.)
* The flat sleep attempt still produced no S3 entry: `com2_flat.out` ends with
  `S3 IO: OUT 0xB004 <- 0x1` (`SLP_TYP=0, S3=0, S5=0`, i.e. `SLP_EN` clear),
  as the ramdisk cell did.  **Why is unmeasured**: the flat cell's
  `powercfg /a` - the only place the reason list is visible - was lost with
  the journal.  A non-WinPE blocker may still be present; the next run's flat
  journal decides.
* **Fix (this commit, userland only).**  The ladder's journal path now falls
  back to `%SystemDrive%` when `C:` is absent: `set
  "JOURNAL=C:\vgpu-s3-journal.txt"` / `if not exist C:\ set
  "JOURNAL=%SystemDrive%\vgpu-s3-journal.txt"` (flat: `X:\...`; ramdisk: `C:`
  as before; the copy loop still seeds every volume).  The WinPE-marker
  section also records `SystemStartOptions` (MININT there ==
  `InitIsWinPEMode=1`) and `HKLM\SYSTEM\Setup\SystemSetupInProgress`.  No
  BCD/registry/kernel change; the offline `Control\MiniNT` key stays
  (SCM/winlogon/startnet need it).
* **What the next flat run must show.**  `vgpu-s3-journal_flat.txt` present
  (flat read-back), the flat `powercfg /a`, and the `SystemStartOptions` line.
  If `powercfg /a` offers S3 (expected: only Hibernate blocked by the upgrade
  reason) and `SetSuspendState` still does not write `SLP_EN`, the WinPE gate
  is cleared and the remaining failure is in the sleep-action/S3-entry path,
  not the key; if the flat `powercfg /a` still shows the WinPE line, the
  `SystemStartOptions` line shows whether MININT leaked into the load options
  (a loader/BCD issue, not the key).

**First run (50508833570 / `807aa67`): the flat disk and BCD are right; the
flat boot reaches the kernel and BSODs `CRITICAL_PROCESS_DIED`.**

* Flat image: `flat disk image: 3,024.0 MB sha256=3FAF5DD05ED4D90D362EF92C5766902000BFA712D8C5450AEE13907BFC4E585C`
  (75.5 s).  BCD: `Windows Boot Loader`: `device partition=W:`,
  `path \Windows\system32\winload.efi`, `osdevice partition=W:`, `winpe Yes`
  -> **`winpe No`** on `{default}`.
* The flat cell ran (after the AMD-V cell, `if: always()`): OVMF booted the
  flat disk, the hypervisor's ExitBootServices handoff fired at +197 s, both
  vCPUs launched, the AP's SIPI/VM86 path ran, `S3 ARMED` (dispatch hook,
  1 AP park slot, 2 CPUs) - the guest reached the Windows kernel.
* The screen (`console_flat.png`) is the bugcheck screen:
  **`Stop code: CRITICAL_PROCESS_DIED`**.  No desktop, no ladder, no journal
  (`no S3 journal in the disk image`), boot wall 1,715.7 s
  (stop `ebs+1500s`).  `com2_flat.out` ends with the guest's `IO exit #5:
  OUT 0xB004 <- 0x1` (SLP_TYP=0 - not a sleep) and `root NMI` to both CPUs.
* The flat assert failed stage 4 (the screen is the bugcheck, not the
  console) and then crashed on its own 32-bit cast:
  `$res.Bytes = [int]$fs.Length` overflows on the 3.17 GB flat image
  (`assert-winpe.ps1` was written for the 513 MB `winpe.img`).  Fixed to
  `[int64]` this commit; its stages 5/5b have therefore not yet run against
  a flat image.
* So `winpe off` on the flat image gets past the ramdisk-only 0xF8, but the
  WinPE userland does not survive the normal (non-WinPE) kernel boot.  The
  next step was to identify the critical process that dies (kernel debug or
  the guest's own crash context) before the S3 ladder can run under
  `winpe off` - done below.
* Also: the AMD-V ramdisk cell is still red on stage 5b - see §3.18: the
  "driver never touches the virtio-gpu" is the host stopping the guest before
  the driver runs; the VT-x ramdisk cell is green.

**Diagnosis and fix (2026-12-19): SCM terminates itself on the missing
`WudfPlatform.dll`; the fix is the offline `Control\MiniNT` marker.**

The dying critical process is `services.exe` (the Service Control Manager),
not winlogon/wininit: the WIM's `services.exe` (10.0.26100.1) has a
WinPE-gated WUDF-platform probe in its auto-start init, and the non-WinPE
branch of that probe ends in `TerminateProcess(GetCurrentProcess(), 0)` when
`WudfPlatform.dll` fails to load.  The chain, read off the WIM's own
`services.exe` (RVA = file VA - 0x140000000):

* `IsWinPE()` at RVA `0x94ec8` is
  `RegOpenKeyExW(HKLM, "System\CurrentControlSet\Control\MiniNT")`; it returns
  1 iff the key opens.  In WinPE mode the key exists because the kernel's
  `CreateMiniNtBootKey` creates it: `ntoskrnl` `Phase1InitializationDiscard`
  at RVA `0xba80dc` calls it only when `InitIsWinPEMode` is non-zero, and
  `InitIsWinPEMode` is set from `strstr(LoadOptions, "MININT")` at
  `0xba7282` - `winpe off` removes the MININT load option, so the key is
  absent.  (This also corrects [WINPE_MININT_PROBE.md](WINPE_MININT_PROBE.md):
  the offline hive has no `MiniNT` key **because the kernel creates it at
  runtime**; the missing key is not evidence that the marker is unused.)
* The SCM entry point (`0x69ce0` -> `0x69b50`) calls `0x8be8c` at `0x69c56`;
  that guard opens `Global\SC_AutoStartComplete` and, on a boot with the
  event absent, calls `RtlSetProcessIsCritical(TRUE, FALSE, NULL)` at
  `0x8bec7` and then the SCM auto-start init `0x8e964` at `0x8bef1`.  (SCM
  creates `SC_AutoStartComplete` inside that init at `0x8ee89` -
  `CreateEventW` at `0x4c3ce`, after the guard's `OpenEventW`; wininit's own
  boot path opens the same event at `0x3c7b9`.)
* `0x8e964` calls `0x552d4` at `0x8f70e`.  `0x552d4` is the WUDF-platform
  probe: `call 0x94ec8` at `0x5535f`; in WinPE it logs and returns `0x32`
  (`ERROR_NOT_SUPPORTED`) without loading anything; otherwise it
  `LoadLibraryW("WudfPlatform.dll")`, `GetProcAddress(...,
  "GetAndInitializePlatformObject")`, and calls it.
* the caller at `0x8f70e` accepts 0 or `0x32`; any other return - e.g.
  `126` (`ERROR_MOD_NOT_FOUND`), because **the WinPE WIM has no
  `WudfPlatform.dll`** (zero `wudf*` entries in the 17,276-file inventory;
  a full Windows `System32` has it) - jumps to `0x8ead0`, whose error path
  reaches `TerminateProcess(GetCurrentProcess(), 0)` at `0x8eb71`.

The process was made critical one call earlier (`RtlSetProcessIsCritical` at
`0x8bec7`), so the self-termination is `STOP 0xEF CRITICAL_PROCESS_DIED` -
the screen the flat run shows.  In the ramdisk cells the same probe returns
`0x32` and SCM proceeds, which is why the same WIM boots under `winpe Yes`.
The mechanism predicts the bugcheck after the kernel starts SCM and before
`startnet.cmd`, which is what the flat run shows: no marker, no journal, and
about three minutes from EBS to the last COM2 write (artifact file times
16:47:52 -> 16:51:22 on the runner) for SCM's auto-start phase.  (A KD
bugcheck capture would confirm the process name and is not part of this run;
the marker fix is testable without one.)

**Fix (this commit, `Build the flat WinPE disk`): re-create the runtime
`Control\MiniNT` key in the flat image's SYSTEM hive** - empty, as the kernel
creates it.  `W:\Windows\System32\config\SYSTEM` is loaded with `reg load`,
`ControlSet<Current>\Control\MiniNT` is added with `reg add`, unloaded, then
loaded again to prove the key is in the hive **file**; every step throws with
its rc on failure.  SCM then takes its WinPE branch and returns `0x32`;
winlogon/smss/wininit's MiniNT checks likewise see WinPE.  The kernel stays
non-WinPE: `InitIsWinPEMode` is 0, so the S3 refusal - `PoInitSystem` ->
`PopLogSleepDisabled(0x10, 0xf)` only when `InitIsWinPEMode` is set (RVA
`0xbfa42d`, symbol `PopLogSleepDisabled`) - stays gone; the power stack
(`powercfg`/`powrprof`/`umpo`/`umpdc`) has no `MiniNT`/`WinPE` reference, so
the marker does not re-arm the WinPE power policy.  The key is added to the
flat image only; the ramdisk cells are untouched.

**What the next run must show.**  The flat build step logs the two
`ControlSet001\Control\MiniNT` queries (loaded and reloaded).  The flat cell
then reaches userland: the disk marker (`WINPE-MARK.TXT`), the ladder journal
(`...-VTX2-... VGPU-LADDER-START`), and the journal's own `reg query ...
MiniNT` line (the key present, not `MiniNT key ABSENT`).  `powercfg /a` should
now offer Standby (S3) without "Windows Preinstallation Environment does not
support this standby state"; `SetSuspendState` should reach the driver's S3
trap (`SLP_EN` / `SLP_TYP=1`) instead of returning rc=0 without a write, and
the hypervisor's S3 entry / FACS wake / resume becomes the measured item.  If
the flat boot still bugchecks, the marker did not remove the cause; the next
diagnostic is a KD bugcheck capture on the flat cell, not a kernel/driver
patch.

**Residual uncertainty.**  (a) `reg load`/`reg add` on the applied image is
new to this job and needs admin (the runner has it: the same step already
runs `diskpart`, `dism` and `bcdedit`); a failure throws and logs, so it is
visible rather than silent.  (b) Other full-Windows-only paths may exist
under `winpe off`; the marker makes the userland's own WinPE branches run,
but `wininit`'s BCD/firmware maintenance keys on `SystemStartOptions`
(`MININT`, from the loader) rather than the key and still takes the non-WinPE
branch.  Its two callers (`0x4e767`, `0x4f346`) only log / choose a BCD store
close flag, so this is not expected to be fatal; the next run's evidence
says whether it is.  (c) The S3 cycle itself is still unmeasured: this run
reaches the point where the ladder can test it for the first time under a
normal kernel.

### 3.18 Run 50508833570 (`807aa67`): the AMD-V "driver never touches the virtio-gpu" is the journal read-back, not the driver

The AMD-V stage-5b failure of runs 50456890810 (§3.15) and 50460062730 (§3.16)
is not a virtio-gpu, Dxgk or hypervisor defect: **the host stopped the AMD-V
guest two seconds after the S3 ladder started, before the PnP workaround and
before `viogpudo.sys` was installed.**  `Find-DiskJournal` reads a raw 64 KiB
linear window from the cell's anchor, not a FAT walk, and the merged cells
shared one `winpe.img`: the VT-x cell runs first and leaves its journal on the
FAT32 volume; the AMD-V cell deletes that file, but its freed clusters still
hold it.  The AMD-V window returned the VT-x journal after the first AMD-V
lines, and the stale `-VTX2-... VGPU-LADDER-DONE` made the host stop the guest
at `+829 s`, two seconds after the early snapshot at `+827 s`.

Evidence (run 50508833570, `807aa67`):

* `vgpu-s3-journal_amd2.txt` is the VT-x journal after its first ~300 bytes:
  `AMD2` appears once (the anchor, byte 34), `VTX2` eight times (bytes 9945,
  14086, 16435, ..., 20002); the first two lines are the AMD-V guest's
  (`...-AMD2-... VGPU-LADDER-START` and `[diag] console snapshot wait start
  16:32:54.16`, the latter with the AMD-V wall time), the rest is the stale
  VT-x journal (16:16:00), including `...-VTX2-... VGPU-AFTER-SLEEP rc=0` and
  `VGPU-LADDER-DONE`.  The genuine AMD-V content is only those first two
  lines: no `[diag] console snapshot wait end` (the 15 s `ping -n 16` wait
  never finished), no `pnputil /remove-device`/`scan-devices`, no
  `=== viogpudo driver presence ===`.
* Job log: `+349 s: 2-CPU SVM EBS handoff seen`, `+827 s: early console
  snapshot taken`, `+829 s: S3 ladder DONE found in the disk journal -
  stopping`, `2-CPU SVM boot wall: 829.4 s (stop: ladder-done-disk)`.  The
  same pattern is in runs 50460062730 (`+933 s` snapshot, `+935 s` stop) and
  50504491061 (`+943 s`, `+945 s`); the VT-x cell in those runs ran to
  `+1068 s`/`+1105 s` (and `+1000 s` here) and its journal is genuine
  (`VTX2` only).
* `bochs_amd2.log` ends at emulated 140.1 s, about 4 s after the AMD-V
  guest's wait start (the guest's `%TIME%` 16:32:54 against Bochs' `time0`
  16:30:38).  The VT-x cell of the same run shows what the AMD-V guest was
  denied: wait start 16:16:00.51 (~133 s emulated from `time0` 16:13:48),
  wait end 16:16:15.65 (~148 s), PnP rescan at 149.47 s (`PIRQ A# = 0x05`,
  `new IRQ line = 5`, BARs zeroed and reassigned), driver init at 149.56 s.
  The AMD-V log shows no PCI re-enumeration after 92.8 s: no `new IRQ line`,
  no BAR rewrite, no `PIRQ` change - the VT-x cell was still running when the
  AMD-V guest was killed.
* Stage 5 ("the guest's own S3 ladder") and the journal half of stage 5b
  (`Status: Started`, `oem0.inf`, `viogpudo.sys PRESENT`, `VioGpuDod`) passed
  on those stale VT-x lines.  The AMD-V guest's `IRQ 10` is from the boot
  enumeration (12.38 s / 91.9 s), not from a driver start.
* AMD-V binding is not CPU-vendor specific: the older genuine AMD journals
  (50409122606 `wp-52cb41c`, 50420990579 `wp-00538b9`, 50394889870 `wp-958365b`)
  show the PnP workaround and `oem0.inf`/`Status: Started` on AMD-V.  Earlier
  captures were already fragmented (mixed `AMD2` and stale `VTX2` clusters -
  e.g. wp-52cb41c, wp-00538b9): the old substring stage 5 could pass on the
  VT-X `VGPU-BEFORE-SLEEP`/`AFTER-SLEEP`/`LADDER-DONE` lines even when the
  AMD-V guest's own ladder had not finished (wp-00538b9 has only the AMD2
  `VGPU-LADDER-START` and `VGPU-POWERCFG-DONE`).  In run 50508833570 the
  early-snapshot wait leaves only the first two AMD-V lines in the window at
  the host's first read, so the stale line stops the guest before it can
  finish.

**Fix** (same commit):

* `winpe.yml`: the FAT32 build step saves a pristine `winpe-amd.img` copy
  before the VT-x cell boots `winpe.img`; the AMD-V boot and assert steps use
  the copy, so the raw window cannot see the VT-x journal.  The stop
  conditions in all three cells match only THIS cell's expanded marker
  (`$markerPrefix-<n>-<n> VGPU-...`), and the early-snapshot trigger requires
  this cell's `VGPU-LADDER-START` followed by `[diag] console snapshot wait
  start` - a stale line cannot stop a cell early.
* `assert-winpe.ps1`: stage 5 requires this cell's own expanded marker on the
  four `VGPU-*` lines; stage 5b additionally requires this cell's own
  `VGPU-POWERCFG-DONE` line (written after the PnP workaround and before the
  viogpudo sections), so the generic binding sections cannot be the other
  cell's.  Foreign `-VTX2-`/`-AMD2-` bytes in the raw window are reported as a
  note and never count as this cell's evidence.  The old strict substring
  checks would have passed stage 5 on the stale VT-X markers.

**What the next run must show.**  An AMD-V journal with `AMD2` markers, the
`wait end`, the PnP workaround sections and `oem0.inf`/Started; the AMD-V
Bochs log with the rescan (IRQ/BAR rewrite) and then `virtio-gpu:` register
accesses, `queue 0/1 enabled`, `DRIVER_OK`, and the command/ISR path.  If the
rescan and binding are genuine and the device is still untouched, only then
is the remaining question a real AMD-V driver/Dxgk/hypervisor one (the next
diagnostic would be the `DxgkCbReadDeviceSpace`/`DxgkCbMapMemory` path - kernel
debug or a device-visible config-write/first-BAR-access trace - not the
virtio-gpu registers).

### 3.19 Runs 50529649035 (`cd53c86`) and 50538223229 (`c544186`): the four-cell matrix is green; the AMD-V virtio-vga passes; the flat boot reaches the ladder

**The AMD-V cell's first real virtio-vga test passes.**  Run 50529649035
(`cd53c86`) and 50538223229 (`c544186`): `REQUIRED: WinPE S3 / AMD-V` and its
assert are green.  `assertion_amd2.txt`: stage 4 screen PASS, marker
`WINPE-CONSOLE-REACHED-...-AMD2-...`, NPROC=2, stage 5 s3 ladder PASS (the
guest's own journal carries all five markers), stage 5 viogpudo PASS
(`SUBSYS_11001AF4`, `viogpudo.sys` present, `VioGpuDod` bound to the Display
class, `Status: Started`, virtio queues enabled and `DRIVER_OK`); the winpe
job and the rig run (Linux S3 VT-x + AMD-V) are `success`.  The pristine
`winpe-amd.img`, the this-cell-only markers and the AMD-V journal are what
made the difference - the earlier AMD-V "no device access" was the stale
VT-X journal stopping the guest 2 s into the ladder (§3.18).

**The flat `winpe off` cell reaches the desktop, the console and the ladder.**
`c544186` added the `JOURNAL=%SystemDrive%` fallback (the flat OS volume is
`X:`, there is no `C:`); the console shows `X:\Windows\system32\cmd.exe`,
`[diag] ladder start, JOURNAL=X:\vgpu-s3-journal.txt`, `[diag] C: MISSING`,
`[vgpu-ladder] gate VG=1 after 0 tries`, `MARK=WINPE-CONSOLE-REACHED-...-VTX2-
... NPROC=2`.  Flat assert stage 4 screen PASS and stage 4 marker PASS.

**Flat stage 5 still FAILS: the read-back saw only a 575-byte prefix, and the
guest halted in the hypervisor's S3 resume.**  The flat journal file exists
(`vgpu-s3-journal_flat.txt`, 65,538 B) but its TEXT stops after a 575-byte
prefix (`VGPU-LADDER-START`, `[diag] console snapshot wait start/end`,
`ROOT\BASICDISPLAY (BEFORE the PnP workaround)` and the first pnputil lines,
ending `Status: Started`; `Driver Name: basicdisplay.inf` is already absent);
everything after is other disk data, and `BEFORE-SLEEP`, `powercfg /a`,
`AFTER-SLEEP` and `LADDER-DONE` are not in the 64 KiB window the host reads.
The same run's flat assert also reports `CPU COUNT: the guest marker carries
no 'NPROC=<n>'` and `FORBIDDEN: fail-closed refusal (pattern: FAIL-CLOSED)`.
The three causes and the fixes are in the follow-up below.

**Flat follow-up (flat-bsod, `c544186`): the flat S3 gate is gone - S3 entry
works and the resume fails in the hypervisor's AP1 park; the read-back and
NPROC fixes are userland-only.**

* **The WinPE power refusal is gone in the flat boot.**  `com2_flat.out` shows
  a real S3 entry: `S3 IO: OUT 0xB004 <- 0x2401 (size 2) SLP_TYP=1 S3=1 S5=0
  armed=1 chain=0 slptyp=1/1 class=1` (`SLP_EN=1`), `S3 ENTRY: parking 1 AP(s)
  before BSP teardown`, `S3 entry: BSP VMX off, issuing real sleep OUT 0x2401
  -> port 0xB004`, then `S3 RESUME: boot-script dispatch - re-arming the
  hypervisor`.  So the flat `powercfg /a` offered S3 and `SetSuspendState`
  wrote `SLP_EN`; `winpe off` + the MiniNT key is not refused by the kernel.
* **The remaining failure is the hypervisor's S3 resume AP park, not the
  guest:** `S3 park: re-published 1 AP slot(s) after the reset`, `S3 resume:
  AP1 park slot=0x9E000 (SIPI vector 0x9E) vmcs=0xBEDB0000 flag=0x9E110 -
  sending the park SIPI`, then `S3 resume: AP1 (APIC 1) did not park`,
  `S3 resume: 0/1 AP(s) parked under the hypervisor`, `S3-REARM-FAIL step=6
  detail=0x1 - refusing to resume bare; halting (fail-closed, marker in the S3
  wake block at +0x260)`, `[Gfx] panic painted ...`; the flat cell stopped on
  `boot-death` at 1,123.3 s.  The assert's `FORBIDDEN` is therefore a **real**
  hypervisor refusal (not a false positive), and `AFTER-SLEEP`/`LADDER-DONE`
  were never written because the guest never resumed.  Do not silence the
  pattern; the AP1 park on S3 resume is the next (hypervisor-side) item.
* **Why the read-back saw only 575 bytes:** the flat OS volume `X:` is NTFS
  (label `WINPE`); `Find-DiskJournal` reads a raw 64 KiB contiguous window
  from the first anchor, which held only the journal's 575-byte prefix and
  then stale/other disk data.  The ladder did append to `X:\...` (no
  redirect/handle bug); `powercfg /a` and `VGPU-BEFORE-SLEEP` were appended
  but are outside the window (later NTFS clusters, or dirty pages lost at the
  S3 halt - the raw window cannot tell).  `AFTER-SLEEP`/`LADDER-DONE` were
  never written (the halt above).  The journal also had no second copy: the
  copy/S3-marker loops omitted `X:` and no other lettered volume existed.  The
  two "The system cannot find the file specified." lines after `[diag] C:
  MISSING` are the `VGPU-LADDER-START` and `VGPU-CONSOLE-SNAPSHOT` `1>>COM2`
  echoes failing (COM1/COM2 carry no guest text on this media), not the
  journal redirects.
* **Why NPROC failed:** the flat boot wrote **no `WINPE-MARK.TXT`**: the
  marker-write loop (like the S3-marker and journal-copy loops and the
  `[vols]` scans) listed `C..W,Y,Z` and omitted `X:` - in the ramdisk cells
  `X:` is the RAM disk, in the flat boot `X:` is the NTFS OS volume and the
  only lettered volume.  The marker the assert found was the journal's first
  line (`<marker> VGPU-LADDER-START`, no NPROC); `$markerLine` itself writes
  `NPROC=%NUMBER_OF_PROCESSORS%` (console `... NPROC=2`).
* **Fix (userland/read-back only).**  When `C:` is absent (flat), startnet
  mounts the FAT32 ESP as `S:` with `mountvol S: /s` before the marker write;
  the ladder mounts it again if wpeinit dropped it and sets `JOURNAL` =
  `S:\vgpu-s3-journal.txt` (fallback `%SystemDrive%`).  The ESP is at the start
  of the flat image, so the raw window finds the contiguous FAT journal first.
  Every `for %%d in (...)` marker/copy/S3-marker loop and the `[vols]` scans
  now include `X:` (ramdisk: harmless RAM-disk writes; flat: `WINPE-MARK.TXT`
  with `NPROC=2`, the journal copies and the S3 marker files on the OS volume).
  `assert-winpe.ps1`'s `Find-DiskMarker` keeps scanning for the
  `marker NPROC=<n>` form and returns that occurrence (falling back to the
  first hit).
* **What the next flat run must show.**  Console `[diag] S: mounted`,
  `[vols] X: PRESENT` and `[vols] S: PRESENT`; `vgpu-s3-journal_flat.txt` full
  text with `=== powercfg /a ===` (S3 offered; expected no WinPE line;
  Hibernate may still carry the upgrade reason; S1/S2 firmware lines; S0
  idle), `VGPU-BEFORE-SLEEP`, and the `SystemStartOptions` line (no MININT);
  stage 4 NPROC PASS.  Stage 5 will still fail on `AFTER-SLEEP`/`LADDER-DONE`
  and `FORBIDDEN: FAIL-CLOSED` until the hypervisor S3-resume AP1 park is
  fixed; stage 5b (viogpudo binding) should pass with the full journal.

### 3.20 Run 50548118050 (`23d23d4`): the flat WinPE S3 cycle PASSES (VT-x); the flat AMD-V cell added

**The full S3 cycle now works in WinPE** (flat `winpe off` + the offline `Control\MiniNT`
marker, 2-CPU VT-x): S3 is offered, the guest enters S3 (`SLP_EN` + `SLP_TYP=1`), the
hypervisor parks the AP, sleeps and resumes, the AP re-parks, the BSP is re-launched
through the firmware wake chain, and the guest resumes and finishes the ladder.

* **`powercfg /a` on the flat boot** (journal on the ESP at `S:`):
  `The following sleep states are available on this system: Standby (S3)`;
  not available: S1/S2 (firmware), Hibernate ("Windows does not support
  Hibernate during the upgrade process"), S0 Low Power Idle (firmware),
  Hybrid Sleep/Fast Startup (Hibernation).  No "Windows Preinstallation
  Environment" line.  `powercfg /requests`: DISPLAY None, SYSTEM None.
  `SystemStartOptions = NOEXECUTE=OPTOUT  FVEBOOT=2650112  NOVGA` (no MININT),
  `SystemSetupInProgress = 0x1`.
* **The cycle**: `VGPU-BEFORE-SLEEP` -> `SetSuspendState` -> `S3 IO: OUT 0xB004 <-
  0x2401 (SLP_TYP=1 S3=1)` -> `S3 ENTRY: 1/1 AP(s) parked` -> real sleep ->
  `S3 RESUME: boot-script dispatch - re-arming the hypervisor` ->
  `S3 park: re-published 1 AP slot(s) ... rebuilt and VMCLEARed 1 park
  VMCS(es)` -> `S3 resume: 1/1 AP(s) parked under the hypervisor` ->
  `S3 resume: BSP re-launched into VMX non-root - wake vector will run as a
  guest` -> firmware AP (`SIPI 0x9F`) -> OS AP (`SIPI 0x01`) ->
  `VGPU-AFTER-SLEEP rc=0` -> `VGPU-LADDER-DONE`.
* **The fix that made the resume work** (`23d23d4`): our own first resume left
  the AP on the park VMCS (the stub VMPTRLD/VMLAUNCHes it; HandleSipi keeps
  using the current VMCS), so the second S3 entry left that VMCS **launched in
  RAM** across the reset and the second resume's VMLAUNCH failed
  (`VMFAIL: VMLAUNCH with non-clear VMCS!` -> `AP1 did not park` ->
  `S3-REARM-FAIL step=6` fail-closed halt).  `S3RebuildParkVmcs` now rebuilds
  and **VMCLEARs** each AP park VMCS at resume (park stub: VMCLEAR before
  VMPTRLD), and `Vmx.c` publishes the host-stack-pool latch into the relocated
  image so the resume-time rebuild does not allocate a second pool.  The flat
  run suspends twice (a recovered first S3 at ~139.7 s + the ladder's at
  ~276.3 s); Linux/rig suspends once, which is why it was already green.
* **The flat journal read-back** (`39eb04e`): the flat OS volume is `X:` (NTFS)
  and the raw 64 KiB window only held a 575-byte prefix; the ESP is now mounted
  at `S:` before the marker write and the journal lives there (FAT: contiguous,
  the raw window follows it); `X:` is in every volume loop (the marker carries
  NPROC=2); `Find-DiskMarker` prefers the `NPROC=<n>` occurrence.
* **Assert**: `WINPE ASSERTION: PASS` - stage 4 screen/marker/NPROC=2, stage 5
  s3 ladder (all five markers), stage 5 viogpudo (queues enabled, DRIVER_OK).
  The flat assert is still `continue-on-error` for now; it passed on its own.
* **Four-cell matrix**: `winpe` (`23d23d4`) success (VT-x, AMD-V, flat VT-x
  with the S3 cycle) and `rig` (`23d23d4`) success (Linux S3 VT-x + AMD-V).
* **Flat AMD-V cell added** this commit: the same flat image (a pristine
  `winpe-flat-amd.img` copy is saved before the flat VT-x cell boots the
  original) on `turion64_tyler`, the same ladder, marker `...-AMD2`, its own
  `_flatamd` evidence files and assert.  The AMD-V flat S3 entry/resume (the
  FACS wake chain) is the next measurement.

### 3.21 Flat WinPE AMD-V S3: the wake-VMCB selector (`d24a76c`), the host NMI gate on resume (`10b8e22`), and the passing required run

**The full S3 cycle now works in WinPE on AMD-V too** (flat `winpe off` +
offline `Control\MiniNT`, 2 vCPUs on `turion64_tyler`, `BX_VIRTIO_GPU=1`).
Two defects sat between "the guest reaches the wake chain" and "the guest
resumes and finishes the ladder"; both were in the hypervisor's own state, not
in the guest.

* **First (`36bd96b`, run 50579646840): the guest triple-faulted after the wake.**
  After `36bd96b` (X_FWV zeroed, so OVMF takes the 16-bit transfer) the flat
  AMD-V chain did every hypervisor-side step: `S3-SVM: PM1 write port=0xB004
  size=2 value=0x2401 -> pm1=0x2401 SLP_TYP=1 class=1 armed=1`; `S3 wake:
  FACS=... len=0x40 ver=2 guest FWV=0x1000 X_FWV=0x0 page=0x9D000 backend=2`;
  the stub published at 0x9D000 with `FACS+0x0C=0x9D000` and `FACS+0x18=0x0`;
  COM1 `Transfer to 16bit OS waking vector - 9D000` and `AMG4PEC3LK`; COM2
  `S3 WAKE: stage 3 (C) entered`; `S3-SVM: post-reset entry ... guest vector
  0x1000`; `SVM re-enabled from the reset state - EFER=0x1500 (SVME=1)`; `AP
  re-park: 1/1 AP(s) back under SVM after the reset`; `invariant holds -
  guest_visible_cpus=2`; `S3-SVM: VMRUN -> guest at CS:IP 0100:0000 (linear
  0x1000), real mode`.  The guest then **triple-faulted**: `guest triple-faulted
  (#VMEXIT 0x7F): rip=0x675 cr3=0x0 cr0=0x11`, shutdown dump `Idtr=0x0/0xFFFF
  Gdtr=0x0/0x0 Cs=0x0` - a zero GDT and the real-mode IVT.
  *Cause:* the OS trampoline at 0x1000 (the same code the AP SIPI path enters
  at `CS=0x100`) derives DS from CS and then runs `addr32 lgdt [0xC]` through
  DS; `SvmS3BuildWakeVmcb` had set `CS.base = 0x1000` but left `CS.selector =
  0`, so DS became 0, the LGDT read the zeroed IVT at 0x000C, GDTR stayed
  0x0/0x0 and the protected-mode far jump after the `mov cr0` at `rip=0x672`
  faulted with no IDT to take it.  (The `VMRUN -> guest at CS:IP 0100:0000`
  line was computed from the vector, not read from the VMCB, so it printed the
  intended selector while the VMCB held 0.)
  *Fix (`d24a76c`):* `SvmS3BuildWakeVmcb` sets `CS.selector = (vector >> 4) &
  0xFFFF` alongside `CS.base = vector & 0xFFFF0` and `IP = vector & 0xF` - the
  same real-mode CS a reset entry and the AP SIPI give.

* **Second (`43c46a1`, run 50632822206): the guest resumed, then the host reset
  the machine during the AP's NMI doorbell.**  With the selector fixed the
  guest resumed for real: COM2 `S3-SVM: VMRUN -> guest at CS:IP 0100:0000`, the
  guest's first post-resume PM1 write `S3-SVM: PM1 write port=0xB004 size=2
  value=0x1 -> pm1=0x0001 SLP_TYP=0 class=0 armed=1` (the same write the VT-x
  path makes after resume), then `[AP-RUN] cpu=0x00000001 entry=0x0009E440`
  (the parked AP takes the OS's INIT); the next COM2 line is a second driver
  entry (`early self-copy`) - the machine had **reset** ~13.4 ms after the PM1
  write (COM1: `AMG4PEC3LK` followed by `SecCoreStartupWithStack`, then a fresh
  cold boot picking `Windows Boot Manager`; the second boot's Windows is the
  one that idles on both CPUs at `RIP=0xFFFFF802C18563BE`, not the resumed
  guest).  The resumed guest never got to write `VGPU-BEFORE-SLEEP` to disk:
  the pre-sleep journal copy carries `VGPU-LADDER-START`, `powercfg /a`,
  `VGPU-POWERCFG-DONE` and `VGPU-MSDD-SNAPSHOT`, but not the three post-sleep
  markers, so `assertion_flatamd.txt` reported stage 4 PASS, stage 5b PASS,
  stage 5 FAIL (`the guest's journal lacks: VGPU-BEFORE-SLEEP, VGPU-AFTER-SLEEP
  rc=0, VGPU-LADDER-DONE`); the boot step itself ended at `stop=ebs+1500s`.
  *Evidence and cause:* the crash is the AP's NMI doorbell, not a guest
  shutdown: the Bochs log shows `[APIC0] Deliver NMI` at 143494458231, and 121
  ns later the CPU0 dump `RIP=00000000bead329c` / `0x00000000bead329c>> ret :
  C3` / `exception(): 3rd (13) exception with no resolution, shutdown status is
  00h, resetting` / `bx_pc_system_c::Reset(HARDWARE)` - a **host-mode** fault
  (host CR3 identity, EFER `0x1500`, RSP `0x9D9D8` on the wake stack; no VMEXIT
  or guest shutdown in between).  `0xBEAD329C` is RVA `0x129C` of the WinPE
  driver build - **`AsmSvmStgi`'s `ret`** (`0x1299 stgi; 0x129C ret`; the exact
  WinPE driver PE was extracted from the firmware's LZMA FVMAIN to map it).
  The only caller of STGI there is `SvmHostTakePendingNmi()` from
  `SvmApHandleNmi()`: the AP's NMI doorbell (`#VMEXIT 0x61`), whose latched NMI
  `STGI` is supposed to release to the host gate.
  `SvmHostInstallNmiGate()` keeps `mSvmHostNmiReady` in RAM, which **survives
  S3**, and returned early while the live IDTR at that point was the wake
  stub's `0/0xFFFF` (real-mode IVT - `S3Resume.c` sets `S3_WAKE_IDTR` "base 0:
  any fault is a clean reset").  `STGI` therefore released the latched
  doorbell NMI through an IDT with no valid long-mode gate: #GP, no host gate
  to take it, triple fault, reset.  The cold boot is unaffected (its gate is
  installed at ExitBootServices with the firmware IDT), and the Linux AMD-V S3
  rig arm passed without it (the WinPE doorbell path was the first to release a
  latched NMI after a resume).
  *Fix (`10b8e22`):* `SvmHostInstallNmiGate` now treats "installed" as the
  **live** IDTR being the gate copy (`base == mSvmHostNmiIdt`, `limit ==
  0xFFF`), not the RAM flag; it clears the stale flag and rebuilds the gate
  when the live IDTR is something else.  The limit guard admits the wake
  stub's `base 0 / limit 0xFFFF` sentinel (the gate copy writes all 256 gates
  itself, so nothing is copied from the old table; a long-mode host cannot run
  on the sentinel anyway).  The call before `SvmApS3Repark` now really installs
  the gate, so `SvmApS3Repark` records `DoorbellEnable=1`, the wake VMCB arms
  the NMI intercept, and the resumed OS's AP start takes the cold-boot doorbell
  path.

* **The `-SvmMode` CI defect (`43c46a1`).**  `assert-winpe.ps1` needs `-SvmMode`
  on an AMD boot: without it stage 1 demands the VT-x KAT/VMX lines and stage 3
  demands `VMLAUNCH`/the VT-x EBS line, so the 36bd96b capture reported stage 1
  and 3 FAIL on a healthy SVM boot even though every SVM pattern is present in
  `com2_flatamd.out` (`backend: gate SELECTED=SVM`, `backend: launch ...
  VMX-entry-calls=0 SVM-entry-calls=2`, `SVM identity map: PASS`, `SVM:
  ExitBootServices handoff`, `SVM: guest CPU pin - MADT enabled=2 of 2`, first
  `#VMEXIT 0x7B`).  The flat AMD-V assert now passes `SvmMode = $true`, and both
  flat asserts are required (no `continue-on-error`).

* **The passing required run (`10b8e22`, winpe run 50643103693; rig run
  50643103642).**  The flat AMD-V guest wakes, resumes, brings its AP up
  through the doorbell and finishes the ladder: `vgpu-s3-journal_flatamd.txt` carries
  `VGPU-LADDER-START`, `=== powercfg /a ===` (`Standby (S3)` available, no
  WinPE line), `VGPU-BEFORE-SLEEP`, `VGPU-AFTER-SLEEP rc=0`, `VGPU-LADDER-DONE`;
  `assertion_flatamd.txt`: `WINPE ASSERTION: PASS` (stage 4 screen/marker/
  NPROC=2, stage 5 s3 ladder, stage 5 viogpudo); COM2 shows `S3-SVM: VMRUN ->
  guest at CS:IP 0100:0000`, the post-resume PM1 write `0xB004<-0x1`,
  `[AP-RUN]` (line 295), `[AP-VV] source=Scan-Refused why=no-match` (line 299,
  as on the cold boot), `[AP-VECTOR] vv=0x1`, `[AP-START]` (line 360), then guest
  `HLT idle` on both CPUs and no reset or second driver entry.  `rig` is green
  too (Linux S3 VT-x/AMD-V and the PI resume; the Linux AMD-V S3 arm's
  post-resume COM2 is unchanged: `source=Scan`, `[AP-START]`, `nmi=0`).
* **State**: flat VT-x and flat AMD-V asserts are required, the two ramdisk
  WinPE cells and both Linux S3 arms stay required, and `winpe` + `rig` are
  green on `10b8e22`.  The two flat cells are the S3-in-WinPE proof for the two
  back-ends; the ramdisk cells remain the required boot/ladder cells.

### 3.22 Run 50714417951 (`fd88f7d`): three suspend/resume cycles in all four WinPE cells

**Result: all four required WinPE cells PASS with three cycles each** (winpe run
**50714417951**, `fd88f7d`, `winpe` success; rig run 50714417895 also green).
`assertion_flat.txt`, `assertion_flatamd.txt`, `assertion_vtx2.txt` and
`assertion_amd2.txt` all report `WINPE ASSERTION: PASS`, with
`stage 5 s3 ladder : PASS (the guest's own journal carries all nine S3 markers
(three suspend/resume cycles))`.  Every extracted journal starts with the
clean snapshot header and carries `VGPU-LADDER-START`,
`VGPU-BEFORE-SLEEP cycle=1/2/3`, `VGPU-AFTER-SLEEP rc=0 cycle=1/2/3`,
`VGPU-LADDER-DONE` and `=== powercfg /a ===` (nine markers; the cell marker
prefix `WINPE-CONSOLE-REACHED-50714417951-<VTX2|AMD2>-<n>-<n>` on every VGPU
line):

```
WINPE-CONSOLE-REACHED-50714417951-VTX2-15504-31257 VGPU-FINAL-START
WINPE-CONSOLE-REACHED-50714417951-VTX2-15504-31257 VGPU-LADDER-START
... VGPU-BEFORE-SLEEP cycle=1 / VGPU-AFTER-SLEEP rc=0 cycle=1 ... cycle=2 ... cycle=3
WINPE-CONSOLE-REACHED-50714417951-VTX2-15504-31257 VGPU-LADDER-DONE
```

**The flat cells really resumed three times.**  The flat VT-x `com2_flat.out`
has 3x `S3 IO: OUT 0xB004 <- 0x2401`, `S3 ENTRY: parking 1 AP(s)`,
`S3 entry: 1/1 AP(s) parked`, `S3 RESUME: boot-script dispatch`, `S3 resume:
1/1 AP(s) parked`, `S3 resume: BSP re-launched into VMX non-root`, and 3x the
ring-0 16-bit transfer far jump + VM86 wake-guest entry; one `banner:` (single
boot, no reboot).  The flat AMD-V `com2_flatamd.out` has 3x `S3 WAKE: stage 3`,
`S3-SVM: post-reset entry`, `S3-SVM: AP re-park: 1/1 AP(s)`, `S3-SVM: VMRUN ->
guest at CS:IP 0100:0000` and `S3 wake: FACS=... guest FWV=0x1000`, 3x
`gdt2=0xCF93000000FFFF` in the publish read-back (restored at each entry), and
one `banner:` / one `S3-SVM: preparing` (single boot).  The ramdisk cells run
the same three-cycle ladder; under the WIM boot `SetSuspendState` still returns
rc=0 without an `SLP_EN` (as before §3.17), but their journals and asserts
carry the nine markers too.

**What the third cycle needed** (the first 3-cycle run `4c69d9f` failed three
of the four cells; `63c2199` fixed the cells but broke the AMD-V wake chain's
second entry; `fd88f7d` fixed that):

* **The journal read-back could split marker lines at cluster boundaries.**
  `4c69d9f`: the flat VT-x journal lost `VGPU-BEFORE-SLEEP cycle=3` (a cluster
  holding `VGPU-S3-BEFORE.TXT` sat between the live journal's clusters in the
  raw 64 KiB window), and the ramdisk VT-x journal had
  `VGPU-AFTER-SLEEP rc=0 cycle` followed by `VGPU-S3-BEFORE cycle=3` in the
  middle of the line.  The live journal (`C:\vgpu-s3-journal.txt`) is appended
  in place, so the raw window from the `LADDER-START` anchor is not the file.
  The ladder now writes, **before any stop marker is echoed**, a clean one-pass
  snapshot to every volume: `VGPU-FINAL-START`, the whole journal, the cycle-3
  `VGPU-AFTER-SLEEP rc=<rc> cycle=3` line and `VGPU-LADDER-DONE`
  (`for %%d ... (echo ... & type "%JOURNAL%" & echo ... & echo ...) > %%d:\vgpu-s3-final.txt`).
  The host's `Find-DiskJournal` anchors on `<cell>-<n>-<n> VGPU-FINAL-START`
  when present (falling back to `VGPU-LADDER-START` for the early-snapshot scan,
  which runs before the snapshot exists).  The COM2 cycle-3 `AFTER-SLEEP`
  fallback stop now also gives `VGPU-LADDER-DONE` a 60 s grace, so the host
  cannot kill Bochs between the `AFTER-SLEEP` echo and the snapshot/copy.
* **The wake page's GDT copy was overwritten by the OS between cycles.**
  `4c69d9f` flat AMD-V: cycle 2's publish read `gdt2=0xBEB1A0B7` (a
  page-table-like value) instead of `0x00CF93000000FFFF`; the wake stub's
  16->32-bit far jump through selector 0x18 faulted (`gate type 0 unsupported
  in long mode`), its IDT is base 0 by design, so the machine took a third #GP
  and cold-booted.  `S3WakeChainPublishEx` now rebuilds the stub page in place
  at every S3 entry: stub code + far-pointer immediates (0x000..0x200), GDT,
  GDTR, IDTR, far immediates, stack field and PML4 - the block is rewritten by
  the caller.  The rebuilt `gdt2` is what the `gdt2=` lines above read.
* **...without zeroing the page: the BSP's root stack is its stack area.**
  After a wake-chain resume the OS is entered with a VMCB/VMCS whose host RSP
  is the wake stack (`0x9DEF0`); the guest's next SLP_EN exit runs the S3 entry
  (and the publish) **on that stack**.  The first version of the rebuild
  (run `63c2199`) zeroed the page and wiped the running frames: the AMD-V Linux
  rig arm returned to RIP=0x10217, third #GP, cold boot at cycle 2; the flat
  WinPE AMD-V cell takes the same path.  `S3WakeBuildPage` now takes `Fresh`:
  `TRUE` at boot (zero + copy the whole template), `FALSE` at publish (copy
  0x000..0x200 and rewrite the tables/fields, leaving 0x200..0xFFF - the
  block is rewritten by the caller and the stack is not touched).  `fd88f7d`:
  the AMD-V Linux rig arm, the ramdisk AMD-V cell and the flat AMD-V cell all
  complete three cycles.

**Counterfactual runs** that made the fixes necessary: `4c69d9f` / winpe
50698750001 (ramdisk VT-x assert missing `AFTER-1`; flat VT-x assert missing
`BEFORE-3`; flat AMD-V cold-booted at cycle 2 - journal carried only
`VGPU-LADDER-START`; ramdisk AMD-V skipped because the ramdisk VT-x assert
failed first); `63c2199` / winpe 50709004032 (cancelled after the rig showed the
AMD-V Linux arm cold-booting at cycle 2 on the zeroed root stack; the ramdisk
VT-x/AMD-V cells already passed with the clean snapshot); `63c2199` / rig
50709004073 (Linux AMD-V: 3rd #GP at 81 s with RSP=0x9D8D0 inside the wake
page; VT-x arms green).  `fd88f7d`: rig **50714417895** success (synthetic VT-x
legacy + PI, Linux VT-x PI, Linux AMD-V) and winpe **50714417951** success.

### Old §4-§6 text (findings and follow-ups before this cleanup)

The old §4 (what this proves), §5 (the AMD-V cell) and §6 (findings and
follow-ups), as written before this cleanup:

### 4. What this proves, and what it does not

**Proved (emulator-only, by the guest's own output):**

* the patch-0018 virtio-gpu device presents the INF's exact hardware ID
  `PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`, and the device-gated ladder
  runs only when the device is present (`[vgpu-ladder] gate VG=1`);
* `powercfg`, `pnputil`, `rundll32` and `wevtutil` are available in the
  injected WinPE media; `powercfg /a`, `/requests`, `/lastwake`,
  `/devicequery wake_armed`, `/getactivescheme`, `pnputil /enum-devices`
  (class Display, problem, deviceid) and `pnputil /enum-drivers` all ran (the
  `wevtutil` channel opens fail because the image ships no event-log files);
* **`viogpudo` binds** (run 50394889870): after `pnputil /remove-device
  /deviceid "PCI\VEN_1AF4&DEV_1050"` + `pnputil /scan-devices` the device is
  the *Red Hat VirtIO GPU DOD controller*, Display class, `Status: Started`,
  `Driver Name: oem0.inf`; `viogpudo.sys PRESENT`; the `VioGpuDod` service
  exists (Start=3, `ImagePath=\SystemRoot\System32\drivers\viogpudo.sys`,
  Owners `oem0.inf`); the Display class key carries `InfSection=VioGpuDod_Inst`
  and `MatchingDeviceId=PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`;
* the guest's journal landed on `C:` and was read back from `winpe.img`; the
  ladder completed; `SetSuspendState 0,1,0` was called and returned rc=0;
* **the S3 refusal is unchanged by the binding**: `powercfg /a` reports
  "Windows Preinstallation Environment does not support this standby state"
  and "Graphics"; `powercfg /requests` has `DISPLAY: None`; no `SLP_EN` is
  written (COM2 shows only `OUT 0xB004 <- 0x0` and `<- 0x1`, `SLP_TYP=0`,
  `class=0`).

**Not proved:**

* **any S3 sleep or resume under WinPE on the ramdisk cells** - a WIM boot
  cannot clear the kernel's WinPE sleep policy: their three cycles are ladder
  calls with rc=0 and no `SLP_EN`.  The flat (`winpe off`) cells do complete
  real S3 cycles on both back-ends (§3.20-§3.22);
* **a full Windows installation** - every cell is WinPE;
* **anything beyond three suspend/resume cycles per cell**;
* **anything on real hardware** - the cell is Bochs 3.1 with a modelled
  virtio-gpu function and a modelled K8/Penryn CPU.

**What the Linux S3 arms prove instead.**  `boot-linux-s3` (VT-x) and
`boot-linux-amd-s3` (SVM) are real-OS S3 cycles: the OS writes `mem` to
`/sys/power/state`, the `SLP_EN` write is trapped and not resumed, the package
resets, the firmware/backend rebuilds and re-parks the AP, the guest resumes at
its own waking vector and brings CPU1 back (`S3INIT: WAKE-OK`,
`GUEST: S3-OK cpu1_online=1 online=[0-1]`, `GUEST: DONE`).  They are the
`Linux` half of the four-cell matrix in `CI.md`; the WinPE cells prove the
ladder, the bound virtio-gpu driver and (on the flat cells) the real WinPE S3
cycle (the `WinPE` half).
See `CI.md` "The four-cell S3 matrix (2026-12-16)".

### 5. The AMD-V WinPE S3 cell

The same ladder and the same five-marker stage-5 gate run on the AMD-V cell
(`turion64_tyler`, 2 vCPUs, 3072 MB), required since 2026-12-16:
`REQUIRED: WinPE S3 / AMD-V: 2-CPU WinPE on turion64_tyler (AMD-V + virtio-gpu
S3, merged)`.

It is **green** now: the AMD-V cell passes all five stages (console, marker,
`NPROC=2`, `[AP-PARKED]` + `[AP-START]`, and the guest's own S3 journal - nine
markers for the three-cycle ladder since §3.22), and the VT-x cell passes in
the same run.  The sequence of defects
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

The **ramdisk** AMD-V WinPE cell proves the same things as the VT-x one: an
SVM-booted WinPE guest, 2 CPUs, the device-gated ladder and its journal.  The
**flat AMD-V cell (§3.21) proves the full S3 cycle on SVM**, with viogpudo bound
and the guest's own journal; the ramdisk cell above stays required as the
ladder/device cell.  The last defect was the AMD-V wake VMCB's zero
`CS.selector` (`d24a76c`), plus the missing `-SvmMode` in the flat AMD-V assert.
Both AMD-V WinPE cells and both VT-x cells pass three cycles each (§3.22, run
50714417951): the wake page is rebuilt in place at every S3 entry (without
touching the root stack) and the journal is read from a clean one-pass snapshot
(`VGPU-FINAL-START`).

### 6. Findings and follow-ups

1. **The subsystem-ID swap is fixed (`71a60e0`) and measured in CI.**  PCI
   config 0x2C is the Subsystem Vendor ID and 0x2E the Subsystem ID; the patch
   had written them the other way round, so Windows built `SUBSYS_1AF41100`
   instead of the INF's `SUBSYS_11001AF4`.  The fixed guest enumerates the
   INF's exact hardware ID and PnP matches `oem0.inf` / `viogpudo.inf`.
2. **The WinPE ADK 26100+ PnP regression is measured, and its workaround binds
   viogpudo (`958365b`, run 50394889870).**  After the INF match the device was
   Problem 18 (`CM_PROB_REINSTALL`) / `0xC0000493`
   (`STATUS_PNP_REBOOT_REQUIRED`) - the documented regression (WinPE never
   reboots, so the flag never clears).  `pnputil /remove-device /deviceid
   "PCI\VEN_1AF4&DEV_1050"` + `pnputil /scan-devices` (and a 60 s poll for
   `viogpudo.sys`, with a `drvload` fallback) installs the driver: the device
   is *Red Hat VirtIO GPU DOD controller*, Display class, `Status: Started`,
   `oem0.inf`, `viogpudo.sys PRESENT`, service `VioGpuDod`.  `assert-winpe.ps1`
   **stage 5b** requires it in both WinPE S3 cells; both passed.
3. **The S3 refusal: the virtio-vga handoff clears "Graphics"; binding viogpudo
   alone did not.**  `powercfg /a` still lists *"Windows Preinstallation
   Environment does not support this standby state"* and *"An internal system
   component has disabled this standby state. Graphics"*; `powercfg /requests`
   is `DISPLAY: None` (so "Graphics" is not a power request); the ladder writes
   no `SLP_EN`.  Two separate levers remain:
   * **The WinPE policy reason** is the kernel's WinPE mode (`InitIsWinPEMode`,
     set from the BCD `winpe` element).  **Clearing it is a measured dead end
     for a WIM boot**: run 50403529153 (`656e5b6`) set `winpe off` and the
     guest bugchecked before user mode with **STOP 0xF8
     `RAMDISK_BOOT_INITIALIZATION_FAILED`** - the WinPE flag is required for
     the ramdisk boot (§3.6).  The BCD step was reverted.  The remaining path
     is a **flat (non-ramdisk) WinPE boot**: apply the WinPE image to a
     partition, boot it from there with `winpe off`, and make sure the
     user-mode shell runs `startnet.cmd` (the image's `Winlogon\Shell` is
     `cmd.exe /k start cmd.exe`; `Setup\CmdLine=winpeshl.exe` with
     `SystemSetupInProgress=1` may or may not be honoured outside WinPE mode).
     That is a new media layout (apply the WIM, a larger image, a disk
     osloader BCD entry) and was not attempted this round; the ladder now
     journals `pnputil /enum-devices /bus ROOT`, `Control\MiniNT` and the
     Winlogon `Shell` to size it.
   * **The "Graphics" reason** survives a bound, started virtio-gpu driver, so
     it is not "the virtio-gpu has no driver".  The boot display is the
     Microsoft Basic Display path on the Bochs VGA; `basicdisplay.inf` in this
     WinPE is `Class=System` and only root-enumerated (`ROOT\BASICDISPLAY`).
     Run 50409122606 (`52cb41c`) confirms MSBDD (`ROOT\BasicDisplay\0000`,
     `basicdisplay.inf`) **Started** alongside the started viogpudo device
     (§3.7).  **Run 50420990579 (`00538b9`) measured the runtime lever to
     be a dead end:** `pnputil /disable-device /deviceid "ROOT\BASICDISPLAY"
     /force` answers "System reboot is needed to complete configuration
     operations!" - the device stays `Status: Started`, `powercfg /a` is
     unchanged (WinPE + Graphics), the sleep attempt writes no `SLP_EN`, and
     `pnputil /enable-device` then says "Device is already enabled".  WinPE's
     PnP will not stop the boot display without a reboot.  The "Graphics"
     **Run 50431021911 (`dc9449b`) measured the handoff and settled the
     question: the "Graphics" reason is cleared.**  With patch 0018 as a
     virtio-vga (class 0x030000 + Bochs VBE DISPI at BAR2 + 16 MiB linear
     framebuffer at BAR0, no pcivga), OVMF's QemuVideoDxe binds it, viogpudo
     binds it as the VGA-class primary display and takes the POST display
     over: `powercfg /a` lists S3 with **only** "Windows Preinstallation
     Environment does not support this standby state" (no "Graphics"; S1/S2
     too; §3.8).  `ROOT\BasicDisplay\0000` still reports `Status:
     Started`; it is not a blocking display path.  The sleep
     attempt still writes no `SLP_EN`, so the **remaining S3 blocker is the
     WinPE power policy under the WIM boot**: `InitIsWinPEMode` from the BCD
     `winpe` element, and `winpe off` bugchecks the ramdisk boot (50403529153).
     The lever left for S3 in WinPE is therefore the WinPE mode itself - a
     flat (non-ramdisk) WinPE boot with `winpe off` (apply the WIM to a
     partition, boot it with `winpe off`, make `startnet.cmd` run via
     `Setup\CmdLine` / `Winlogon\Shell`); the ladder already journals the
     probes (`pnputil /enum-devices /bus ROOT`, `Control\MiniNT`, the Winlogon
     `Shell`) needed to size that.  The virtio-gpu emulation defects that the
     same run exposed (queue size, backing, transfer, capture) are fixed in
     the same commit (item 7).
     **Conclusion at this point: the "Graphics" display-stack blocker is
     removed by the virtio-vga handoff (measured); S3 in WinPE is blocked by
     the WinPE power policy alone, whose lever is a non-ramdisk WinPE boot
     with `winpe off`.**

4. **The event log is not a source of evidence in this WinPE.**  The Event Log
   service is running, but the image ships `winevt\Logs` empty and no channel
   files; `wevtutil qe System/Application` returns "The system cannot find the
   file specified." and Kernel-Boot "The specified channel could not be found."
   The user-mode PnP install log (`X:\Windows\INF\setupapi.dev.log`) is the
   place to look for future PnP failures; it is not captured yet.
5. **The AMD-V WinPE cell is green** (§5), and both cells pass stages 1-5 plus
   stage 5b.
6. **The 2026-12-15 dead end in [WINPE_VGPU_S3_DEADEND.md](WINPE_VGPU_S3_DEADEND.md)
   is overturned**: the media injects the tools (`powercfg`, `pnputil`,
   `rundll32`) into `boot.wim` and the device-gated ladder runs.

7. **The virtio-gpu emulation defects exposed by the black console frame (run
   50431021911) are fixed in this commit.**  (a) `queue_size` returned 0 to
   the driver's first read, so `vio_modern_query_vq_alloc` failed with
   `STATUS_NOT_FOUND`, `VioGpuAdapterInit` bailed out before `DRIVER_OK` and
   the device never saw a resource, scanout or transfer (the Bochs log had no
   `queue N enabled` / `DRIVER_OK` in any run); (b) `RESOURCE_ATTACH_BACKING`
   was capped at 16 entries while viogpudo attaches the framebuffer as 4096
   pages, and chains were capped at 8 descriptors / 4 KiB; (c)
   `TRANSFER_TO_HOST_2D` read guest physical `offset` rather than the
   attached pages and double-counted the rect origin on partial presents;
   (d) `device_feature` put `VIRTIO_F_VERSION_1` in word 0 (select was
   ignored); (e) the capture preferred the scanout resource even though
   `UsePhysicalMemory=0` in the INF means viogpudo renders into its own
   memory and only presents through the scanout, so the VBE fallback was
   black.  Fixed in patch 0018 (QueueSize maximum 128, select-aware feature
   word, 64 descriptors / 128 KiB / 4096 attach entries, `backing_read()`
   transfer with QEMU's offset semantics, `BX_VIRTIO_GPU_RGB` = VBE LFB +
   `BX_VIRTIO_GPU_SCANOUT_RGB` = scanout resource), the workflow (journal-
   driven snapshots because COM2 does not carry the guest cmd echoes, frame
   selection by non-black pixel fraction) and the assertion (stage 5b
   requires `queue 0/1 enabled` and `DRIVER_OK`).
   (f) the PCI **status** register never set the Capabilities List bit, so
   viogpudo's modern virtio layer found no vendor capabilities, fell back to
   the legacy path (BAR0 = the framebuffer) and never touched a modern queue
   (run 50435039825: stage 5b FAIL with no `queue N enabled`/`DRIVER_OK`,
   while the device bound and the VGA handoff ran); fixed with
   `pci_conf[0x06] = 0x10` (§3.9).
   (g) the config-vector probe: viogpudo's `vdev_get_msix_vector(-1)` returns
   vector 0 (not NO_VECTOR), so `virtio_find_queues()` writes `msix_config=0`
   and reads it back; the device's `0xffff` read-back meant
   `STATUS_DEVICE_BUSY` and `VioGpuAdapterInit` failed right after the reset
   (run 50437537090: `status=0` then `FAILED`, no `queue N enabled`).  The
   device now stores the config vector; `full_reset()` rebuilds the device
   config (`num_scanouts` had been zeroed by the reset).  Init logging (status
   writes, common/device-config reads and writes) was added; §3.10.
   (h) the init now completes: `msix_config` stored, `build_config()` on
   reset - and the virtio-gpu works: both queues, `DRIVER_OK`, the VGA
   handoff, a scanout resource painted with the desktop/console
   (`console_vtx2_late.png`).  The guest then **stalls after the PnP
   workaround** (journal stops at `Scan complete.`; boot step burns
   `ebs+1500s`); the device command/used-push/ISR trace added in this commit
   is the next measurement (§3.11).
   (k) after the ring-offset fix the flood persisted identically (run
   50452014013: 1,047 MB, 5,477,712 used pushes at one timestamp, heads
   2310/31992 then 0): the device is reading avail-ring bytes that are not
   the driver's ring, and the loop is device-side.  The ring/q state dump
   and the bounded drain added in this commit are the next measurement
   (§3.14).
   (l) the ring dump showed all three queue addresses collapsed to
   0xbfee0000: the `_LO + 2` byte-case masks cleared bytes 0-2 instead of
   only byte 2, dropping the low 16 bits of every queue address; the
   device read an unrelated guest page as the ring, its used-ring writes
   made that page's "avail->idx" change, and the loop plus the
   never-processed commands followed.  Fixed: the masks are
   `0xffffffff00ffffffULL` (§3.15).
   (m) the mask fix made the command path work (GET_DISPLAY_INFO read,
   answered, ISR read; ring dump correct) and the VT-x cell green; only
   that one command ever arrives: the DOD's `CommitVidPn` never reaches
   `CreateFrameBufferObj` (MSBDD stays the active display).  The display
   info response was 20-byte entries / 324 bytes instead of 24-byte /
   408; fixed.  `SET_SCANOUT` now raises the display event; the legacy
   window and VBE access logs were added for the AMD-V no-touch case
   (§3.16).
   (j) `ring_pop` read `desc.flags`/`desc.next` at +10/+12 instead of
   +12/+14: command chains stopped at the head descriptor, responses were
   never written, `ATTACH_BACKING`'s data descriptors were ignored (the
   scanout never had an image) and the driver's response commands retried
   in a loop, producing the 5.4M used pushes / 1 GB log / stall of run
   50446117702.  Fixed; the `console_vtx2_late.png` of e320212 was the LFB
   `late` candidate, not the scanout (§3.13).
   (i) the alt-frame copy: when the `late` candidate (`console_*_late.rgb`)
   is chosen as the alt frame, `Copy-Item` copied it onto itself and failed
   the AMD-V boot step (run 50443489227); fixed by skipping the copy when the
   source is the destination.  The AMD-V cell's ladder itself completed
   (the VT-x cell passed); §3.12.

8. **Direction for S3 in WinPE (user decision, 2026-12-19): a flat
   (non-ramdisk) WinPE boot with `winpe off`.**  The Windows kernel and its
   drivers must stay genuine: no `InitIsWinPEMode` patch, no kernel hook, no
   KD flag flip (the flag is the loader's real boot configuration).  Once the
   kernel hands over to user land, the session is free to adapt
   (winpeshl/startnet/cmd, registry tweaks if the setup state blocks S3).  A
   flat boot runs the same WinPE image from a disk with `winpe off`, which is
   the normal-Windows boot path; `winpe off` on the WIM/ramdisk boot is the
   measured STOP 0xF8 dead end (§3.6).  The WinPE image already carries
   the real session binaries - a local 10.0.26100.1 `boot.wim` has
   `winlogon.exe`, `winpeshl.exe`, `userinit.exe`, `lsass.exe` (minwin),
   `smss.exe` (minwin), `wininit.exe`, `cmd.exe`, `wpeinit`/`wpeutil` and the
   SYSTEM/SOFTWARE/SAM/SECURITY hives; only `explorer.exe` is absent - so the
   userland can run the image's own session (`Setup\CmdLine=winpeshl.exe`,
   `SystemSetupInProgress=1`) or the `Winlogon\Shell` cmd; nothing fake is
   needed.  (The same image's `ntoskrnl.exe` confirms `InitIsWinPEMode` is not
   an exported symbol: 3,384 exports, none matches.)  **Measured (2026-12-20):**
   the flat WinPE guest writes the legacy `FirmwareWakingVector = 0x1000` and
   `X_FirmwareWakingVector = 0`, and the shared publish sets FACS+0x0C to our
   stub and zeroes X_FWV (`36bd96b`), so the WinPE firmware (private wake-chain
   PCD off) takes the 16-bit `AsmTransferControl` transfer; the OS's own wake
   code then runs and the full S3 cycle completes on both back-ends (§3.20,
   §3.21).

9. **Open: the guest stalls after the display handoff (run 50439536429).**
   With the virtio-gpu working, the ladder stops right after
   `pnputil /scan-devices` installs/starts viogpudo and the desktop moves to
   the scanout (`console_vtx2_late.png` is painted, so the first presents
   worked).  The journal has no `after` section, no `powercfg /a`, no
   `VGPU-BEFORE-SLEEP`/`LADDER-DONE`; the boot step ends at `ebs+1500s`.
   The device-side command/used-push/ISR log (this commit) is the next
   measurement; candidates: the driver's 256-slot `VioGpuBuf` pool / used-ring
   response handling, the cursor path, or an OS-side WinPE display-handoff
   stall.  It determines whether the flat-boot S3 experiment can run next.

10. **Open: the scanout/DOD bring-up is racy (runs 50439536429 vs
    50443489227).**  With the same device code: e320212 created the scanout
    and painted the desktop/console, then the guest stalled right after the
    PnP workaround; a7baabf created no scanout (no ctrl commands) and the
    ladder completed (the VT-x cell passed).  The handoff stopped MSBDD in
    both runs; only e320212's DOD created a framebuffer.  The device command/
    used-push/ISR trace (and the follow-up fix) is needed for a reliably
    green cell and for the flat-boot S3 experiment.

10. **Root cause of the stall and the missing scanout (run 50446117702):**
    `ring_pop` read the vring descriptor flags/next 2 bytes early (+10/+12
    instead of +12/+14).  Command chains stopped at the head descriptor:
    responses were never written, the AttachBacking data descriptors were
    ignored, the scanout capture never existed, and the driver's response
    commands retried in a tight loop (5,478,166 used pushes at one emulated
    timestamp, ~1 GB log, guest stalled).  Fixed in this commit (§3.13);
    the next run must show the real resource/scanout path and a clean dual-cell
    green.

10. **Open: what the device reads at the avail ring (run 50452014013).**
    The flood is a device-side loop at one emulated timestamp; the heads
    (2310/31992, then 0) are not the driver's command (head 0, desc[0] 24
    bytes), and the used-ring writes cannot reach avail->idx with the
    registered addresses.  The next run's dump (q0/q1 state, raw avail/desc/
    used bytes, first 24 pops) has to show whether the in-device addresses
    differ from the register log, whether avail/used overlap, or what the
    ring memory holds.  The drain is capped at 16 and malformed heads are
    skipped so the run completes.

11. **Resolved as a CI read-back defect: on AMD-V the driver never ran
    because the host stopped the guest (§3.18).**  The "driver never touches
    the virtio-gpu registers" of run 50456890810 (and every run since) was
    the AMD-V guest being killed two seconds after the S3 ladder started:
    the raw 64 KiB journal read-back returned the VT-x cell's stale journal
    after the AMD-V anchor and the stale `-VTX2-... VGPU-LADDER-DONE` stopped
    the host at `+829 s` (`early snapshot +827 s`), before the PnP workaround
    and before `viogpudo.sys` existed.  The "bound, Started, `oem0.inf`,
    `viogpudo.sys PRESENT`" evidence was that same stale VT-X journal.  The
    older genuine AMD-V runs (50409122606, 50420990579, 50394889870) show the
    PnP workaround and `oem0.inf` Started on AMD-V, so binding is not
    CPU-vendor specific; the virtio-vga-era AMD-V cell was never allowed to
    reach the driver.  Fix: a pristine `winpe-amd.img` for the AMD-V cell,
    this cell's expanded marker on every stop-condition/journal match, and an
    own-cell `VGPU-POWERCFG-DONE` gate in stage 5b.  The next run must show
    the AMD-V rescan and the driver's `virtio-gpu:` accesses; if it does not,
    the remaining question is a real AMD-V Dxgk/hypervisor one (kernel debug
    or a config-write/first-BAR-access trace), not the virtio-gpu registers.

12. **Resolved (2026-12-20): the flat (non-ramdisk) `winpe off` WinPE S3 cycle
    is green on both back-ends and its asserts are required in `winpe.yml`.**
    VT-x: `23d23d4` (§3.20).  AMD-V: `d24a76c` (wake-VMCB selector) + the
    required-assert commit (§3.21).  `powercfg /a` offers Standby (S3) with no
    WinPE line; `SetSuspendState` writes `SLP_EN`+`SLP_TYP=1`; the hypervisor
    re-arms on resume and the guest finishes the ladder on both back-ends.
    Still emulator-only: silicon, a full Windows installation.


### Old §7 file notes and captured runs

The old §7 file list, including the captured-run provenance:

### 7. Files

* `hw/bochs/patches/0018-virtio-gpu-2d-device.patch` - the virtio-gpu device
  as a **virtio-vga** (1AF4:1050 class 0x030000; BAR0 16 MiB linear
  framebuffer, BAR1 virtio MMIO, BAR2 Bochs VBE DISPI; `BX_VIRTIO_GPU_RGB`
  = VBE LFB, `BX_VIRTIO_GPU_SCANOUT_RGB` = scanout resource; §1.4,§3.8) and
  its subsystem-ID words (§1.1), with the queue-size / backing /
  transfer fixes (§3.8, §6 item 7).
* `hw/bochs/patches/SHA256SUMS` - the 0018 hash (`15E46E94...`).
* `.github/workflows/winpe.yml` - the two WinPE S3 cells (VT-x and AMD-V): the
  virtio-gpu env gate, the PnP-regression workaround (remove + rescan + poll +
  `drvload` fallback), the powercfg/pnputil/wevtutil ladder with the ROOT-bus /
  MiniNT / Winlogon-Shell probes, the **virtio-vga display-stack experiment**
  (no pcivga; `BX_VIRTIO_GPU_RGB` + `BX_VIRTIO_GPU_SCANOUT_RGB` captures;
  journal-driven `VGPU-CONSOLE-SNAPSHOT` early frame inside its 15 s wait and
  journaled `VGPU-MSDD-SNAPSHOT` late frame; `ROOT\BASICDISPLAY` before/after
  the PnP workaround; the MSBDD disable/re-enable probe; frame selection by
  non-black pixel fraction; `console_*_late.png` as the other source), the
  per-cell journal read-back, `-S3Journal` + `-RequireS3` (the BCD `winpe` off
  step was tried in `656e5b6` and reverted; it bugchecks the ramdisk boot,
  §3.6).
* `hw/svm/SvmS3.c` - `SvmS3BuildWakeVmcb` wakes the guest at its stashed
  vector with `CS.selector = vector >> 4` (plus base/IP), matching the AP SIPI
  and reset shape; the zero selector was the flat AMD-V triple fault
  (`d24a76c`, §3.21).
* `hw/svm/SvmHost.c` - `SvmHostInstallNmiGate` rebuilt from the **live IDTR**
  (not the RAM `mSvmHostNmiReady` flag), admitting the wake stub's
  base-0/limit-0xFFFF sentinel; the missing rebuild was the post-resume host
  reset in the AP NMI doorbell (`10b8e22`, §3.21).
* `hw/s3/S3Resume.c` - `S3WakeChainPublishEx` rebuilds the wake page in place at
  every S3 entry (`S3WakeBuildPage(..., Fresh=FALSE)`: stub code/far pointers,
  GDT, GDTR, IDTR, stack field, PML4) without zeroing it: the OS overwrote the
  GDT copy between cycles (`4c69d9f`) and the BSP root stack IS the page's
  stack area after a wake-chain resume (`63c2199`); `S3WakeChainEntry` restores
  the FACS to the guest's vectors; the PI re-arm / AP park fixes are in
  `docs/S3_VTX_AP_RESUME.md` §8 (§3.22).
* `.github/workflows/winpe.yml` - the three-cycle ladder
  (`VGPU-BEFORE-SLEEP cycle=N` / `VGPU-AFTER-SLEEP rc=<rc> cycle=N`), the
  clean one-pass read-back snapshot (`VGPU-FINAL-START` + journal + cycle-3
  AFTER-SLEEP + `VGPU-LADDER-DONE` written to every volume before any stop
  echo), `Find-DiskJournal` anchoring on `VGPU-FINAL-START` first, and the
  60 s grace on the COM2 cycle-3 AFTER-SLEEP fallback (§3.22).
* `.github/scripts/assert-winpe.ps1` - stage 5 (the nine journal markers:
  `VGPU-LADDER-START`, `BEFORE-SLEEP` / `AFTER-SLEEP rc=0` for cycles 1, 2, 3,
  `VGPU-LADDER-DONE`, `=== powercfg /a ===`) and
  stage 5b (viogpudo bound: `SUBSYS_11001AF4`, `viogpudo.sys PRESENT`,
  `VioGpuDod` service key, Display-class binding, `Status: Started`, no Problem
  Code, and the virtio stack up: `virtio-gpu: queue 0 enabled`,
  `queue 1 enabled`, `virtio-gpu: DRIVER_OK` in the Bochs log).  The flat
  AMD-V assert passes `-SvmMode` so stage 1/3 use the SVM evidence (gate
  SELECTED=SVM, identity map, EBS handoff, MADT pin, first #VMEXIT), not the
  VT-x KAT/VMX lines.
* The flat WinPE S3 cells in `winpe.yml` - `REQUIRED` since 2026-12-20 (flat
  VT-x and flat AMD-V, no `continue-on-error`); their journal read-back is the
  FAT32 ESP mounted at `S:` (§3.20).
* Captured run 50579646840 (`36bd96b`, flat AMD-V counterfactual #1):
  `tmp\winpe-artifacts\wp-36bd96b\run\` - `com1_flatamd.out`,
  `com2_flatamd.out` (GDTR 0x0/0x0, `#VMEXIT 0x7F` at `rip=0x675`),
  `assertion_flatamd.txt`, `vgpu-s3-journal_flatamd.txt`,
  `console_flatamd.png`.
* Captured run 50632822206 (`43c46a1`, flat AMD-V counterfactual #2: guest
  resumed, host reset in the AP doorbell): `tmp\winpe-artifacts\wp-43c46a1\`
  - `run\com2_flatamd.out` (VMRUN 0100:0000, PM1 `0xB004<-0x1`, `[AP-RUN]`,
  then a second driver entry `early self-copy`), `run\com1_flatamd.out`
  (`AMG4PEC3LK` -> `SecCoreStartupWithStack`), `run\bochs_flatamd.log`
  (`3rd (13) exception ... resetting`, `0xbead329c>> ret` = `AsmSvmStgi`),
  `run\assertion_flatamd.txt` (stage 4/5b PASS, stage 5 FAIL, `ladder_done=no
  after_sleep=absent`), `run\vgpu-s3-journal_flatamd.txt`,
  `fw\Sse42HvDxe_winpe.efi` (the exact WinPE driver PE, extracted from the
  `ovmf-winpe` FD's LZMA FVMAIN: RVA 0x1299 `stgi`, 0x129C `ret`),
  `fw\build_ovmf_winpe.log`.
* Captured run 50643103693 (`10b8e22`, flat AMD-V pass):
  `tmp\winpe-artifacts\wp-10b8e22\run\` - `assertion_flat.txt` and
  `assertion_flatamd.txt` both `WINPE ASSERTION: PASS`;
  `vgpu-s3-journal_flatamd.txt` with the five markers (the single-cycle
  ladder);
  `com2_flatamd.out` / `com1_flatamd.out` / `bochs_flatamd.log`.
* Captured runs of the three-cycle work: `4c69d9f` / winpe 50698750001
  (`tmp\winpe-artifacts\wp-4c69d9f\run\`): flat VT-x journal missing
  `VGPU-BEFORE-SLEEP cycle=3` (a `VGPU-S3-BEFORE` cluster in the raw window),
  ramdisk VT-x journal with `AFTER-SLEEP rc=0 cycle` split by
  `VGPU-S3-BEFORE cycle=3`, flat AMD-V journal with only `VGPU-LADDER-START`
  and `bochs_flatamd.log` with `gate type 0 unsupported in long mode` /
  `3rd (13) exception` at cycle 2 (`gdt2=0xBEB1A0B7` in the publish log);
  `63c2199` / rig 50709004073 (`tmp\winpe-artifacts\rig-63c2199-amds3\`): Linux
  AMD-V `3rd (13) exception` at 81 s with `RSP=0x9D8D0` (the zeroed wake-page
  stack), flat VT-x/ramdisk cells green; `fd88f7d` / winpe **50714417951**
  (`tmp\winpe-artifacts\wp-63c2199\run\` - the watcher's tag was not updated):
  all four `assertion_*.txt` PASS with the nine markers, journals starting
  `VGPU-FINAL-START`, flat AMD-V `gdt2=0xCF93000000FFFF` 3x and three
  `S3-SVM: VMRUN`/`S3 WAKE: stage 3`, flat VT-x 3x `S3 IO: OUT 0xB004 <-
  0x2401` / `S3 ENTRY: parking` / `S3 RESUME: boot-script` / `S3 WAKE: 16-bit`
  far jump + VM86 entry.
* Captured run **50420990579** (`00538b9`, green, MSBDD disable experiment):
  `tmp\winpe-artifacts\wp-00538b9\winpe-output\run\` - `pnputil
  /disable-device` says a reboot is needed, MSBDD stays Started, `powercfg /a`
  unchanged.
* Captured run **50508833570** (`807aa67`, VT-x green; AMD-V stage 5b red -
  the AMD-V journal read-back is the VT-x journal, §3.18):
  `tmp\winpe-artifacts\wp-807aa67\winpe-output\run\` - `vgpu-s3-journal_amd2.txt`
  (one AMD2 line, then the stale VTX2 journal), `vgpu-s3-journal_vtx2.txt`,
  `assertion_vtx2.txt`, `assertion_amd2.txt`, `bochs_amd2.log` (ends at
  140.1 s emulated, no rescan), and `wp-807aa67-joblog.txt` (`+827 s` early
  snapshot, `stop=ladder-done-disk` at `+829 s`).
* Captured run **50460062730** (`8dd24a9`, command path works; VT-x green; handoff not run):
  `tmp\winpe-artifacts\wp-8dd24a9\winpe-output\run\` - the ring dump, `ctrl cmd`,
  `ISR read`, both assertions, the journal (MSBDD still Started).
* Captured run **50456890810** (`0a32b37`, VT-x green-hollow, AMD-V stage 5b):
  `tmp\winpe-artifacts\wp-0a32b37\winpe-output\run\` - the ring dump (the
  addresses collapsed to 0xbfee0000), `assertion_vtx2.txt`, `assertion_amd2.txt`,
  the AMD-V log with no virtio-gpu access.
* Captured run **50452014013** (`2f8476f`, flood persists):
  `tmp\winpe-artifacts\wp-2f8476f\part\run\bochs_vtx2.log` (15 MB zip prefix).
* Captured run **50446117702** (`bed0483`, stalled; 1 GB log):
  `tmp\winpe-artifacts\wp-bed0483\part\run\bochs_vtx2.log` (a 15 MB zip prefix)
  - the used-push flood (§3.13).
* Captured run **50443489227** (`a7baabf`, VT-x green, AMD-V boot step failed on the
  alt copy): `tmp\winpe-artifacts\wp-a7baabf\winpe-output\run\` - the VT-x
  assertion PASS, the command trace (no ctrl commands), the 60 MB AMD-V Bochs log.
* Captured run **50439536429** (`e320212`, red on stage 5):
  `tmp\winpe-artifacts\wp-e320212\winpe-output\run\` - the virtio-gpu init
  trace, `console_vtx2_pre.png` (LFB) and `console_vtx2_late.png` (the
  scanout: desktop + console), the truncated journal (§3.11).
* Captured run **50437537090** (`2960fe9`, red on stage 5b):
  `tmp\winpe-artifacts\wp-2960fe9\winpe-output\run\` - `status=0` reset then
  `FAILED` (no queue), the config-vector/num_scanouts defects (§3.10).
* Captured run **50435039825** (`31fb78d`, red on stage 5b, virtio-vga):
  `tmp\winpe-artifacts\wp-31fb78d\winpe-output\run\` - stage 4 screen PASS
  from `console_vtx2_pre.rgb` (58%), no `queue N enabled`/`DRIVER_OK`, the
  PCI status Capabilities List root cause (§3.9).
* Captured run **50431021911** (`dc9449b`, red on stage 4, virtio-vga):
  `tmp\winpe-artifacts\wp-dc9449b\winpe-output\run\` - `powercfg /a`
  S3 without "Graphics"; `ROOT\BasicDisplay` Started; the black
  `console_vtx2.png`; the Bochs log without `queue N enabled` /
  `DRIVER_OK` (§3.8).
* Captured run **50409122606** (`52cb41c`, green, display-stack probes):
  `tmp\winpe-artifacts\wp-52cb41c\winpe-output\run\` (`vgpu-s3-journal_vtx2.txt`,
  `assertion_vtx2.txt` - stage 5b PASS, `console_vtx2.png`).
* Captured run **50403529153** (`656e5b6`, BCD `winpe` off, red):
  `tmp\winpe-artifacts\wp-656e5b6\winpe-output\run\` (`assertion_vtx2.txt`,
  `console_vtx2.png` - the STOP 0xF8 screen, `com1_vtx2.out`, `com2_vtx2.out`,
  `bochs_vtx2.log`).
* Captured run **50394889870** (`958365b`):
  `tmp\winpe-artifacts\wp-958365b\winpe-output\run\`
  (`vgpu-s3-journal_vtx2.txt`, `vgpu-s3-journal_amd2.txt`, `com1_vtx2.out`,
  `com2_vtx2.out`, `console_vtx2.png`, `assertion_vtx2.txt`,
  `assertion_amd2.txt`, `vgpu-driver-list.txt`, `bochsrc_vtx2.txt`).
* Captured run **50384596883** (`71a60e0`):
  `tmp\winpe-artifacts\wp-71a60e0\winpe-output\run\`.
* Captured run 49842423562: `tmp\winpe-artifacts\49842423562\extracted\run\`.
* Design/verdict history: [WINPE_S3.md](WINPE_S3.md) (the guest refuses S3 and
  its FACS-vector analysis), [WINPE_VGPU_S3_DEADEND.md](WINPE_VGPU_S3_DEADEND.md)
  (the 2026-12-15 verdict, overturned), [SVM_IDENTITY_MAP_PDPT.md](SVM_IDENTITY_MAP_PDPT.md) (the AMD-V
  cell's defects), `CI.md` "The four-cell S3 matrix (2026-12-16)".

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-21 | c88ea48 | docs: three suspend/resume cycles in every S3 test - all four cells green on fd88f7d |
| 2026-12-20 | 91440b3 | docs: flat WinPE AMD-V S3 passes on 10b8e22 - wake selector + host NMI gate on resume |
| 2026-12-20 | 43c46a1 | winpe: require the flat S3 cells; assert the flat AMD-V cell in SVM mode |
| 2026-12-19 | a763bb0 | winpe: flat WinPE S3 cycle PASSES (VT-x); add the flat AMD-V cell |
| 2026-12-19 | 39eb04e | winpe: flat journal read-back via the mounted FAT32 ESP (S:), X: in the volume loops, NPROC marker scan |
| 2026-12-19 | 900b65f | winpe: four-cell matrix green; AMD-V virtio-vga passes; flat boot reaches the ladder; flat journal read-back still open |
| 2026-12-19 | c544186 | winpe: flat journal on the system volume (X:); record SystemStartOptions/SystemSetupInProgress |
| 2026-12-19 | cd53c86 | winpe: flat MiniNT run results; fix the flat assert marker [int64] and the S3Journal wiring |
| 2026-12-19 | 9bdd775 | winpe: flat winpe off BSOD is SCM dying on the WUDF probe; restore the runtime Control\MiniNT marker offline |
| 2026-12-19 | d784673 | winpe: the AMD-V cell was killed by a stale VT-X journal; pristine winpe-amd.img, this-cell-only markers, flat journal isolation |
| 2026-12-19 | f03b5f1 | winpe: flat run results (the flat kernel BSODs CRITICAL_PROCESS_DIED); assert [int64] |
| 2026-12-19 | 1a0aa17 | winpe: flat (non-ramdisk) WinPE with winpe off - the S3 route as a CI experiment |
| 2026-12-19 | 3bef126 | winpe: the command path works (GET_DISPLAY_INFO answered, ISR read); fix its response layout; add legacy-window/VBE logs |
| 2026-12-19 | 8dd24a9 | winpe: fix the queue-address byte masks - the root cause of the used-push loop, the 1 GB log and the missing commands |
| 2026-12-19 | 0a32b37 | winpe: dump the avail/desc/used ring state and the first pops; bound the ctrl drain |
| 2026-12-19 | 2f8476f | winpe: fix the vring_desc flags/next offsets - the root cause of the stall, the flood and the missing scanout |
| 2026-12-19 | bed0483 | winpe: the VT-x cell is green; skip the alt-frame self-copy that failed the AMD-V step |
| 2026-12-19 | a7baabf | winpe: the virtio-gpu works (queues, DRIVER_OK, handoff, scanout); log the command/ISR path to find the stall after the display handoff |
| 2026-12-19 | e320212 | winpe: store the virtio config vector and rebuild the device config on reset so viogpudo's init proceeds |
| 2026-12-19 | 2960fe9 | winpe: set the PCI Capabilities List status bit so viogpudo's modern virtio layer finds the device |
| 2026-12-19 | 31fb78d | winpe: fix the virtio-gpu emulation (queue size, backing, transfer, capture) and make the virtio-vga display evidence journal-driven |
| 2026-12-18 | dc9449b | winpe: make the patch-0018 device a virtio-vga so viogpudo (VGA class) can take the boot display over from MSBDD |
| 2026-12-18 | 00538b9 | winpe: disable the Microsoft Basic Display driver for the S3 attempt (is MSBDD the "Graphics" blocker?) |
| 2026-12-18 | eeb8dca | docs: record run 50409122606 (stage 5b green, MSBDD/MiniNT/Winlogon probes) and the rundll32 rc caveat |
| 2026-12-18 | 52cb41c | winpe: revert the BCD winpe-off step (STOP 0xF8 on the ramdisk boot); journal the display stack and WinPE markers |
| 2026-12-18 | 656e5b6 | winpe: bind viogpudo with the PnP workaround; clear the BCD winpe flag for the S3 policy experiment |
| 2026-12-18 | 9577636 | winpe: apply the WinPE PnP reboot-required workaround so viogpudo can bind; require the binding in stage 5b |
| 2026-12-16 | 06430c3 | docs: record the first gated WinPE S3 / AMD-V run (49913034330): 3 green / 1 red |
| 2026-12-16 | dc623d3 | svm: map the PDPT entry for the block's 1-GiB window; gate SHUTDOWN on its exit code; promote WinPE S3 / AMD-V to a required CI cell |
| 2026-12-15 | 6b122df | virtio-gpu S3 arm: patch 0018 subsystem ID + experimental WinPE cell |
