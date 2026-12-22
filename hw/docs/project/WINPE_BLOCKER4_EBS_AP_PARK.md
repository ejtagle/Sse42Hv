# WinPE round 4: the silence is ExitBootServices itself (EBS never returns)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-11-30 (round 4).  Repo `work/Sse42HvDxe`, base `e22d8e4`, diagnostic commit
**`292429c`** (`SSE42HV_POST_EBS_TRACE`, default 0).  Rig unchanged: OVMF (`bochstest/OVMFW.fd`
sha256 `231C9D41…`) + Bochs 3.1 VMX=2, 2x core2_penryn_t9600, 3072 MB; guest console/firmware
debug on COM1 (0x3F8), firmware TerminalDxe + driver DEBUG on COM2 (0x2F8).  WinPE ISO
`F4803EC3…`.

## 1. The KD channel: built, but the kernel is never reached

The BCD is a plain `regf` hive, so it can be edited offline (no elevation needed):

* `tools/bcdhive.py` — minimal `regf` reader/validator: hbins, `nk`/`vk`/`lf`/`lh`/`li`/`ri`,
  a full link check (every `nk` reachable exactly once, parent back-pointers, cells tiling
  each bin, checksum) and byte-level save.
* `tools/bcd_kd.py` — adds `260000a0` (`BcdOSLoaderBoolean_KernelDebuggerEnabled`, the
  `bcdedit … debug yes` element) to the OS-loader object that carries
  `12000002 = \windows\system32\boot\winload.efi`, by allocating a new key + value + value
  list + a re-sorted `lh` subkey list in free space.  The media's global `{dbgsettings}`
  object already has `15000011=0` (serial), `15000013=1`, `15000014=115200`, so nothing else
  is needed.  Element names are **hex datatypes**, not GUIDs (Geoff Chappell's BCD element
  table), which is why the patch is a plain key add and not a GUID table.
* `tools/mk_winpe_usb.py --efi-bcd <patched>` — rebuilds the USB image with the patched EFI
  BCD; the build is deterministic (rebuilding with the ISO's own BCD reproduces
  `winpe_usb3.img` byte for byte, sha256 `55FD134B…`).

Patched store: `A9708C77C97034661048BA35185388DEB5B0424E118CB1AA8C604636A83EFC3D`
(original EFI BCD `877FA528…`).  Structure validated: 67 `nk` reachable of 67, three bins
tiling exactly, name-sorted `lh` list with correct hash hints, checksum unchanged (it covers
only the 4 KiB header).  New image `bochstest/winpe_usb4.img`
`EAC8B87D2C6E3F5F594CE53DB650E89BDFC95DFDE68727DEB27D3F382D15E282`; the BCD inside the FAT
image reads back identical to the patched file.

**No KD traffic appeared**, and section 2 shows why: the kernel is never entered.  Both
serial captures are 100 % printable ASCII (com1 100,295 B, com2 40,175 B); the 988
`0x30303030` occurrences in com1 are ordinary ASCII `0000` inside OVMF debug text, not KD
packets.  The BCD edit is nonetheless proven readable: bootmgfw parsed the store and went on
to load the WIM and reach ExitBootServices.

## 2. What the silence is: the BSP never returns from ExitBootServices

`292429c` prints one bounded line per VM exit after the EBS notification (160 max).  Run
`b4` (2 CPU, `lb_b4.bin` = POSTEBS driver, `winpe_usb4.img`, 540 s wall, exit -1 budget,
com1 100,295 B, com2 44,231 B):

```
[Sse42Hv] ExitBootServices callback FIRED
[Sse42Hv] POSTEBS n=1  cpu0 basic=28 rip=0xBF17985F cs=0x38 cr0=0x80010033 cr3=0xBFC01000 efer=0xD00
[Sse42Hv] POSTWALK va=0xBF17985F cr3=0xBFC01000 pml4=0xBFC02023 pdpt=0xBFC05023 pd=0xBF0000E3 pt=0x0
[Sse42Hv] POSTEBS n=2  cpu0 basic=10 rip=0xBF16F0D5 …   (CPUID, repeated)
[Sse42Hv] POSTEBS n=4  cpu0 basic=31 rip=0xBF17930E …   (RDMSR)
[Sse42Hv] POSTEBS n=8  cpu0 basic=31 rip=0xBF177756 …   (RDMSR)
[Sse42Hv] POSTEBS n=9  cpu0 basic=32 rip=0xBF1779AB …   (WRMSR)
[Sse42Hv] INIT exit: CPU1 state=1 waitSipi=0
[Sse42Hv] POSTEBS n=15 cpu0 basic=32 rip=0xBF1779AB …   (last BSP exit of the whole run)
… cpu1: n=24/25 #GP in VM86 (cs=0x8700, rip=0x2B/0x32), “CPU1 left VM86 at rip=0x35”
[Sse42Hv] POSTEBS n=26 cpu1 basic=31 rip=0xBF5E401A cs=0x10 cr0=0x80000033 cr3=0xBFAFD000 efer=0x0
[Sse42Hv] POSTEBS n=27 cpu1 basic=32 rip=0xBF5E4020 …   (EFER := 0x800, LME cleared)
[Sse42Hv] AP1: CR3 access=0 reg=1 value=0xBFC01000 rip=0xBF5E4043
[Sse42Hv] POSTEBS n=29 cpu1 basic=2  rip=0xBF5E4046 cr3=0xBFC01000 efer=0x800   *** TRIPLE FAULT ***
```

Facts:

* **Every post-EBS BSP exit is still firmware code**: RIP in `0xBF16xxxx/0xBF17xxxx`, CR3 =
  0xBFC01000 (the firmware page tables), EFER = 0xD00, CS = 0x38.  There is no kernel CR3
  write, no kernel MSR write, no kernel RIP anywhere in the 540 s run: **winload never gets
  control back after ExitBootServices, so ntoskrnl is never entered**.  That is why there is
  no KD traffic, no bugcheck and no screen change.
* **Exactly 15 BSP exits happen after EBS, then zero for ~4.5 minutes** (< 2000 in total, so
  the once-per-2000-exits histogram never prints again).  This is not `cli; hlt` in the
  kernel: it is a firmware spin with no VM exits at all.
* **The INIT/SIPI is firmware, not the kernel.**  The BSP writes the ICR while its RIP is
  still firmware code.  It is OVMF's AP parking at ExitBootServices
  (`UefiCpuPkg/Library/MpInitLib`: `WakeUpAP` + `WaitApWakeup`, which spins in `CpuPause()`
  until each AP clears `WAKEUP_AP_SIGNAL`).  Round 3's “the kernel's INIT-SIPI AP bring-up
  starts” was a mis-attribution.
* **Our hypervisor owns every AP before the firmware asks for it.**  The driver parks all
  APs in `WAIT_FOR_SIPI` at load (`S3 park: … park=WAIT_FOR_SIPI`), so the firmware's INIT is
  consumed by `HandleInit`'s VM86 launch.  The AP then runs the firmware's real-mode park
  stub at 0x87000 under VM86, leaves VM86 into 32-bit protected mode, and lands in the
  firmware's AP-park blob at `0xBF5E401A`: it clears EFER.LME, writes `CR3=0xBFC01000`, and
  the next fetch at `0xBF5E4046` is **not mapped by that CR3** (`POSTWALK` for the same CR3
  maps 0xBF17xxxx via the 2-MiB page `pd=0xBF0000E3`, but not the 0xBF5E4xxx page).  With
  IDTR base 0 the fault is a triple fault; the driver parks the AP.  The AP therefore never
  clears the firmware's startup signal and the BSP waits forever inside EBS.

So the *whole* Windows stop is pre-kernel, and the AP triple fault at `0xBF5E4046` is not a
secondary defect - it is what keeps the BSP inside ExitBootServices (2-CPU case).

## 3. What did not help

* `SSE42HV_SIPI_SENDER_LAUNCH=0` (run `b6`, driver `Sse42HvDxe_b6.efi`, 540 s, com2
  43,904 B): identical trace.  The AP is claimed by the **INIT** path
  (`HandleInit` → `SipiEmulateAndLaunch`), not by the SIPI path, so the SIPI switch does not
  change the outcome.
* A 1-CPU control with the trace was not run this round (rig time); round 3's `b3c` (1 CPU,
  same image) also went silent after EBS.  With one CPU there is no AP-park wait, so the
  1-CPU stop is a *different* stop and the trace must be run on `bc_w_disk1.txt` to locate it.

## 4. Next steps (in order)

1. `b4` driver + `bc_w_disk1.txt` (1 CPU): find the 1-CPU stop with the POSTEBS trace.
2. Make the firmware's AP parking work: either do not park/own APs until after EBS (arm the
   AP takeover from `VmxHostNotifyExitBootServices`), or fix the VM86 leave path so the
   firmware's park blob is re-entered with page tables that map it.  When EBS completes,
   winload returns, the kernel starts, and the KD channel (already enabled in
   `winpe_usb4.img`) becomes usable.
3. Then read the KD packets (the target's first state-change packet answers “where did the
   kernel stop”) or use the POSTEBS trace on the kernel phase.

## 5. Artifacts and runs

| file | sha256 |
|---|---|
| `tmp/BCD_kd.bcd` (EFI BCD with `debug=yes`) | `A9708C77C97034661048BA35185388DEB5B0424E118CB1AA8C604636A83EFC3D` |
| `bochstest/winpe_usb4.img` (WinPE media, KD BCD) 538,804,224 B | `EAC8B87D2C6E3F5F594CE53DB650E89BDFC95DFDE68727DEB27D3F382D15E282` |
| `bochstest/Sse42HvDxe_b4.efi` (POSTEBS, production PCDs) | `F336E018F83B347707EA73BB1C0AAE6675254B703A8007A7BE7254273EAA1F73` |
| `bochstest/lb_b4.bin` | `83BE3AEC9A102FC8BB943405302B11B6E94E86F9C37C0318D76A2CD5C8B5352A` |
| `bochstest/Sse42HvDxe_b6.efi` (POSTEBS + SIPI sender-launch off) | `78680263C8F6B4DD1C9A7C62B3FB2387F95C3F4EF394C5F980295D1300B65DEF` |
| `bochstest/lb_b6.bin` | `EBE2EF6D8D89E7A93F7AB285810505407E6F404259E2B0D00153905A65E669E6` |
| `out/Sse42HvDxe_RELEASE.efi` (canonical production, `e22d8e4`, unchanged) | `E6CDD4F4BC3E414DAB31713006CCC3292D1506AEEAC48D7418CB2494800B12A9` |

| tag | rig | wall | exit | outcome |
|---|---|---|---|---|
| `kd2` | 2 CPU, `winpe_usb4.img`, `lb_kd.bin` (= b3b driver) | 540.2 s | -1 budget | EBS + AP triple fault, **no KD bytes** (com1 100,295 B, com2 40,175 B) |
| `b4` | 2 CPU, POSTEBS driver | 540.3 s | -1 budget | 15 firmware-only BSP exits after EBS, then silence; AP triple fault; kernel never entered |
| `b6` | 2 CPU, POSTEBS + SIPI off | 540.2 s | -1 budget | identical to `b4` |

(`kd1`: 137.5 s, my 100 s stall threshold stopped it during the silent WIM load - not a
result.  `b4s3`/`b4s3b`: the S3 test needs `clover_n_s3_master.img`; see section 6.)

## 6. Linux rigs (same sources, `LinuxDropIoApic=TRUE`, package `Sse42HvW`)

Built by `bochstest/linux_build_b4.ps1` (private package, kernel
`tmp/lifeboat_kernel.efi` `328E60C8…`, S3 initrd `tmp/n_initrd.gz` `3F1EB02B…`); the
reconstructed containers reproduce the round-3 byte counts exactly (34,978,896 and
34,980,909 B).

| rig | wall | result |
|---|---|---|
| OVMF 2 CPU (`b4ovmf`) | 116.8 s marker | `Run /init`; `x2apic: enabled by BIOS` + `physical x2apic`; `smp: Brought up 1 node, 2 CPUs`; **KAT 76 passed, 0 failed**; `S3 ARMED`; `MADT built: 2 type-9`; 0 defects |
| Clover 2 CPU (`b4clover`) | 147.9 s marker | `Run /init`; `smpboot: Total of 2 processors activated (800.02 BogoMIPS)`; **KAT 76/0**; `S3 ARMED (wake chain)`; `MADT 2 type-9`; 0 defects |
| Clover 1 CPU S3 (`b4s3c`) | 139.5 s marker | `S3INIT: WAKE-OK (suspend returned 0x3)` + `S3INIT: ALIVE after resume`; **KAT 76/0**; `S3 ARMED`; `MADT 1 type-9`; Bochs `S3 resume will start at firmware waking vector 0x00084000`; 0 resets |

Note for whoever reruns the S3 rig: the S3INIT program only runs when the run uses
`run_p.ps1 -Config bc_p_clover1.txt -Master clover_n_s3_master.img` with the S3 container
(kernel + the 2,013-byte S3 initrd).  `s3run.ps1`'s default master (`clover_v18_master.img`)
boots the kernel's embedded `/init` instead and never suspends (two runs wasted).

Linux artifacts: driver `bochstest/Sse42HvDxe_b4wl.efi` 280,640 B
`D9039DA9EBD16FA6DB888168F27FB3ACF63A83390DE599D70333F9B5E093EA39`; containers
`lb_b4wl.bin` `E8B6DEBAF726F5B28A2C277D9418FC275C4020D0B3B158F74E4A7816ABAEB3AD`,
`lb_b4wls3.bin` `0F89E148E168792E5469A3A93B1A6AC308D2F9636B93B5A9EEB788618F88FBDA`.
