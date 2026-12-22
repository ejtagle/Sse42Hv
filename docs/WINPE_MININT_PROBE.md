# WinPE MiniNT probe: the swap is boot-fatal; the refusal is unchanged

**Result in one line: the `winlogon.exe` -> `winpeshl.exe` swap prevents the
guest from booting at all (BSOD `0xc000021a`), so it never reaches the powercfg
stage; and the pristine-image premise is false - this WinPE has no `MiniNT` key
to delete. With the swap reverted, the guest boots to the console and its
`powercfg /a` is byte-for-byte the baseline refusal (S3 unsupported, "Graphics").
Nothing changed; the Windows-S3 branch is not viable.**

The task asked whether removing the WinPE `MiniNT` registry key makes ACPI S3
available to the guest. Two findings close it, in the order the evidence came:

1. **The premise is false.** Pristine WinPE 10.0.26100.1 has **no `MiniNT` key
   anywhere** - not in `SYSTEM`, not in `SOFTWARE`. The "delete MiniNT" step is a
   no-op on this WIM. The refusal is not driven by a key this image ships.
2. **The prescribed lever is boot-fatal.** Replacing `winlogon.exe` with a copy
   of `winpeshl.exe` (the prescribed probe) stops the guest before it reaches
   user mode: `0xc000021a` (STATUS_SYSTEM_PROCESS_TERMINATED), console screenshot
   in view. The lever cannot be used to test anything about S3.

The missing offline key does not make the marker unused: `ntoskrnl` creates
`HKLM\SYSTEM\CurrentControlSet\Control\MiniNT` at runtime on every WinPE boot
(`CreateMiniNtBootKey`, called from `Phase1InitializationDiscard` only when
`InitIsWinPEMode` is set), and the WinPE userland branches on it - SCM's
`IsWinPE()`, winlogon's WinPE check and smss/wininit read it, and the
`winpe off` flat boot's `CRITICAL_PROCESS_DIED` is SCM terminating itself
because the key is absent there. A later run recorded the key present at
runtime ([WINPE_S3.md](WINPE_S3.md)). The offline scan proves
only that the image ships no key; see [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md)
§3.17.

With the swap reverted (original `winlogon.exe`, hash-verified) and the probe
`startnet.cmd` kept, the guest boots to the console and the ladder runs to its
end. The guest's own `powercfg /a` is the same refusal as the
baseline: S3 is not offered, "Windows Preinstallation Environment does not
support this standby state / An internal system component has disabled this
standby state / Graphics". `SetSuspendState` returns `rc=0` and the machine does
not sleep; the driver sees only `SLP_TYP=0` with `SLP_EN` clear, exactly as in
the baseline. **Verdict: (c) NO CHANGE - the hypothesis is false.**

## 1. What was built and run

* **Emulator/rig:** unchanged from the baseline - Bochs 3.1.devel local build,
  `core2_penryn_t9600`, 2 vCPU, 3072 MB, `ips=400000000`, `display_library:
  nogui`, LFB read at the adapter's real BAR `0xC0000000`, COM1 = firmware
  console, COM2 = driver, volatile journal disk (512 MiB, CHS 1044/16/63).
* **Firmware:** `tmp\s3-winpe\out\OVMF-s3-winpe.fd`, sha256 `5B273B99...`, the
  same build the baseline used (the `73284787...` fixture does not exist on
  this host). The S3 refusal is guest-side and identical on this firmware.
* **Media:** `work\duet\winpe\SOURCES\BOOT.WIM` (pristine, 340,134,390 B,
  sha256 `FBCBDB1C...`), edited offline with `wimlib-imagex 1.14.5` (boot index
  preserved; `dism /Mount-Image` needs elevation this session lacks). FAT32 MBR
  disk assembled with `tools/mkfat32.py` + the host's `C:\Windows\Boot\Fonts`.
* **Nothing Microsoft-derived is committed or kept:** the WIM copies, disk
  images and extracted trees lived under `tmp\` and `G:\` scratch and were
  deleted with the task.

Three boots, same firmware and rig, the only variable the WIM content:

| run | WIM change | result |
|---|---|---|
| `minint-probe` | `winlogon.exe` -> `winpeshl.exe` (both `System32` + `WinSxS`), probe `startnet.cmd` | **BSOD `0xc000021a`**, no user mode, no markers |
| `minint-noswap` | original `winlogon.exe` restored, probe `startnet.cmd` (v1, COM+X: only) | boots to console; v1 markers lost (see §4) |
| `minint-v2` | original `winlogon.exe`, `startnet.cmd` v2 (per-volume writes) | boots to console; **full ladder + powercfg captured** |

## 2. Forensic finding: pristine WinPE has no `MiniNT` key

The task's first step was to delete `MiniNT` from the offline `SYSTEM` hive.
Before editing, the hive was scanned for the key, and it is not there:

* **`SYSTEM` hive (6,553,600 B) and `SOFTWARE` hive (8,126,464 B):** a
  hex-level scan for both the ASCII and UTF-16 forms of `MiniNT` returns
  **0 hits** in each. The key does not exist in this image.
* **`winlogon.exe`** contains only a *reference* to the path
  `System\CurrentControlSet\Control\MiniNT` (UTF-16 at offset `0xB2072`), i.e.
  the loader checks for the key; the key itself is absent.
* The actual WinPE identity markers live in `SOFTWARE\Microsoft\Windows NT\
  CurrentVersion`: `InstallationType=WindowsPE`, `ProductName=Windows (TM) 10
  Preinstallation Environment`, `EditionID=WindowsPE`, plus
  `...\CurrentVersion\WinPE` (`Version=10.0.26100.1`, subkey `UGC`).
* The refusal strings ("does not support this standby state", "an internal
  system component has disabled this standby state") live only in
  `powercfg.exe.mui` (en-US) - they are the message text, not a key the image
  ships to switch them on.

So the "delete MiniNT" step is vacuous on this WIM: there is nothing to delete,
and no key in this image is the cause of the refusal. (The OS-type-spoof lever -
editing `InstallationType`/`ProductName` - was researched but not implemented:
`python-registry` is read-only and no write-capable regf library was available
at medium IL without elevation. It is recorded here as a limitation, not a
result.)

## 3. The swap is boot-fatal (`minint-probe`)

Replacing `winlogon.exe` with a copy of `winpeshl.exe` (sha256
`2092587A...`, the swap baked in and re-verified by re-applying the captured
WIM) stops the guest before user mode:

* The driver arms S3 and the guest reaches `ExitBootServices`
  (`marks: ebs@289.9, pm1a@289.9, cpu1_sipi@315.1`), then the loader's
  `winlogon` hand-off fails.
* The console shows the Windows blue screen: **`Stop code: 0xc000021a`**
  (STATUS_SYSTEM_PROCESS_TERMINATED), screenshot
  [winpe-minint-2026-12-14-swap-bsod.png](screenshots/winpe-minint-2026-12-14-swap-bsod.png).
* The frame is static from ~552 s to the end of the 2400 s budget (all frames
  `552s..2222s` hash `CD84C1C7...`), i.e. the BSOD screen, not a hang in the
  probe.
* `startnet.cmd` never runs (no `S3-PROBE-*` marker on COM1/COM2 or the disk),
  so the probe's powercfg stage is never reached. The lever cannot be used to
  test S3; it only proves the swap is not a safe probe.

This is a guest-side failure of the prescribed lever, not a driver defect: the
driver's own S3 arm and PM1a trap behaved identically to the baseline.

## 4. The control: original winlogon, probe startnet (`minint-v2`)

With `winlogon.exe` restored to the original (sha256
`DF933A2F...`, verified by re-extracting it from the captured WIM) and the probe
`startnet.cmd` kept, the guest boots to the console and the ladder runs to its
end. The v1 `startnet.cmd` (writes to COM1/COM2 + `X:\` only) lost its markers
because this media has no guest-visible COM device and `X:` is a RAM disk that
does not survive shutdown; v2 writes to **every volume with a drive letter**,
the baseline's own method, and the markers were read back out of the run's
journal (the guest's own writes, not host copies).

The guest's ladder, verbatim (from `minint-v2`'s journal):

```
S3-PROBE-PRE
S3-PROBE-AFTER-WPEINIT NPROC=2
S3-PROBE-BEFORE-SLEEP1
S3-PROBE-AFTER-SLEEP1 rc=0
S3-PROBE-DONE
```

All five markers present: `startnet.cmd` ran to its end, `wpeinit` returned with
both vCPUs, and `rundll32 powrprof.dll,SetSuspendState 0,1,0` **returned `rc=0`
and the machine did not sleep.**

The guest's own `powercfg /a`, verbatim (from the same journal):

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

This is **byte-for-byte the baseline refusal** (compare
[logs/winpe-s3-2026-12-13-markers.txt](logs/winpe-s3-2026-12-13-markers.txt)).
S3 is not offered; the named blockers are "Windows Preinstallation Environment
does not support this standby state" and "An internal system component has
disabled this standby state: Graphics".

The driver's PM1a trace is identical to the baseline in both boots: two writes,
both `SLP_TYP=0` with `SLP_EN` clear (`S3 IO: OUT 0xB004 <- 0x0/0x1 ... SLP_TYP=0
S3=0 S5=0 ... class=0`), i.e. the OS's own boot-time accesses, **not** a sleep
request. `SetSuspendState` on a state the platform does not offer returns
success without asking the firmware to suspend, so there is no `SLP_TYP=S3|SLP_EN`
write for the driver's S3 trap to catch. The refusal is the guest's, not the
driver's, exactly as the baseline established.

## 5. Verdict and what remains open

**Verdict: (c) NO CHANGE.** Removing the `MiniNT` key is not a testable
operation on this image (the image ships no key; it is created at runtime), and the prescribed
`winlogon`->`winpeshl` swap is boot-fatal. With the swap reverted the guest's
`powercfg /a` is unchanged from the baseline: S3 is refused by the WinPE power
policy, `SetSuspendState` returns success without sleeping, and no S3 write
reaches PM1a. **The Windows-S3 branch is not viable on this guest.**

What this does **not** establish, and does not claim:

* The OS-type-spoof lever (`InstallationType`/`ProductName` -> a full Windows
  SKU) was **not** tested - no write-capable regf library was available at this
  permission level. Whether spoofing the OS type would change the refusal is
  **open**; it is the one untested lever and it needs a hive writer.
* Nothing about the board. This is the emulator reaching the same guest-side
  refusal as the baseline; the board has not run an S3 cycle.
* The `Graphics` blocker's exact mechanism is not identified here - the baseline
  already recorded it as a guest-side policy message, and this run reproduces it
  unchanged.

## Files

* `logs/winpe-minint-2026-12-14-v2-markers.txt` - the v2 ladder + powercfg,
  read back out of the run's journal (the guest's own writes).
* `screenshots/winpe-minint-2026-12-14-swap-bsod.png` - the swap-run console
  showing `Stop code: 0xc000021a`.

## History notes

### Provenance moved out of the body

* 2026-12-14: the MiniNT swap probe ran; the swap was boot-fatal and the
  refusal was unchanged from the 2026-12-13 baseline.  The baseline runtime
  evidence is `WINPE_S3.md` run `50409122606`; the baseline refusal markers are
  `logs/winpe-s3-2026-12-13-markers.txt`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-19 | 9bdd775 | winpe: flat winpe off BSOD is SCM dying on the WUDF probe; restore the runtime Control\MiniNT marker offline |
| 2026-12-14 | 17917b1 | docs: winpe-minint probe - the winlogon->winpeshl swap is boot-fatal; the pristine image has no MiniNT key; verdict (c) no change |
