# WinPE and S3: the guest refuses to sleep (measured 2026-12-13)

**Result in one line: WinPE 10.0.26100.1 will not suspend.** `SetSuspendState`
returns success and does not sleep, because the WinPE power policy does not
offer S3 at all (`powercfg /a`: *"Windows Preinstallation Environment does not
support this standby state"*). No `SLP_TYP=S3|SLP_EN` write ever reaches
PM1a_CNT, so there is nothing for the driver's S3 trap to catch. The refusal is
the guest's, not the driver's, and it is now measured with the console in view
rather than inferred from a missing write.

This closes the question the earlier attempt could not answer ("did the script
run, did `SetSuspendState` refuse, or did the WIM edit not take effect?"): all
three were open; the answer is the second.

> **Current status (2026-12-20): S3 works in WinPE on both back-ends.**  The
> flat (non-ramdisk, `winpe off` + offline `Control\MiniNT`) WinPE cells
> complete a real `SetSuspendState` -> `SLP_EN` -> platform reset -> resume
> cycle on VT-x and AMD-V; see the 2026-12-20 update below and
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.21.  The 2026-12-13 measurement below
> still stands for the **ramdisk** (`winpe on`) boot, where the WinPE power
> policy refuses S3.
>
> **Update (2026-12-21, run 50714417951 / `fd88f7d`): three suspend/resume
> cycles in every WinPE cell.**  All four required cells pass with the
> nine-marker ladder (`VGPU-BEFORE-SLEEP` / `VGPU-AFTER-SLEEP rc=0` for cycle
> 1..3 + `VGPU-LADDER-DONE`, read from the clean `VGPU-FINAL-START` snapshot),
> three real resumes on the flat cells, and the flat AMD-V wake page rebuilt in
> place at each S3 entry.  [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.22; `CI.md`
> "The four-cell S3 matrix" 2026-12-21 update.
>
> **Update (2026-12-16): the later ladder / tool-injection work confirms this.**
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) ran the same WinPE guest with
> `powercfg`, `pnputil` and `rundll32` injected into the WIM and the
> device-gated virtio-gpu ladder, and the guest still refuses: `powercfg /a`
> reports Standby (S3) unavailable for "Windows Preinstallation Environment"
> and "Graphics", `SetSuspendState 0,1,0` returns rc=0 without sleeping
> (`VGPU-AFTER-SLEEP rc=0`), and the hypervisor sees only non-sleep PM1a
> writes (`OUT 0xB004 <- 0x0` and `<- 0x1`, `SLP_TYP=0`, `SLP_EN` clear) - no
> suspend and no reset.  The tool-absence findings of the earlier virtio-gpu
> attempt ([WINPE_VGPU_S3_DEADEND.md](WINPE_VGPU_S3_DEADEND.md)) are therefore
> superseded; the measured facts in §2-§4 below stand unchanged, and what the
> ladder adds is the guest's own journal plus the measured `viogpudo`
> non-binding (`SUBSYS_1AF41100` vs the INF's `SUBSYS_11001AF4`).

> **Update (2026-12-18): the viogpudo non-binding is fixed in two steps, and
> the S3 reasons are now separated.**  `SUBSYS_1AF41100` was a register-order
> bug in patch 0018 (PCI config 0x2C is the Subsystem Vendor ID and 0x2E the
> Subsystem ID; Windows builds `SUBSYS_<subsystem ID><subsystem vendor>`), so
> the patch wrote the two words the wrong way round.  Fixed in `71a60e0`; in
> run **50384596883** the guest enumerates `SUBSYS_11001AF4` and PnP matches
> `oem0.inf` / `viogpudo.inf` - but the device is left at Problem 18
> (`CM_PROB_REINSTALL`) / `0xC0000493` (`STATUS_PNP_REBOOT_REQUIRED`), the
> documented WinPE ADK 26100+ PnP regression (WinPE never reboots), so
> `viogpudo.sys` still does not install.  The documented remove+rescan
> workaround is in the ladder for the next run.
>
> The same run recorded what the S3 refusal is made of: `powercfg /requests`
> shows `DISPLAY: None` (so the "Graphics" entry is a power-manager/display
> policy reason, not a request), and the event log is unavailable in this
> WinPE (the Event Log service runs, `winevt\Logs` is empty, so `wevtutil qe
> System` returns "The system cannot find the file specified.").  The two
> reasons are therefore separate: the **WinPE power policy** (`powercfg /a`:
> *"Windows Preinstallation Environment does not support this standby state"*),
> whose lever is the BCD `winpe` element (`copype` sets `winpe Yes`; the kernel
> then sets `InitIsWinPEMode`), and **"Graphics"** (no WDDM display bound).
> See [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.4, §6.

> **Update (2026-12-18b, run 50394889870): viogpudo binds; S3 is still
> refused.**  After the PnP workaround (remove the Problem-18 node + rescan)
> the virtio-gpu is the *Red Hat VirtIO GPU DOD controller*, Display class,
> `Status: Started`, `oem0.inf`, with `viogpudo.sys` present and the
> `VioGpuDod` service (CI stage 5b now requires it; both WinPE cells pass).
> But `powercfg /a` is unchanged - `Standby (S3)` still lists *"Windows
> Preinstallation Environment does not support this standby state"* and
> *"Graphics"* - and `SetSuspendState` still returns rc=0 without `SLP_EN`.
> Binding the virtio-gpu driver did **not** clear "Graphics".  The next
> experiment clears the BCD `winpe` element; the "Graphics" reason is now
> attributed to the boot display (Microsoft Basic Display on the Bochs VGA),
> not the virtio-gpu driver; see [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.5, §6.
>
> **Update (2026-12-18c, run 50403529153): clearing the BCD `winpe` flag breaks
> the WinPE boot.**  With `winpe off` the guest passes stages 1-3 and then
> bugchecks before user mode: `Stop code: RAMDISK BOOT INITIALIZATION FAILED`
> (0xF8) - no marker, no journal, no ladder.  The WinPE flag is required for the
> ramdisk/WIM boot, so the WinPE power-policy reason cannot be removed under a
> WIM boot; the experiment is reverted.  Remaining paths: a flat (non-ramdisk)
> WinPE boot with `winpe off`, and the "Graphics" display-stack reason (the
> Microsoft Basic Display boot display, not the virtio-gpu driver); see
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.6, §6.
>
> **Update (2026-12-18d, run 50409122606): green; the display-stack probes.**
> The BCD step is reverted and both WinPE cells pass stage 5b (viogpudo bound).
> The probes show `ROOT\BasicDisplay\0000` (Microsoft Basic Display Driver)
> **Started** alongside the started viogpudo device, and the runtime
> `Control\MiniNT` key present (empty).  "Graphics" therefore coexists with
> both display drivers started; the remaining paths are a flat (non-ramdisk)
> WinPE boot with `winpe off` and a D3-capable primary display; see
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.7, §6.
>
> **Update (2026-12-19, run 50420990579): the runtime MSBDD disable needs a reboot;**
> the next attempt is a display-stack change - patch 0018 becomes a **virtio-vga**
> (class 0x030000, Bochs VBE DISPI + linear framebuffer, no pcivga) so OVMF's
> QemuVideoDxe drives it and viogpudo (VGA-class) can take the POST display over
> from BasicDisplay.  See [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §1.4, §6.
>
> **Update (2026-12-19, run 50431021911): the virtio-vga handoff clears "Graphics";
> the WinPE policy alone refuses S3.**  The virtio-vga run bound viogpudo as the
> VGA-class primary display and `powercfg /a` now lists `Standby (S3)` with only
> "Windows Preinstallation Environment does not support this standby state" (the
> "Graphics" reason is gone).  The sleep attempt still writes no `SLP_EN`: the
> remaining lever is the WinPE mode itself (a flat non-ramdisk WinPE boot with
> `winpe off`; `winpe off` on the WIM boot bugchecks, run 50403529153).  The same
> run's black console frame exposed a broken virtio-gpu emulation (queue_size,
> backing, transfer, capture), fixed in that commit.  See
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.8, §6.
>
> **Update (2026-12-19, run 50435039825 / `31fb78d`): stage 4 screen passes (console from
> the pre-handoff VBE framebuffer); the PCI status Capabilities List bit was missing.**
> The driver's modern virtio layer requires `PCI_STATUS_CAPABILITIES_LIST`; without it
> viogpudo fell back to the legacy path and no queue/`DRIVER_OK`/scanout ever reached the
> device.  Fixed (`pci_conf[0x06] = 0x10`); the virtio queue/backing/transfer/capture
> fixes stay.  `powercfg /a` still lists S3 with only the WinPE reason.
> See [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.9, §6.
>
> **Update (2026-12-19, run 50437537090 / `2960fe9`): the modern virtio path is reached;**
> the config-vector probe (`msix_config` read-back 0xffff -> `STATUS_DEVICE_BUSY`) and a
> `full_reset()`-zeroed `num_scanouts` stop the driver's init.  Fixed (msix_config register,
> `build_config()` in `full_reset()`).  Direction for S3 in WinPE: a flat (non-ramdisk) WinPE
> boot with `winpe off` so the kernel and drivers stay genuine Windows (§6 item 8).
> See [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.10, §6.
>
> **Update (2026-12-19, run 50439536429 / `e320212`): the virtio-gpu works; the guest stalls
> after the display handoff.**  Both queues, DRIVER_OK and the VGA handoff happen; the scanout
> paints the desktop and console (`console_vtx2_late.png`).  The ladder then stops right after
> the PnP workaround (journal ends at `Scan complete.`).  Device command/IRQ logging is
> committed to locate the stall.  See [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.11, §6.
>
> **Update (2026-12-19, run 50443489227 / `a7baabf`): WinPE VT-x cell green.**  Stages 1-5 and
> 5b pass (queues + DRIVER_OK; the console frame from the pre-handoff LFB; the five S3
> markers; `powercfg /a` S3 with only the WinPE reason; no SLP_EN).  The AMD-V boot step failed
> on a PowerShell self-copy in the alt-frame code (fixed); the DOD scanout bring-up is racy
> between the two runs and is being traced.  See [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.12, §6.
>
> **Update (2026-12-19, run 50446117702 / `bed0483`): the stall root cause is the vring_desc
> flags/next offsets.**  `ring_pop` read them 2 bytes early: chains stopped at the head, responses
> were never written, AttachBacking entries were ignored (no scanout image) and the driver's
> response commands retried in a loop (5.4M used pushes, 1 GB log, guest stalled).  Fixed
> (flags +12, next +14).  See [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.13.
>
> **Update (2026-12-19, run 50452014013 / `2f8476f`): the flood persists; the ring offsets were
> not the loop.**  5,477,712 used pushes at one emulated timestamp, heads 2310/31992 then 0, no
> ctrl command: the device is spinning inside the notify handler reading avail bytes that are not
> the driver's ring.  This commit dumps the q0/q1 state and raw ring bytes, logs the first 24 pops,
> caps the drain at 16 and skips malformed heads.  See [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.14.
>
> **Update (2026-12-19, run 50456890810 / `0a32b37`): the root cause is a byte-mask typo in the
> queue-address registers.**  The dump shows q0 `desc=avail=used=0xbfee0000`: the `_LO + 2` cases
> cleared bytes 0-2 instead of byte 2, so the low 16 bits of every queue address were lost; the
> device read a random guest page as the ring and its used writes kept that page's "avail->idx"
> changing (the loop, the 1 GB log, no commands).  Fixed.  The VT-x cell passed hollow; the AMD-V
> cell's driver never touches the device (open).  See [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.15.
>
> **Update (2026-12-19, run 50460062730 / `8dd24a9`): the command path works, the handoff does not run
> yet.**  The ring is right and GET_DISPLAY_INFO is answered and its ISR read (VT-x green, stages 1-5,
> 5b); only that one command arrives, so the DOD never creates a framebuffer and MSBDD stays the active
> display.  The display-info response was 20-byte entries/324 bytes instead of 24/408 (fixed);
> SET_SCANOUT now raises the display event.  AMD-V: the driver still never touches the device (BAR0
> low-offset/VBE logs added).  See [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.16.
>
> **Update (2026-12-19): the flat (non-ramdisk) WinPE route is now an experiment in CI.**  The BCD
> `winpe` flag is what makes the ramdisk/WIM boot valid (`winpe off` there = STOP 0xF8), so the
> WinPE S3 reason cannot be removed under a WIM boot.  Added: a flat disk build (VHD -> dism apply
> of the injected boot.wim -> bcdboot -> `bcdedit winpe off` -> footer strip), a flat 2-CPU VT-x
> cell with the same ladder, and its assert (`continue-on-error`).  See
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.17.
>
> **Update (2026-12-19, run 50538223229 / `c544186`, flat follow-up): the flat `winpe off` S3 gate is
> gone; S3 entry works and the resume fails in the hypervisor's AP1 park.**  `com2_flat.out` shows
> `S3 IO: OUT 0xB004 <- 0x2401` (`SLP_TYP=1, S3=1`, `SLP_EN=1`), `S3 ENTRY`, real sleep, `S3 RESUME`,
> then `S3 resume: AP1 (APIC 1) did not park` -> `S3-REARM-FAIL step=6 detail=0x1 ... halting
> (fail-closed ...)`; the assert's `FORBIDDEN: FAIL-CLOSED` is a real hypervisor refusal, not a
> false positive; `AFTER-SLEEP`/`LADDER-DONE` were never written.  The flat journal is on the
> NTFS `X:` volume and the raw 64 KiB read-back only covered a 575-byte prefix (through `Status:
> Started`; `Driver Name` absent): `powercfg /a`/`BEFORE-SLEEP` are beyond it.  Fix: mount the
> FAT32 ESP at `S:` (startnet + ladder) and write `JOURNAL=S:\vgpu-s3-journal.txt`; include `X:`
> in the marker/copy/S3 loops and `[vols]` scans (the flat wrote no `WINPE-MARK.TXT` - the loops
> omitted `X:`, its only lettered volume - so the marker the assert found was the journal's first
> line); read the `marker NPROC=<n>` occurrence in `Find-DiskMarker`.  Next flat run must show
> `[diag] S: mounted`, `[vols] X: PRESENT` and `S: PRESENT`, the full journal
> (`=== powercfg /a ===` with S3 offered and no WinPE line, `VGPU-BEFORE-SLEEP`), NPROC PASS;
> `AFTER-SLEEP`/`LADDER-DONE` still need the hypervisor AP1 resume park.  See
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.19.
>
> **Update (2026-12-19, runs 50529649035 / `cd53c86` and 50538223229 / `c544186`): the four-cell matrix is
> green; the AMD-V virtio-vga passes; the flat `winpe off` boot reaches the desktop and runs the ladder with
> `JOURNAL=X:\vgpu-s3-journal.txt`.**  Flat stage 4 passes (screen + marker); stage 5 fails only because the
> flat journal's text stops after ~380 B, so `powercfg /a` is still unmeasured; the flat marker's NPROC and a
> FAIL-CLOSED match are open.  See [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.19.
>
> **Update (2026-12-19, run 50548118050 / `23d23d4`): the flat WinPE S3 cycle PASSES (VT-x).**
> `powercfg /a` offers Standby (S3) (no WinPE line); `SetSuspendState` writes `SLP_EN`+`SLP_TYP=1`
> (`OUT 0xB004 <- 0x2401`); the AP parks; the hypervisor resumes (the AP park VMCS rebuilt + VMCLEARed:
> `S3RebuildParkVmcs`), `1/1 AP(s) parked`, the BSP re-launched, the guest resumes; the ladder reaches
> `AFTER-SLEEP rc=0` / `LADDER-DONE`; flat assert `WINPE ASSERTION: PASS`.  Four-cell matrix holds
> (`winpe` + `rig` success).  The flat AMD-V cell is added for the next run.  See
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.20.
>
> **Update (2026-12-20, runs 50579646840 / `36bd96b`, 50632822206 / `43c46a1`,
> and the run of `10b8e22`): S3 now works in WinPE on both back-ends; the flat
> asserts are required.**  The flat AMD-V cell reached the wake chain after
> `36bd96b` (X_FWV zeroed -> OVMF's 16-bit transfer, `AMG4PEC3LK`, SVM
> re-enabled, AP re-parked, `VMRUN` at 0x1000) but the guest triple-faulted:
> the wake VMCB had `CS.base=0x1000` with `CS.selector=0`, the OS trampoline's
> DS-from-CS derivation made its `addr32 lgdt [0xC]` read the zeroed IVT
> (GDTR 0x0/0x0), and the protected-mode far jump faulted.  `d24a76c` sets
> `CS.selector = vector >> 4`.  The required-assert commit (`43c46a1`) adds
> `-SvmMode` to the flat AMD-V assert and removes `continue-on-error` from
> both flat asserts; its run still failed because the **guest resumed and then
> the host** reset in the AP's NMI doorbell: `mSvmHostNmiReady` (RAM) survived
> S3, `SvmHostInstallNmiGate()` returned early, and `STGI` in
> `SvmHostTakePendingNmi()` released the latched NMI through the wake stub's
> IDTR `0/0xFFFF` (host triple fault at `AsmSvmStgi`'s `ret`).  `10b8e22`
> rebuilds the gate from the live IDTR (accepting the wake stub's base-0
> sentinel).  On `10b8e22` (winpe run 50643103693) the flat AMD-V journal
> carries `VGPU-BEFORE-SLEEP` / `VGPU-AFTER-SLEEP rc=0` / `VGPU-LADDER-DONE` and
> `WINPE ASSERTION: PASS`; flat VT-x (`23d23d4`) and both Linux S3 arms stay
> green.  The FACS vector question is measured: see §5.
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.21.
>
> **Update (2026-12-19, run 50522226672): the flat `winpe off` boot reaches the desktop with the
> offline `Control\MiniNT` marker (the SCM/WUDF bugcheck is gone, the ladder runs).**  The
> `powercfg /a` "Windows Preinstallation Environment" lines and `VGPU-LADDER-DONE` first
> attributed to this flat cell are the **VT-X ramdisk (`winpe on`)** cell's journal
> (`vgpu-s3-journal.txt` and `vgpu-s3-journal_vtx2.txt` are byte-identical; no `_flat` journal):
> the flat boot's OS volume is `X:` and the ladder's `JOURNAL=C:` does not exist, so the flat
> journal was never written.  The flat gate is therefore unmeasured; the kernel code says
> `winpe off` removes `InitIsWinPEMode`, and the WinPE sleep reason is `PoInitSystem` ->
> `PopLogSleepDisabled(0x10, 0xF)` **iff `InitIsWinPEMode`** (not the MiniNT key).  The flat
> ladder's `SetSuspendState` did return rc=0 with no `SLP_EN`; why is unmeasured.  Fix this
> commit: the ladder journal falls back to `%SystemDrive%` when `C:` is absent, and the journal
> records `SystemStartOptions`/`SystemSetupInProgress`.  Two CI wiring bugs also fixed (assert
> marker `[int64]`, flat vs VT-x `S3Journal` paths).  See
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.17 (follow-up).
>
> **Update (2026-12-19, run 50508833570): the flat disk and BCD are valid, but the `winpe off`
> flat boot BSODs `CRITICAL_PROCESS_DIED` before the userland.**  The image builds (3,024 MB),
> bcdboot's BCD is `winpe Yes -> No`, the hypervisor hands off at ExitBootServices and arms S3,
> then the guest's screen is the bugcheck; no ladder/journal.  Flat assert fixed for the 3.17 GB
> image (`[int64]`).  Next: identify the critical process that dies.  See
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.17.
>
> **Update (2026-12-19b): the critical process is `services.exe` (SCM); the fix restores the
> offline `Control\MiniNT` marker in the flat image.**  The kernel only creates
> `HKLM\SYSTEM\CurrentControlSet\Control\MiniNT` when `InitIsWinPEMode` is set; with `winpe off`
> it is absent, so SCM's `IsWinPE()` is false and its auto-start init loads `WudfPlatform.dll`
> (missing from the WinPE WIM) and calls `GetAndInitializePlatformObject`; the failure path
> `TerminateProcess(GetCurrentProcess(), 0)` runs after SCM marked itself critical ->
> `CRITICAL_PROCESS_DIED`.  In WinPE mode that probe returns `ERROR_NOT_SUPPORTED` and is
> skipped.  Fix: the flat build step adds the empty `Control\MiniNT` key to the applied image's
> SYSTEM hive; the kernel stays non-WinPE and the S3 refusal (`PoInitSystem` ->
> `PopLogSleepDisabled`, keyed on `InitIsWinPEMode`, not on the key) is unaffected.  See
> [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md) §3.17; the next run must show the flat ladder and
> `powercfg /a` offering S3.

## 1. The fixture

* **Emulator:** Bochs 3.1.devel, the workspace's local MSVC build
  (`edkenv\Bochs\bochs\obj-release\bochs.exe`, the same binary the
  `tmp\winpe-bisect` runs used), `core2_penryn_t9600`, **2 vCPU**, 3072 MB,
  `ips=1000000000`, `display_library: nogui`, LFB capture read at the adapter's
  real BAR `0xC0000000`.
* **Firmware:** OVMF built from `origin/master` **`3a757f0`** with
  `.github/scripts/prepare-winpe-firmware.ps1`, `OVMF-winpe.fd` sha256
  `73284787FB7D0FDC65AB014E616BDB08B972513CF9C3DDFF5D89D27A85257607`.  That
  build needed a fix first (see §6): the source-tree move had left the script
  staging only the (now empty) repository root.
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
never asked to suspend, which is why the previous attempt saw "no SLP_EN write"
and could not tell whether the call had been made.  It had.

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

## 5. The FACS vector question: answered by the flat WinPE S3 cell (2026-12-20)

The cycle's entry vector is decided by what the OS writes into the FACS before
`SLP_EN`, and the firmware chooses the branch from it: a non-zero
`X_FirmwareWakingVector` with `PE=1` is OVMF's `AsmDisablePaging64` branch
(32-bit entry, "Transfer to 32bit OS waking vector"); a zero `X_FWV` with a
16-bit `FirmwareWakingVector` is OVMF's `AsmTransferControl` branch, the
**16-bit ring-0 real-mode view** that was fixed recently.

**Measured (flat WinPE S3, runs 50579646840 / `36bd96b` and later):** the WinPE
guest wrote `FACS+0x0C = 0x1000` and `FACS+0x18 = 0` before `SLP_EN` - the
legacy 16-bit form, **not** the 64-bit one - and the passing cycle takes OVMF's
`AsmTransferControl` branch (`Transfer to 16bit OS waking vector - 9D000`).  The
shared publish sets FACS+0x0C to the stub and zeroes `X_FWV` (`36bd96b`) so
that branch is chosen even though the WinPE firmware's rig-only port channel
(`PcdSse42HvS3WakeChainPorts`) is FALSE and the guest's stashed vector is
re-entered later by our stub.  On VT-x the transfer runs in the ring-0
real-mode view + VM86 wake guest; on AMD-V the stub is entered in native real
mode.  The full chain is in `docs/WINPE_VGPU_S3.md` §3.20/§3.21.

The earlier claim in this section ("a real Windows guest publishes
`X_FirmwareWakingVector` with `PE=1` for S3") is **not** what this WinPE guest
did; it is kept here only as the superseded inference.  What remains true from
the old text: this firmware is on the PI path (`S3: PI dispatch hook registered
at 0xBEB25F47`), and the WinPE vector was written only once the flat
`winpe off` boot cleared the kernel's WinPE sleep policy (§3.17, §3.20).

## 6. What would close the gap, and what the arm costs

> **Update (2026-12-20): the gap is closed by the flat WinPE route, not by the
> ramdisk guest.**  The flat `winpe off` boot does request S3 (`powercfg /a`
> offers Standby (S3)) and completes the cycle on both back-ends; its cells are
> required (`docs/WINPE_VGPU_S3.md` §3.20, §3.21).  The text below is kept as
> the ramdisk-boot analysis that motivated the flat route.

* **A guest that actually requests S3.** WinPE cannot (by design, above). The
  candidates are a full Windows installation (its `\_S3` is present and the
  power policy offers standby) or a WinPE image with the power-policy feature
  enabled - the latter is still WinPE and still ships Microsoft binaries, so it
  is an in-job-only experiment, not a gate.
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
  fact that **the real guest will not ask**, which is a limitation of the guest,
  not a gap in the driver.

## 7. A CI bug this run found and fixed

The WinPE firmware build was **red on `master`** at `3a757f0` (run
**49058613010**): `Sse42HvDxe.inf(32): error 000E: File/directory not found in
workspace ... DxeMain.c`.  The source-tree step 4/4 updated
`build-profiles.ps1` and `prepare-ovmf.ps1` to stage the eight `hw/` module
trees but not `prepare-winpe-firmware.ps1`, which still copied only the root
(empty of sources) and `hw/svm/`.  The script now stages
`hw/{vmx,emu,cpuid,s3,guest,platform,gfx,svm}` like its siblings, and it refuses
to build if any source named by the staged INF is missing, listing the names -
proved red by deleting `Xsave.c` from a copy ("the staged WinPE package is
missing 1 source file(s) named by Sse42HvDxe.inf: Xsave.c").

## Files

* `logs/winpe-s3-2026-12-13-com2.txt` - the driver's S3-relevant COM2 lines.
* `logs/winpe-s3-2026-12-13-markers.txt` - `S3-STAGE.TXT` and
  `S3-POWERCFG.TXT` read back out of the run's disk image.
* `screenshots/windows-11-25h2-winpe-s3-console.png` - the console with the
  guest's `DONE` echo.
