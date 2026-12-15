# WinPE, S3 and the virtio-gpu "Graphics" blocker (experimental arm, 2026-12-15)

**Question:** does a D3-capable virtio-gpu display clear the *"An internal system
component has disabled this standby state. Graphics"* blocker that WinPE 10.0.26100.1
reports (measured in [WINPE_S3.md](WINPE_S3.md))?

**Result in one line (pending the run):** the arm is built; this document records the
fixture and the verdict classification as soon as the guest's own output is in.

## 0. Verdict (filled after the run)

| field | value |
|---|---|
| verdict class | *(a) S3 WORKS / (b) BLOCKER CLEARED, NEW BLOCKER / (c) NO CHANGE / (d) OTHER* |
| `powercfg /a` S3 line | *(the guest's exact output)* |
| viogpudo bound? | *(yes/no + the evidence line)* |
| subsystem ID the device presented | *(measured from the guest)* |
| did the machine sleep? | *(SLP_TYP trace / journal)* |
| resume | *(n/a unless it slept)* |
| CI run | *(URL + id)* |

The verdict is classified **from the guest's own output** — the journal the guest
writes to its disk and echoes to COM2 — never from the Bochs log alone.

## 1. The two things this arm changes, and the one it does not

### 1.1 The device (patch 0018) — the subsystem ID

`hw/bochs/patches/0018-virtio-gpu-2d-device.patch` now writes the PCI **subsystem**
identity after `init_pci_conf()`:

```
pci_conf[0x2C] = 0x00;   // subsystem ID 0x1100 (lo)
pci_conf[0x2D] = 0x11;   // subsystem ID 0x1100 (hi)
pci_conf[0x2E] = 0xF4;   // subsystem vendor 0x1AF4 (lo)
pci_conf[0x2F] = 0x1A;   // subsystem vendor 0x1AF4 (hi)
```

so the device presents `VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`.  Why this is
mandatory, not cosmetic:

* **Correction to the pre-flight premise.** The earlier plan assumed the vendor INF
  carries a generic `PCI\VEN_1AF4&DEV_1050` fallback it could match without a
  subsystem ID.  **It does not.**  All sixteen `viogpudo.inf` files in virtio-win
  0.1.266 carry exactly one hardware ID
  (`H:\viogpudo\w10\amd64\viogpudo.inf` line 37):
  `%VioGpuDod.DeviceDesc% = VioGpuDod_Inst, PCI\VEN_1AF4&DEV_1050&SUBSYS_11001AF4&REV_01`.
  Without the subsystem writes the device reads as `SUBSYS_00000000` and **nothing
  binds** — the driver would never install, so the S3 question could not even be
  asked.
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

The edit is device-side only.  **The INF is not touched** — editing it would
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

### 1.3 What this arm does NOT change

It does not change the firmware.  In particular `PcdSse42HvS3WakeChainPorts`
defaults **FALSE** and `prepare-winpe-firmware.ps1` does not set it, so on this
WinPE firmware a real SLP_EN sleep reaches Bochs as a **cold reset** (the
waking-vector ports 0x4FA–0x4FD are never published).  A firmware change is
forbidden by the task.  **A cold-reset line in the Bochs log is therefore EXPECTED
rig behaviour and is not a verdict failure** — the verdict comes from the guest's
own `powercfg /a` + the journal, not from whether Bochs reports a warm resume.

## 2. The ladder the guest runs (gated on the device)

`startnet.cmd` (in the shared boot.wim) gains a ladder that is **gated on the
virtio-gpu device being present** — only this arm's guest sees a `VEN_1AF4` PCI
device, so every other cell's guest takes the original marker → `wpeinit` →
`cmd.exe` path untouched.  The gate retries the `Enum\PCI` scan for ~45 s (in case
`wpeinit` has not finished enumerating PnP yet) and substring-matches `VEN_1AF4`
(no `/e` — the instance key is `VEN_1AF4&DEV_1050&…`, not exactly `VEN_1AF4`).

When the device is present the guest:

1. writes `… VGPU-DEVICE-FOUND` to COM2;
2. runs `powercfg /a`, `pnputil /enum-devices /class Display`,
   `pnputil /enum-devices /problem`, and checks for `viogpudo.sys`;
3. **copies the journal to every lettered volume BEFORE the sleep attempt** (if
   `SetSuspendState` hangs — a real possibility in an S3 test — the end-of-ladder
   copy never runs, so the powercfg evidence must already be on disk);
4. runs `rundll32 powrprof.dll,SetSuspendState 0,1,0` and records the rc;
5. writes `… VGPU-LADDER-DONE` to COM2.

The host reads the journal **back out of the disk image bytes** (the guest copies it
to every lettered volume; the host scans `winpe.img` for `=== powercfg /a ===`).
This is the guest's own output — the verdict source.

## 3. What the run is expected to show

* **If the blocker is graphics-specific and the device satisfies it:** `powercfg
  /a` should offer S3, and `SetSuspendState` should actually attempt the sleep.  On
  this firmware that surfaces as a cold reset in the Bochs log (EXPECTED, §1.3) and
  the journal shows the ladder reached `AFTER-SLEEP`.  Verdict class **(b)** or a
  new guest-side outcome.
* **If the blocker persists for another reason:** `powercfg /a` still names a
  component, the machine does not sleep, rc 0, no SLP_EN.  Verdict class **(c)**
  (no change) or **(d)** (describe the new component).
* **If viogpudo does not bind:** the journal's `pnputil /enum-devices` output names
  the failing command/feature.  The device-side subsystem ID is set (§1.1), so a
  bind failure now points at the MSI-X question: the device exposes **no MSI-X
  capability** while the INF sets `MSISupported=1`; Windows should fall back to
  INTx, but a post-bind failure would be recorded here.

## 4. Evidence discipline

* Verdict from the **guest's own output** (journal + COM2), not Bochs logs alone.
* A screenshot of the console frame is captured (`console_vgpu.png`).
* If viogpudo does not bind, the failing command/feature is reported verbatim.
* Nothing Microsoft-derived is committed; the ISO/WIM/image are deleted with the job.

## 5. Files

* `hw/bochs/patches/0018-virtio-gpu-2d-device.patch` — the subsystem-ID edit (§1.1).
* `hw/bochs/patches/SHA256SUMS` — the 0018 hash updated to the edited patch.
* `.github/workflows/winpe.yml` — the EXPERIMENTAL virtio-gpu S3 arm (ISO download,
  verbatim driver inject, gated ladder, `BX_VIRTIO_GPU=1` boot, journal extraction,
  classification).
* `logs/winpe-vgpu-*.txt` — the guest's journal and COM2 extract (added after the run).
* `screenshots/winpe-vgpu-console.png` — the console frame (added after the run).