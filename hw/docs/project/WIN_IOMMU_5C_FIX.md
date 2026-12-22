# Windows 0x5C HAL_INITIALIZATION_FAILED: the "Iommu" bugcheck is a correct HAL answer to a false x2APIC claim

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Date: 2026-11-30 (round 7).  Repo `work/Sse42HvDxe`, commit **`fba0f59`**
on top of `2a6b1d1` (branch `v25-ebs-ap-park`).  Rig: OVMF (`OVMFW.fd`
`231C9D41…`) + Bochs 3.1 VMX=2, 2x core2_penryn_t9600; WinPE 25H2
`winpe_usb4.img` (KD BCD, `EAC8B87D…`) with the KD ACK client on the COM1
pipe; private Linux package `Sse42HvIommu`; Linux rigs use `OVMF_z.fd`
and `clover_x_master.img` / `clover_n_s3_master.img`.

## 1. Answer in one paragraph

`0x5C` is `HAL_INITIALIZATION_FAILED`; the fourth argument is the UTF-16
string **`"Iommu"`** (`ntoskrnl` RVA `0x21D68`, the `??_C@_1M@…@Iommu`
literal used as the HAL sub-component name).  It is **not** a DMAR/IVRS
bug: the guest's ACPI surface contains **no DMAR and no IVRS** (measured
in-guest; §2).  The HAL is initialising an IOMMU because the platform
claimed a **firmware-enabled x2APIC** – MADT type-9 entries plus
`IA32_APIC_BASE[10]=1` – while this machine has **no IOMMU at all**
(Wolfdale has no VT-d, and no firmware table advertises one).  Windows
makes interrupt remapping mandatory for that combination, finds no IOMMU,
and returns `STATUS_NOT_SUPPORTED` from `HalpIommuInitializeAll`; the HAL
init loop turns that into `KeBugCheckEx(0x5C, 0x8200, 0xC00000BB, 0xA,
"Iommu")`.  That is **correct Windows behaviour for a platform that lies
about its APIC model**, not a missing IOMMU emulation.  The fix therefore
belongs in the ACPI/APIC platform layer: stop claiming firmware-enabled
x2APIC by default; keep the x2APIC-only platform as an explicit profile
for the Linux guests, whose BIOS-enabled x2APIC path does not require
interrupt remapping.

## 2. The trigger, measured

### 2.1 The guest ACPI surface (new bounded dump)

`[Sse42Hv] ACPI surface:` lines in `symbols/kd/iommuwin2/com2_w_iommuwin2.out`:

```
ACPI surface: rsdp=BFB7E000 RSDT=BFB7D000 entries=5
ACPI surface: [0] FACP @ BFB7B000 len=0x10C
ACPI surface: FADT rev=5 flags=0x131 apic_physical=0 apic_cluster=0
ACPI surface: [1] APIC @ BFB7A000 len=0x62
ACPI surface: MADT type0=2 type9=0 ioapic=1 nmi=1 lapic_base=0xFEE00000 flags=0x1
ACPI surface: [2] HPET @ BFB79000 len=0x38
ACPI surface: [3] SSDT @ BFB78000 len=0x44
ACPI surface: [4] BGRT @ BFB77000 len=0x38
ACPI surface: DMA remapping tables: DMAR=absent IVRS=absent (this platform has no IOMMU)
```

So the firmware publishes the normal OVMF ACPI set (FACP/APIC/HPET/SSDT/
BGRT) — **no DMA remapping table of any kind**.  The bugcheck cannot be
"a DMAR that should not be published": there is none.  (A static scan of
`bochstest/OVMFW.fd` for the `DMAR`/`IVRS` signatures finds nothing either.)

### 2.2 What the HAL does with the x2APIC claim (ntoskrnl 25H2, public PDB)

All addresses are RVAs in the 25H2 ntoskrnl from `symbols/manifest.json`
(the same `hal.dll` is a compatibility stub; `HalInitSystem`, `HalpApic*`,
`HalpIommu*` live in ntoskrnl on this build):

| RVA | symbol | what it does |
|---|---|---|
| `0xAE9250` | `HalpIommuInitSystem` | HAL sub-component function for the `"Iommu"` entry of `HalSubComponents[]` (`0x68C0`). Phase `0xA` calls `HalpIommuProcessReservations` + `HalpIommuInitializeAll`. |
| `0xAE7608` | `HalpInitSystemHelper` | loops phases/components, and at `0xAE7673`/`0xAE7685` does `KeBugCheckEx(0x5C, 0x8200, status, phase, component_name)`. |
| `0xB056E8` | `HalpIommuInitializeAll` | at `0xB0597A` returns `0xC00000BB` (`STATUS_NOT_SUPPORTED`) when `IommuRemappingPolicy != 0` and `HalpIommuList` is empty. |
| `0x442E94` | `HalpInterruptIsRemappingRequired` | returns bit 8 of the selected IO-APIC controller's flags (`+0xF4`). |
| `0x4F3518` | `HalpApicRegisterIoUnit` | builds the IO-APIC controller descriptor; at `0x4F35CF` it sets flag bit 8 **iff `HalpApicX2Mode && !HalpApicGuestX2Mode`**. `HalpApicGuestX2Mode` is only set for a Microsoft-compatible hypervisor (`HalpIsMicrosoftCompatibleHvLoaded`), which we are not. |

`HalpApicX2Mode` is set by `HalpApicSetupRegisterAccess` (`0x4E3DC8`)
from `IA32_APIC_BASE[10]` (this driver used to shadow it to 1 at the OS
handoff) or from `HalpInterruptGetX2ApicPolicy` (which needs an IOMMU
with x2APIC support, or a Hyper-V x2APIC capability; we have neither).
Chain: **x2APIC claim → native x2APIC mode → IO-APIC "remapping required"
→ no DMAR/IVRS → `HalpIommuInitializeAll` = `STATUS_NOT_SUPPORTED` →
bugcheck `0x5C` with component `"Iommu"` at phase `0xA`.**  The bugcheck
arguments decode exactly as `(0x8200, 0xC00000BB, 0xA, L"Iommu")`; the
`0x8200` is the constant parameter in `HalpInitSystemHelper`, `0xA` is the
phase, `0xC00000BB` the status.

## 3. The fix (platform layer, Clover-safe)

Commit `fba0f59`:

* **`ApicLockX2ApicPlatform()` is gated by `PcdSse42HvForceX2ApicPlatform`
  (committed default FALSE).**  With the default, the driver never claims
  `IA32_APIC_BASE[10]` and never reports `ARCH_CAP_XAPIC_DISABLE`; the guest
  runs the real hardware's **xAPIC** and drives the real 0xFEE00000 page.
  With the PCD TRUE the old x2APIC-only platform is taken **at driver
  entry**, so Clover (which never signals ReadyToBoot/EBS) gets it too.
* **The MADT rewrite follows the profile.**  x2APIC profile: type-0→type-9
  and type-4→type-10 conversion as before.  Default xAPIC profile: the
  firmware's type-0 / type-4 / type-5 records are kept verbatim and only
  the processor list is truncated to the CPUs this driver virtualized (the
  safety property is preserved).
* **`FADT.APIC_PHYSICAL` is still claimed in both profiles** (it is the
  platform's destination-mode claim; Linux selects its physical-destination
  APIC/IO-APIC routing from it).  A negative control showed this matters:
  with the flag left clear in the xAPIC profile the Clover guest lost the
  ATA IRQ14 (`ata1: lost interrupt`, PIO downgrade) and never reached
  `/init`; with the flag claimed the same rig boots normally in 134 s.
* **New bounded evidence dump** (`ACPI surface:`) at each rewrite: all
  RSDP/RSDT/XSDT tables, the MADT entry histogram, the FADT flags and an
  explicit `DMAR=`/`IVRS=` verdict.

No IOMMU emulation is added, and none is possible on this hardware.

## 4. Windows result — past `0x5C`

Build `bochstest/Sse42HvDxe_iommuwin3.efi` (committed defaults) in
`lb_iommuwin3.bin`; `kd_ack_run.ps1 -Tag iommuwin2 -Seconds 680` (wall
685.2 s, budget exhausted; exit -1 from the harness process).  Captures in
`symbols/kd/iommuwin2/`.

KD stream (`kd_events.txt`, all 147 target packets ACKed and continued):

```
packet types: STATE_CHANGE64=147  ACKNOWLEDGE=147  DEBUG_IO=3  FILE_IO=54
DEBUG_IO  "We are running at normal mode."        (t=502.6 s)
DEBUG_IO  "KDTARGET: Refreshing KD connection"    (t=509.9 s)
DEBUG_IO  "refs.sys loaded."                      (t=510.1 s)
STATE_CHANGE64/Exception packets: 0
Fatal System Error lines: 0
COM2 "Fatal"/"0x5C"/"HAL_INITIALIZATION": 0
Bochs log: resetting 0, triple fault 0, PANIC 0, VMENTER 0
```

The 147 state changes are `DbgKdLoadSymbolsStateChange` for the boot
drivers the kernel loads (genpass.sys, refs.sys, …).  So the kernel passes
`HalInitSystem` (where it used to die at `HalpIommuInitializeAll`) and
reaches **user mode** ("We are running at normal mode.").  The KD link then
goes quiet except periodic `FILE_IO` polling; no further bugcheck appears
within the 680 s budget.  The firmware screen still shows the OVMF splash
(`vga_w_iommuwin2.txt` blank / last frame is the TianoCore logo), i.e.
WinPE has not switched the display yet at the point the budget ends.

A first run with the same fix (before the FADT wording fix, build
`iommuwin`) reached the same state in 560 s (`symbols/kd/iommuwin1/`), so
the result reproduces.

## 5. Linux rigs (regression guards)

All drivers built from `fba0f59` in the private package `Sse42HvIommu`;
Linux rigs use `PcdSse42HvLinuxDropIoApic=TRUE` (default stays FALSE).
KAT baseline on this `master`-derived tree: **80** (80 passed / 0 failed).

| rig | profile | result (wall / exit) |
|---|---|---|
| OVMF 2 CPU (`run_p_Ovmf_iommlin_ovmf`) | x2APIC (ForceX2APIC=TRUE) | 123.0 s / -1 marker `Run /init`; `/init`; `smp: Brought up 1 node, 2 CPUs`; `x2apic: enabled by BIOS, switching to x2apic ops`; `System requires x2apic physical mode` + `APIC: Switched APIC routing to: physical x2apic`; `S3 ARMED`; MADT 2 type-9; KAT 80/0; resets 0, check_CR0 0, gate flood 0, VM-entry fail 0 |
| Clover 2 CPU (`run_p_Clover_iommuclover2`) | xAPIC (default) | 134.4 s / -1 marker `Run /init`; `/init`; `smpboot: Total of 2 processors activated`; `S3 ARMED (wake chain)`; MADT 2 type-9 = 0 (xAPIC profile); KAT 80/0; resets 0, check_CR0 0, gate flood 0, triple faults 0 |
| Clover 1 CPU S3 (`run_p_Clover_iommucloverS3c1`) | xAPIC (default) | 182.2 s / -1 marker `S3INIT: WAKE-OK`; `S3INIT: WAKE-OK (suspend returned 0x0000000000000003)` + `ALIVE after resume`; KAT 80/0; `S3 ARMED`; Bochs `suspend to ram` 1 / `S3 resume vector` 1; resets 0, check_CR0 0, gate flood 0 |

Run records: `bochstest/run_p_*.meta.txt` for the tags above.

## 6. Artifacts

| file | size | sha256 |
|---|---|---|
| `out/Sse42HvDxe_RELEASE.efi` (canonical `tools/build_efi.ps1 -Target RELEASE`, tree `fba0f59`) | 292,256 B | `C2AC91A7832AF573B486DD3A561A4270048A1CE72D49A1BE37A210AD6BBCE617` |
| `bochstest/Sse42HvDxe_iommuwin3.efi` (production default: xAPIC, DropIoApic=FALSE) | 292,256 B | `23C1A147E85FB2F4845EDBADC1CAA8E763D1983D200A33B4B516487445911053` |
| `bochstest/Sse42HvDxe_iommlin.efi` (x2APIC profile, DropIoApic=TRUE) | 292,224 B | `3FADB00E8D22AA9A2827D298255D82349799E6858692E998022DE11960C10E01` |
| `bochstest/Sse42HvDxe_iommuclover.efi` (xAPIC, DropIoApic=TRUE) | 292,224 B | `2690E7EB4A2D99EAA2E828EDB651BD5161648549B8E27D30FCE3F2BEBD0CA6E2` |
| `bochstest/lb_iommuwin3.bin` (WinPE, hv only) | 292,272 B | `BB79D6179814ED808A2B8949A6EB80D27C3262B150B848B20E05117BB6CCDB6D` |
| `bochstest/lb_iommlin.bin` (Linux, kernel only) | 34,990,480 B | `D1FE5C29543C6286D5840BAB84D784B5D4FDDABE38DA0309B32F66E5B5148DD9` |
| `bochstest/lb_iommuclover.bin` (Linux, kernel only) | 34,990,480 B | `2446ED705ACF29537E66C0A9D73A2FCD4B4FC62194FA35E0FBD5459655EB1655` |
| `bochstest/lb_iommuclovers3.bin` (Linux S3, kernel+initrd) | 34,992,493 B | `2ADBF09E4740F626C0FD7568110A734CDD80354BE4830D440E1AEE8C1D4B11FC` |
| `symbols/kd/iommuwin2/com2_w_iommuwin2.out` (COM2, 680 s Windows run) | 45,659 B | `719406C9124DD4EEDAFE91C4FB59B08967F393D8ADC53393C36A587E0C046E00` |
| `symbols/kd/iommuwin2/kd_events.txt` (KD ACK client log) | 52,736 B | `A3EBF210096A9E5C66AD2C22C4C581C186CD39FBE66976A9FFD5027B32A6E76F` |
| `symbols/kd/iommuwin2/bochs_w_iommuwin2.log` (no resets/triple faults) | 7,389,756 B | `96A1A4EC407F3693E3E6C61D7DE397E5B25720932FA3F8B61BF1851E39F74CAB` |

The private-package binary differs from the canonical one by the embedded
package directory name (`Sse42HvIommu` vs `Sse42Hv`), as in earlier rounds.

## 7. What this means / next

* The **x2APIC claim is the IOMMU trigger**.  On a platform without VT-d
  there is no way to keep a *firmware-enabled* x2APIC and satisfy
  Windows: the HAL's native-x2APIC path requires interrupt remapping.
  A hypervisor that wants both must present itself as a Microsoft-compatible
  hypervisor so the HAL takes its "guest x2APIC" path
  (`HalpApicGuestX2Mode`), which is a much larger compatibility surface and
  is not implemented here.
* The default platform is now the firmware's own xAPIC platform.  Windows
  boots past `HalInitSystem` on it, loads its boot drivers and reaches user
  mode; no further bugcheck was observed.  The next Windows blocker (if
  any) is beyond that point and needs a longer or interactive run.
* Linux keeps the x2APIC-only profile by building with
  `PcdSse42HvForceX2ApicPlatform=TRUE` (plus
  `PcdSse42HvLinuxDropIoApic=TRUE` for the 6.10 vector-domain limitation).
  The profile is taken at driver entry, so it is Clover-safe.
