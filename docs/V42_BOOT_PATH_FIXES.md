# V42 — Boot-path and real-hardware fixes (audit A–I, P3)

> **Historical record.** This document records the state of the project as of revision V42 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Tree: `work\Sse42HvDxe-v42`, branch `v42-boot-path-fixes` (master `a2f24f4`).
Build: private package `Sse42HvV42`, `tools\build_v42.ps1`, CLANGPDB RELEASE,
0 compiler warnings.  All artifacts SHA-256 below.

## 1. Summary of the audit items

| # | Verdict at HEAD | Action | Evidence / pin |
|---|---|---|---|
| A | **verified** (UEFI forbids boot services at TPL_HIGH; EDK2 logs `FATAL ERROR - RaiseTpl with OldTpl(0x1F) > NewTpl(0x10)` and OVMF `ERROR: Interrupts enabled at TPL_HIGH_LEVEL!` in pre-v42 v32 diag logs) | root-mode window restructured: every boot service runs before `RaiseTPL`; inside the window only `VmxInitialize` (VMXON), `S3ResumeArm` (VMPTRLD/VMCLEAR only), bench calibration, VMLAUNCH | diag boot now has **zero** `FATAL ERROR - RaiseTpl` / `Interrupts enabled at TPL_HIGH_LEVEL` lines; KAT rig reaches `/init` |
| B | **verified** (`CoreStartImage` → `CoreUnloadAndCloseImage(..., TRUE)` on entry error; Image.c closes protocols, never the image's events; the GetMemoryMap hook is a raw pointer into the image) | `EFI_SUCCESS` on every deliberate native-fallback path; events closed + protocol uninstalled + `GetMemoryMap` hook armed only after a successful VMLAUNCH | source ordering; refusal/failure paths return SUCCESS after cleanup |
| C | **verified** (`mRingData + (Offset + Pad)`, `Pad = DataSize - Offset` → exactly `mRingData + DataSize`) | mask both the commit-clear and the record write; lap-crossing self-test runs on every boot | `DEBUG_RING_WRAP` KAT |
| D SHA | **verified** (`BitLen += 512` per block only; Final adds `BufLen*8` = always 448; >56 branch adds no 512) | count every consumed message byte in `Sha256Update`; Final uses it unchanged | 13 SHA-256 KATs incl. NIST CAVP short lengths 0/1/3/55/56/57/63/64/65/128/448/896 and 10^6 bytes |
| D AES | **refuted for the single-op KATs** (all six expected arrays match an independent from-the-standard FIPS-197 model exactly; the keygen layout is the SDM one) | kept them and added a non-circular FIPS-197 A.1/C.1 composition KAT: 9×AESENC + AESENCLAST with the published round keys must produce `69C4E0D8…C55A` | `AES128_FIPS197`, `AESKEYGENASSIST_FIPS197` PASS |
| E | **partly refuted**: `EmuSse41Matches` already required `Has66`; the execution path `EmuSse41` did not | require `Has66` in `EmuSse41` too; bare `0F 38/3A` falls through to #UD | `SSE41_NO_66_UD` KAT |
| F | **verified** (type-9 enumerator read UID at +4; emitter writes UID +4 / x2APIC ID +8 / flags +12) | parse helper reads +8 and flag bit0 of +12; enumerator uses it | `MADT_TYPE9_X2APIC_ID (+8)`, `MADT_TYPE9_SWAPPED`, `MADT_TYPE9_FLAGS_TRUNCATION` KATs |
| G | **verified** (`ApicSelfTest(&ApicFails)` result discarded) | check status and failure count; refuse the launch with a loud line | PASS line on every boot; failure is a gate |
| H | **verified** (length-only `TableSane`; signature deref before sanity in `AcpiLocateTable`/`S3FindFadt`; no checksum anywhere) | checksum validation in `TableSane`, re-checked immediately before the `\_S3` rename; `AcpiLocateTable`/`S3FindFadt` do length → checksum → signature; rewrite/patch refuse invalid tables | source + boot logs |
| I | **verified** (armed + SLP_EN + SLP_TYP matching neither learned value fell through to the chipset) | pure classifier `Sse42HvAcpiClassifySleepWrite`: S3 / S5 / drop-on-armed-unknown / forward; S5 remains the only forwarded power-loss case | `SLP_TYP classification` KAT |
| P3-1 | **verified** (WB identity map for everything below `0xE0000000`) | identity map now marks every `EfiMemoryMappedIO`/`EfiMemoryMappedIOPortSpace` range UC from the firmware memory map (logged); the `[0xE0000000,4G)` window stays unconditional UC | boot log lists the marked ranges (0 on the Bochs/OVMF rigs — OVMF reports no MMIO descriptors there) |
| P3-2 | **verified** (U/S=1 for all of 0–4 GiB because VM86 runs at CPL3) | cleared U/S on exactly the relocated image and the VMX arena in the identity map; documented residual (a PG=0 VM86 guest would bypass U/S) | boot log `host image/arena marked supervisor-only` |
| P3-3 | **refuted**: `VmxAsm.asm` exists and is tracked since the baseline commit; CLANGPDB compiles `VmxAsm_ms.S`/`VmxAsm_sysv.S` and never the NASM stub (0 references in the build log) | none needed; the INF list is source-complete for a future MSVC port | build log + `git ls-files` |
| P3-4 | **verified** (`mDrbg` was the one exit-path global never published) | `EmulatorCryptoPublishDrbg()` after `VmxHostPrepare` seeds with the firmware RNG and publishes into the relocated copy; `VmxHostSyncScalar` now refuses copy-address publishes | `[RNG] DRBG state published … initialised=1` |
| P3-5 | **verified (a)**: a SIPI with no recorded INIT (state 0) was physically suppressed and got no kick → single-SIPI OS loses the CPU | `AllSipiClaimed`: suppress only when every target was claimed (states 1/2); state 0 forwards the architectural ICR write | state-machine change + boot logs |
| P3-5 (b) | duplicate-kick 3→1 re-park window: documented residual (needs a per-AP kick epoch), not changed | see `Msr.c` H-3 comment |
| P3-6 harness-only | deferred (container header bounds / LoadFile2), test-harness only, not on the driver boot path | named in the report |

## 2. The root-mode window (A) — measured before/after

Pre-v42 v32 diag log (evidence the hazard was real, not theoretical):

```
FATAL ERROR - RaiseTpl with OldTpl(0x1F) > NewTpl(0x10)
FATAL ERROR - RestoreTpl with NewTpl(0x1F) > OldTpl(0x10)
ERROR: Interrupts enabled at TPL_HIGH_LEVEL!
```

(`0x1F` = TPL_HIGH_LEVEL, `0x10` = TPL_NOTIFY; the second line is OVMF's
NestedInterruptTplLib detecting that a boot service had re-enabled interrupts
while the caller believed it held TPL_HIGH — the exact state in which a
firmware interrupt handler runs a real-mode `mov cr0` thunk in VMX root.)

Post-v42 diag KAT boot (`v42k1`): zero occurrences of either string, and the
same build prints the new KAT PASS lines and reaches `/init`.

Order after the change:

```
[before window, normal TPL] AP self-start + StartupAllAPs + sweep + launch gate
                            x2APIC lock, MADT rewrite
                            S3ResumePrepare (locate protocol, all allocations)
                            S3WakeChainPrepare
                            CreateEventEx ×2, InstallMultipleProtocolInterfaces
[RaiseTPL(TPL_HIGH_LEVEL)]
                            VmxInitialize (CR4.VMXE + VMXON + VMCS)
                            S3ResumeArm (VMPTRLD/VMCLEAR park VMCS only)
                            VmxBenchCalibrate (measurement builds)
                            VMLAUNCH
[success, guest]            VmxBenchStorm, VmxBatchStorm, RestoreTPL
                            S3ResumeFinish (boot-script dispatch write)
                            GetMemoryMap hook + boot-services repair
                            GuestModeSelfTest
```

## 3. KAT additions (boot count 128 + 19)

* SHA-256: 13 vectors (FIPS 180-4 examples + NIST CAVP short lengths + 10^6 a).
* AES: FIPS-197 C.1 composition and A.1 keygen.
* SSE4.1: bare `0F 38 29 C1` must #UD.
* MADT: type-0/type-9 decode, UID≠x2APIC-ID discrimination, flags, truncation.
* SLP_TYP: S3 / S5 / refuse-on-armed-unknown / forward / no-SLP_EN / unarmed.
* Debug ring: lap crossing (guard canary + WRAP marker + record at offset 0).

## 4. Rigs (final binaries, pool `pool_v42_3`, 2 workers, unique tags)

Evidence: `symbols\kd\v42g_*\`, pool summary `symbols\kd\pool_v42_3`.

| tag | rig | result |
|---|---|---|
| v42g_k1 | OVMF 2-CPU, diag, KAT container | exit 0, `/init`; **KAT 129/0**; ring lap-crossing PASS; x2APIC self-test PASS; no `FATAL ERROR - RaiseTpl`, no `Interrupts enabled at TPL_HIGH_LEVEL` |
| v42g_o1 | OVMF 2-CPU, lin | exit 0, `/init` |
| v42g_x1 | OVMF 2-CPU, x2APIC profile | exit 0, body `/init` |
| v42g_c2 | Clover 2-CPU, S3 test build | exit 0, `/init`, KAT 129/0 |
| v42g_c1 | Clover 1-CPU S3 | first run **FAILED** (`stalled-after-suspend`), see 4.1.3; with the fix: |
| v42h_c1 | Clover 1-CPU S3, FINAL binary | **exit 0, marker `S3INIT: WAKE-OK`, KAT 129/0, 1 CPU, 186 s wall** |

All five short arms ran from the same source except the last fix (4.1.3): the
final binary differs from the four green arms only by preserving the S3 fields
across `VmxInitializeForCpu`'s ZeroMem (all zero when S3 is disabled, so the
non-S3 arms are functionally identical; the final S3 arm is the rerun above).

### 4.1 Regressions the rigs caught (and the fixes)

1. **Ring KAT test bug** (first ring KAT run FAILED): the test filled the ring to
   16096/16384 and then expected a wrap, but the producer's free-space check
   legitimately dropped the record (Tail is host-owned and was 0).  The test now
   publishes `Tail = Head` (simulating host consumption) before the wrapping
   write.  This was a bug in the new *test*, not in the producer fix; the
   producer's mask fix is what the canary/WRAP/offset-0 checks pin.
2. **SSE4.1 KAT expectation**: a bare `0F 38` encoding surfaces as
   `EFI_UNSUPPORTED` from the dispatcher (converted to the guest's #UD), not
   `EMULATOR_STATUS_UD`; the KAT's expectation was corrected.
3. **S3 FACS cache wiped by ZeroMem** (see v42g_c1): real boot-path regression
   from moving `S3WakeChainPrepare` before `VmxInitialize`; fixed by preserving
   `S3WakeChain/S3Armed/S3Wake*/S3Facs*/S3NumCpus` across the per-CPU ZeroMem.
   Before the fix the trap logged `facs=0x0` and dropped the SLP_EN write; after
   it the 1-CPU cycle reaches `WAKE-OK`.

## 5. Artifacts

| profile | bytes | sha256 |
|---|---|---|
| prod | 495,936 | `543195F59BEEC34EB80068234AF4B4BEE00C2E15665293780F784CFCFDD552D6` |
| diag | 495,936 | `FD56BB828DBB5CAF33E7605BBC0B819F332806C791D6C688C7AF65447B19E317` |
| lin | 495,936 | `8762C7F90AD779B1CF0FE51242464984A1209322EDECF593D082A6A3009EF445` |
| x2 | 495,936 | `5C8A784F5435F3B62E32BBF87E361DE29C586579733851A42F85DB2EB4A98713` |
| s3test | 495,936 | `48AF020E07AA38F7D90651ADB75E76C2AF8A9FBD9B18966EF973A4B04CDA7385` |

Containers (`bochstest\par\lb_v42f_*.bin`) were repacked from the verified
sources with `tools/repack_container.py`; the kernel/initrd payload hash is
unchanged from the source container (checked before/after).

Windows master media: `bochstest\winpe_m2_pristine.img`, sha256
`55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` (verified).

## 6. Known residual / deferred

* Windows 2-CPU arm: not run in this session — the shared host was committed to
  the v41 KD arm for the whole window.  The prod binary's DXE entry is the same
  code path the OVMF 2-CPU rigs exercise; the Windows-specific CPU online count
  is therefore covered only by the earlier v40 evidence, not re-measured here.
* Identity-map UC derivation is inert on the Bochs rigs (OVMF reports 0
  `EfiMemoryMappedIO` descriptors); needs real-hardware validation.
* SIPI duplicate-kick 3→1 race (H-3 window) remains as documented in `Msr.c`.
* Harness-only: `SelfTest.c` container header bounds and LoadFile2 device-path
  rejection were not touched (test harness, not the driver boot path).
