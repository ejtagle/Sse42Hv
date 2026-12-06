# Sse42Hv DUET+CSM security image - final (2026-12-06)

> **UPDATE 2026-12-06 (nested-PM round):** this image file was accidentally
> modified during a read-only baseline probe (DUET wrote its 16 KiB NV variable
> store back through Bochs's flat USB disk) and has been **regenerated** from
> the same shipped driver (`F0C59473…FC88`), DUET RELEASE FV and payload.  Its
> sha256 is now `D1E656ED8B718C2DA59D41902FE604B19E5F882C7DBF3465D217F80E779F11BD`
> (was `C144E6AB…6F02`); byte-identity could not be reproduced from the current
> build inputs.  The image still boots to `Loading files...` **and** now reaches
> ExitBootServices/VMLAUNCH (`work\duet\probe_csm\fincheck`).  See
> [Sse42Hv_THUNK_NESTED_PM.md](Sse42Hv_THUNK_NESTED_PM.md) section 6.
> The four profile-driver hashes below are also stale: those files are now the
> PCD-FALSE builds of the current source (same behaviour, different bytes).

Final deliverable after the VM86 HLT fix and the entry-time-launch experiment.

**Design: EBS-deferred launch (PcdSse42HvLaunchAtEntry = FALSE).**  The
entry-time launch was re-tested with the new HLT semantics; it retires the
first post-VMLAUNCH HLT but then hits SeaBIOS's own protected-mode switch
inside the INT 13h handler, which the VM86 thunk model cannot express.  It is
kept behind the PCD as an experiment, not shipped.  Details, traces and the
full comparison: [HLT fix + entry attempt](Sse42Hv_HLT_FIX_AND_ENTRY_ATTEMPT.md).
The previous EBS README ([Sse42Hv_DUET_csm_ebs_README.md](Sse42Hv_DUET_csm_ebs_README.md))
describes the pre-HLT EBS image and its post-VMLAUNCH hang analysis; it is
superseded by this one and the HLT document.

## Deliverables

| file | bytes | SHA256 |
|---|---|---|
| `out\Sse42Hv_DUET_csm_final.img` | 639,959,040 | `C144E6AB0ECA20634D5F1F15F9E201A642EBF69BF5D300FA49C1365614BB6F02` |
| `bochstest\Sse42HvDxe_hw_hw.efi` (shipped driver) | 574,784 | `F0C59473CFA9FA22CE1264530288E3F28487B6F0E3388D3CC206BA231117FC88` |

The image is byte-identical to the probed `ebsref1` image and contains the
shipped driver above (EBS launch + HLT fix).  A second, experimental driver
with `PcdSse42HvLaunchAtEntry=TRUE` is at
`bochstest\Sse42HvDxe_hw_entry.efi` (574,784 B, sha256
`0990B85152FCABFADF9EFF59CB36404944C84B9575DF04C178D8CF4E5D30D3DF`); it is
**not** the shipped binary and does not complete bootmgfw.

## Verification

* **DUET+CSM probe** (`ebsref1`, 1000 s): bootmgfw is loaded
  (`Loading driver at 0x00010000000 EntryPoint=0x00010034B00 bootmgfw.efi`)
  and Windows Boot Manager runs (`Loading files...`).  The BIOS-USB WIM load
  is too slow for the deferred VMLAUNCH to be reached inside the Bochs budget;
  the launch itself is verified on the rigs.  Raw evidence:
  [Sse42Hv_DUET_csm_final_probe.txt](Sse42Hv_DUET_csm_final_probe.txt).
* **Six rigs** (`fin_rigs6`, pool `pool_20261206_030123`, wall 208.1 s):

| rig | exit | stop | KAT | S3 WAKE-OK | EBS status |
|---|---|---|---|---|---|
| `fin_kat` (OVMF diag 2 CPU) | 0 | Run /init | 171/0 | - | done, no retry |
| `fin_lin` (OVMF lin) | 0 | Run /init | - | - | done, no retry |
| `fin_x2` (OVMF x2APIC) | 0 | Run /init | - | - | done, no retry |
| `fin_clov` (Clover 2 CPU) | 0 | Run /init | 171/0 | - | done, no retry |
| `fin_s3c2` (Clover 2 CPU S3) | 0 | S3INIT: WAKE-OK | 171/0 | 1/1 | done, no retry |
| `fin_s3c1` (Clover 1 CPU S3) | 0 | S3INIT: WAKE-OK | 171/0 | 1/1 | done, no retry |

  `KAT 171/0` is the emulator suite; the new standalone
  `KAT VM86 HLT policy: PASS (12/12)` prints on the SerialLog/INFO rigs.
  `[SELFTEST] ExitBootServices done` on the first call with no
  `[SELFTEST] ExitBootServices retry` on every arm re-confirms the
  boot-services/memory-map-key audit for the final binary.
* **EBS boot-services audit**: [Sse42Hv_EBS_BOOTSERVICES_AUDIT.md](Sse42Hv_EBS_BOOTSERVICES_AUDIT.md)
  - the launch path has no allocation/protocol/event/GetMemoryMap call and does
  not touch the caller's map key.  The HLT fix is not on that path.
* **Historical EBS audit**: [Sse42Hv_EBS_DEFERRAL_AUDIT.md](Sse42Hv_EBS_DEFERRAL_AUDIT.md)
  - old failure was the queued/never-delivered EBS notification plus gBS
  allocation after `CoreTerminateMemoryMap`; the current wrapper runs before
  the teardown and is allocation-free.  The no-EBS half-armed edge is the
  documented residual risk; AP deferral remains the true fix if ever required.

## Source

`work\Sse42HvDxe_hw` @ `aeeac4b` ("VM86 HLT: retire IF=0/VIF=0 thunk HLTs
instead of parking; add HLT-policy KAT; entry-launch PCD option (default
EBS)").  Changed: `VmxExit.c` (policy, KAT, bounded logging), `Internal.h`
(per-CPU no-op streak), `DxeMain.c` (PCD branch, comments), `VmxExit.h`,
`Sse42HvDxe.dec/.dsc/.inf` (`PcdSse42HvLaunchAtEntry`, default FALSE).

## Other profiles (rigs)

| file | bytes | SHA256 |
|---|---|---|
| `bochstest\Sse42HvDxe_hw_diag.efi` | 576,416 | `802AB659FEDF5B5E681C4D2F4551FC7B827587DF91B4AA091BF9EE4F84725592` |
| `bochstest\Sse42HvDxe_hw_lin.efi` | 574,688 | `7AD6C4D4CFF67F304DADAB1EAE325913D3C593E8F7FDF12B8FFA5DE1D46560A1` |
| `bochstest\Sse42HvDxe_hw_x2.efi` | 574,688 | `1D6CE124EF313411EE53A8B23779B0DBBED6EA3F920B986D91CB064B56688589` |
| `bochstest\Sse42HvDxe_hw_s3test.efi` | 576,416 | `5A1BAB7F07D83A0350151B38AB27A5A93CD4AE74BCA62392AC0E5AEC602CB0FD` |

Containers: `bochstest\par\lb_fin_{kat,lin,x2,s3}.bin` (see the sha256 file).
