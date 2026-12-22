# WinPE and S3: S3 works on the flat cell; the ramdisk guest refuses to sleep

**Current state: S3 works in WinPE on both back-ends.** The flat
(non-ramdisk, `winpe off` + offline `Control\MiniNT`) WinPE cells complete a
real `SetSuspendState` -> `SLP_EN` -> platform reset -> resume cycle on VT-x
and AMD-V, three suspend/resume cycles in every WinPE cell, and all four
required cells pass: the nine-marker ladder
(`VGPU-BEFORE-SLEEP` / `VGPU-AFTER-SLEEP rc=0` for cycle 1..3 +
`VGPU-LADDER-DONE`, read from the clean `VGPU-FINAL-START` snapshot), three
real resumes on the flat cells, and the flat AMD-V wake page rebuilt in place
at each S3 entry. [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.21, §3.22; `CI.md`
"The four-cell S3 matrix".

**The ramdisk (`winpe on`) cell still refuses, and that measurement stands:
WinPE 10.0.26100.1 will not suspend.** `SetSuspendState` returns success and
does not sleep, because the WinPE power policy does not offer S3 at all
(`powercfg /a`: *"Windows Preinstallation Environment does not support this
standby state"*). No `SLP_TYP=S3|SLP_EN` write ever reaches PM1a_CNT, so there
is nothing for the driver's S3 trap to catch. The refusal is the guest's, not
the driver's, and it is measured with the console in view rather than inferred
from a missing write.

**Scope of this document:** §1-§4 and §7 are the ramdisk-cell measurement that
established the guest-side refusal; §5 is the FACS vector question, answered by
the flat WinPE S3 cell; §6 is the arm's cost. The tool-injection and
viogpudo-binding work that sits between those two cells lives in
[WINPE_VGPU_S3.md](WINPE_VGPU_S3.md).

## 1. The fixture

* **Emulator:** Bochs 3.1.devel, the workspace's local MSVC build
  (`edkenv\Bochs\bochs\obj-release\bochs.exe`, the same binary the
  `tmp\winpe-bisect` runs used), `core2_penryn_t9600`, **2 vCPU**, 3072 MB,
  `ips=1000000000`, `display_library: nogui`, LFB capture read at the adapter's
  real BAR `0xC0000000`.
* **Firmware:** OVMF built from `origin/master` with
  `.github/scripts/prepare-winpe-firmware.ps1`, `OVMF-winpe.fd` sha256
  `73284787FB7D0FDC65AB014E616BDB08B972513CF9C3DDFF5D89D27A85257607`.
* **Guest media:** the pristine WinPE 10.0.26100.1 tree in `work\duet\winpe`
  with `Windows\System32\startnet.cmd` replaced.  The replacement was done
  **offline with `wimlib-imagex 1.14.5`** (boot index preserved, verified by
  extracting the file back out) because `dism /Mount-Image` needs elevation and
  this session is not elevated; that is the only step that differs from the
  CI's DISM mount.  The FAT32 MBR disk (513.8 MB, the CI's geometry
  1044/16/63) was assembled with the same `tools/mkfat32.py` the CI script uses.
* **Nothing Microsoft-derived is committed or kept:** the WIM copies and disk
  images lived under `tmp\` and `G:\` scratch and were deleted with the task.

## 2. The ladder startnet.cmd runs

`startnet.cmd` writes a stage marker to every volume with a drive letter before
and after each step, then prints the last one, then hands to `cmd.exe`:

| marker (in `S3-STAGE.TXT` on the disk) | meaning |
|---|---|
| `…-PRE`, and a `ver` line | the script started before `wpeinit` |
| `…-AFTER-WPEINIT NPROC=2` | `wpeinit` returned; Windows sees both vCPUs |
| `…-BEFORE-SLEEP1` | about to ask for S3 |
| `…-AFTER-SLEEP1 rc=0` | `rundll32 powrprof.dll,SetSuspendState 0,1,0` **returned** with rc 0 and the machine did not sleep |
| `…-DONE` | the ladder finished and printed the same string to the console |

The console capture
([windows-11-25h2-winpe-s3-console.png](screenshots/windows-11-25h2-winpe-s3-console.png))
shows the window titled **`X:\windows\system32\cmd.exe - startnet.cmd`** with
`WINPE-S3-SLEEP-31608-25836-DONE` on the screen, so the script and its markers
are the guest's own hand, not a host artefact.  Extract:
[logs/winpe-s3-2026-12-13-markers.txt](logs/winpe-s3-2026-12-13-markers.txt).

## 3. Why it does not sleep: the platform refuses, silently

`powercfg /a` inside the guest (same extract):

```
Standby (S3)
    Windows Preinstallation Environment does not support this standby state.
    An internal system component has disabled this standby state.
        Graphics
```

S1 and S2 are unavailable for the same two reasons, S0 Low Power Idle is not
offered by the firmware, and hibernate is unsupported.  **The status is
returned, not raised:** `SetSuspendState` succeeds (rc 0) and the platform is
never asked to suspend; the call is made and returns success.

The second attempt (`SetSuspendState 0,0,0`) was skipped by the script's own
`if not "%RC1%"=="0"` - there is nothing a different argument combination can
do when the state is not offered.  The guest's writes to PM1a_CNT that the
driver did see are **`SLP_TYP=0` with `SLP_EN` clear** (`class=0`, forwarded
with `guest PM1a_CNT I/O exit OK … resumed`), i.e. the OS's ordinary boot-time
accesses, not a sleep request.

## 4. What the run does prove about the driver with a real Windows guest

From [logs/winpe-s3-2026-12-13-com2.txt](logs/winpe-s3-2026-12-13-com2.txt)
(COM2, `[Sse42Hv]` lines only - the firmware console shares the port):

* the ACPI policy learned the guest's own tables - `_S3 found=1 … trusted=1,
  PM1a_CNT port=0xB004 … S3 SLP_TYP=1 S5 SLP_TYP=0`;
* the trap was moved onto the **real** port (`0x604 -> 0xB004`) and the
  classifier ran with `armed=1, slptyp=1/1`;
* at the Windows loader's `ExitBootServices` the policy **armed**, with `\_S3`
  kept: `ACPI S3 policy: ARMED - \_S3 KEPT (suspend to RAM works; the
  hypervisor re-arms during the S3 resume before control returns to the OS)`;
* the 2-vCPU preparation ran: `S3 park: 1 AP page(s), first=0x9E000, stub 398 B
  … park=WAIT_FOR_SIPI`, `S3 ARMED: dispatch hook at 0xBEB25F47 … 2 CPU(s)`;
* Windows brought CPU1 up through the driver's SIPI path
  (`CPU1: SIPI vec=0x01 -> launch`), and the guest's PM1a accesses were
  classified and forwarded.

So the **suspender half** of the cycle (SLP_EN trap, FACS stash/patch, AP park,
real `OUT`) is ready and armed for this guest, and the reason the cycle does not
happen is that the guest never issues the request.

## 5. The FACS vector question: answered by the flat WinPE S3 cell

The cycle's entry vector is decided by what the OS writes into the FACS before
`SLP_EN`, and the firmware chooses the branch from it: a non-zero
`X_FirmwareWakingVector` with `PE=1` is OVMF's `AsmDisablePaging64` branch
(32-bit entry, "Transfer to 32bit OS waking vector"); a zero `X_FWV` with a
16-bit `FirmwareWakingVector` is OVMF's `AsmTransferControl` branch, the
**16-bit ring-0 real-mode view**.

**Measured (flat WinPE S3):** the WinPE
guest wrote `FACS+0x0C = 0x1000` and `FACS+0x18 = 0` before `SLP_EN` - the
legacy 16-bit form, **not** the 64-bit one - and the passing cycle takes OVMF's
`AsmTransferControl` branch (`Transfer to 16bit OS waking vector - 9D000`).  The
shared publish sets FACS+0x0C to the stub and zeroes `X_FWV` so
that branch is chosen even though the WinPE firmware's rig-only port channel
(`PcdSse42HvS3WakeChainPorts`) is FALSE and the guest's stashed vector is
re-entered later by our stub.  On VT-x the transfer runs in the ring-0
real-mode view + VM86 wake guest; on AMD-V the stub is entered in native real
mode.  The full chain is in `docs/WINPE_VGPU_S3.md` §3.20/§3.21.

This firmware is on the PI path (`S3: PI dispatch hook registered at
0xBEB25F47`), and the WinPE vector was written only once the flat `winpe off`
boot cleared the kernel's WinPE sleep policy
([WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.17, §3.20).

## 6. What the ramdisk arm costs

* **A guest that actually requests S3 under a WIM boot does not exist.** The
  flat `winpe off` route is the answer (the flat `winpe off` boot does request
  S3 - `powercfg /a` offers Standby (S3) - and completes the cycle on both
  back-ends; its cells are required, `docs/WINPE_VGPU_S3.md` §3.20, §3.21).
  The candidates under a WIM boot were a full Windows installation (its `\_S3`
  is present and the power policy offers standby) or a WinPE image with the
  power-policy feature enabled - the latter is still WinPE and still ships
  Microsoft binaries, so it is an in-job-only experiment, not a gate.
* **Cost measured, not assumed:** at 2 vCPU / 1 GIPS on this host the console
  window appears at **1511 s**, `startnet.cmd` is running by 1532 s, and the
  2400 s budget expired with the guest idle at the prompt.  The CI's own OVMF
  cell (1 vCPU) reaches the console in 854 s.  Windows' loader
  `ExitBootServices` is at 1072 s here.  **This is not proposed as a gate arm:**
  it is ~25-40 minutes of emulation to learn one refusal, and it needs a
  Microsoft image in the job.
* **The driver's half is already a required gate.** `boot-ovmf-s3` (legacy FACS
  chain) and its PI variant are required and prove the trap, stash, AP
  park/re-park, reset, VMX rebuild and entry at the guest's own stashed vector
  with a synthetic 2-vCPU guest (`docs/S3_VTX_AP_RESUME.md`).  This run adds the
  fact that **the ramdisk guest will not ask**, which is a limitation of the
  guest, not a gap in the driver.

## 7. WinPE firmware build staging

`prepare-winpe-firmware.ps1` stages `hw/{vmx,emu,cpuid,s3,guest,platform,gfx,svm}`
like its siblings, and it refuses to build if any source named by the staged
INF is missing, listing the names - proved by deleting `Xsave.c` from a copy
("the staged WinPE package is missing 1 source file(s) named by Sse42HvDxe.inf:
Xsave.c").

## Files

* `logs/winpe-s3-2026-12-13-com2.txt` - the driver's S3-relevant COM2 lines.
* `logs/winpe-s3-2026-12-13-markers.txt` - `S3-STAGE.TXT` and
  `S3-POWERCFG.TXT` read back out of the run's disk image.
* `screenshots/windows-11-25h2-winpe-s3-console.png` - the console with the
  guest's `DONE` echo.

## History notes

### Provenance moved out of the body

* 2026-12-20: the FACS vector question was answered by the flat WinPE S3 cell;
  the measurement covered runs `50579646840` / `36bd96b` and later, where the
  shared publish zeroed `X_FWV` (`36bd96b`).  The 16-bit ring-0 real-mode view
  had been fixed recently.
* 2026-12-21: all four WinPE cells passed three suspend/resume cycles as run
  `50714417951` / `fd88f7d`.
* `origin/master` `3a757f0`: the WinPE firmware build was red on `master` at
  this commit, run `49058613010`: `Sse42HvDxe.inf(32): error 000E:
  File/directory not found in workspace ... DxeMain.c`.  The source-tree move
  had left `prepare-winpe-firmware.ps1` staging only the (empty) repository root
  and `hw/svm/`; the script was updated to fix it.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-21 | c88ea48 | docs: three suspend/resume cycles in every S3 test - all four cells green on fd88f7d |
| 2026-12-20 | 91440b3 | docs: flat WinPE AMD-V S3 passes on 10b8e22 - wake selector + host NMI gate on resume |
| 2026-12-20 | 43c46a1 | winpe: require the flat S3 cells; assert the flat AMD-V cell in SVM mode |
| 2026-12-19 | 72b478d | winpe: CI.md/WINPE_S3.md section 3.20 updates (flat S3 cycle PASS; flat AMD-V cell) |
| 2026-12-19 | 39eb04e | winpe: flat journal read-back via the mounted FAT32 ESP (S:), X: in the volume loops, NPROC marker scan |
| 2026-12-19 | 900b65f | winpe: four-cell matrix green; AMD-V virtio-vga passes; flat boot reaches the ladder; flat journal read-back still open |
| 2026-12-19 | c544186 | winpe: flat journal on the system volume (X:); record SystemStartOptions/SystemSetupInProgress |
| 2026-12-19 | cd53c86 | winpe: flat MiniNT run results; fix the flat assert marker [int64] and the S3Journal wiring |
| 2026-12-19 | 9bdd775 | winpe: flat winpe off BSOD is SCM dying on the WUDF probe; restore the runtime Control\MiniNT marker offline |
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
| 2026-12-18 | eeb8dca | docs: record run 50409122606 (stage 5b green, MSBDD/MiniNT/Winlogon probes) and the rundll32 rc caveat |
| 2026-12-18 | 52cb41c | winpe: revert the BCD winpe-off step (STOP 0xF8 on the ramdisk boot); journal the display stack and WinPE markers |
| 2026-12-18 | 656e5b6 | winpe: bind viogpudo with the PnP workaround; clear the BCD winpe flag for the S3 policy experiment |
| 2026-12-18 | 9577636 | winpe: apply the WinPE PnP reboot-required workaround so viogpudo can bind; require the binding in stage 5b |
| 2026-12-16 | dc623d3 | svm: map the PDPT entry for the block's 1-GiB window; gate SHUTDOWN on its exit code; promote WinPE S3 / AMD-V to a required CI cell |
| 2026-12-13 | 8b8f9b8 | docs(winpe): a real Windows guest refuses S3, and where the 44 minutes go |
