# Small, irreplaceable binaries

These are the binaries that are small enough for git (each well under 2 MB),
cannot be rebuilt from source without the exact proprietary/toolchain inputs,
and are needed to reproduce or identify a delivered image. Every file here is
also listed in [`SHA256SUMS`](SHA256SUMS) and in the top-level
[`MANIFEST.md`](../../MANIFEST.md).

Disk images, firmware volumes used only as per-run test fixtures, WinPE
payloads and upstream source trees are **not** here; see `MANIFEST.md`.

## `hypervisor/` - Sse42HvDxe builds

| file | bytes | sha256 (first 16) | role |
|---|---|---|---|
| `Sse42HvDxe_hw_hw.efi` | 574,784 | `F0C59473CFA9FA22` | **the shipped driver** referenced by `out\Sse42Hv_DUET_csm_final_README.md` (profile `hw`, SHA `F0C59473...FC88`) |
| `Sse42HvDxe_hw_entry_npm.efi` | 581,248 | `F29157B30790E28B` | nested-PM + entry-launch experiment (`PcdSse42HvThunkNestedPm=TRUE`, `PcdSse42HvLaunchAtEntry=TRUE`); **not** shipped |
| `Sse42HvDxe_hw_diag.efi` | 583,008 | `B024533D2AF30CB8` | `diag` profile used for the hardware diagnostics; README's hash `802AB659...` is stale |
| `Sse42HvDxe_v57d_RELEASE.efi` | 312,224 | `9CAABDB695AD4FFF` | v57d release driver (`out\Sse42HvDxe_RELEASE.efi`), the basis of the v57d image and `docs/V57D_PANIC_AND_ENTRY.md` |

The `hw_hw` binary matches the hash quoted in the final DUET README exactly:
`F0C59473CFA9FA22CE1264530288E3F28487B6F0E3388D3CC206BA231117FC88`.
The source for the shipped v57d/delivered images is in the hypervisor repo
history (`work\Sse42HvDxe_hw` @ `aeeac4b` / `a40c856`); these files are kept
because rebuilding requires the private EDK2 environment described in
`../duet/README.md` and because the exact `hw` PCD set is not a named commit.

## `duet/` - DUET firmware pieces

| file | bytes | role |
|---|---|---|
| `fv/DUETEFIMAINFV.Fv` | 1,048,576 | RELEASE DUET firmware volume (GenFds + PostBuild output) |
| `fv/Efildr20` | 483,328 | 32-bit DUET EFI loader (`mkduet.py` copies this as `EFILDR20`) |
| `fv/Efildr20Pure` | 454,299 | pure loader used by the CSM image (under the 0x70000 limit) |
| `launcher/Sse42HvLauncher.efi` | 9,152 | `\EFI\BOOT\BOOTX64.EFI` launcher that loads and starts `Sse42HvDxe.efi` before bootmgfw |
| `launcher/NvTest_pad.efi` | 9,152 | test-only NV-variable probe app (never in the shipped FV) |
| `bootsector/Mbr.com` | 512 | DUET MBR; `mkduet.py` grafts the partition table |
| `bootsector/bs32.com` | 512 | upstream `DuetPkg/BootSector/bin/bs32.com` |
| `bootsector/bs32-vbr-fix.com` | 512 | `bs32.com` after the 22-byte VBR patch from `mkduet.py` |
| `bootsector/bootsect.com`, `bs16.com` | 512 each | stock DUET boot-sector stages, for comparison |
| `bootsector/Start32.com` | 4,096 | stock 32-bit start stage |

The FV and loader are the exact inputs used to build
`out\Sse42Hv_DUET_csm_final.img`; the image is 639,959,040 bytes and its current
SHA256 (after the NV-write regeneration) is
`D1E656ED8B718C2DA59D41902FE604B19E5F882C7DBF3465D217F80E779F11BD`.
The old `out\Sse42Hv_DUET_csm_final.sha256.txt` records the pre-regeneration
hash; use the manifest.

`bs32-vbr-fix.com` was generated from the committed `bs32.com` with the exact
byte edits coded in `../duet/scripts/mkduet.py`; only bytes `0x08C..0x0A1` and
`0x0B0..0x0B1` differ.

## `clover/` - prebuilt Clover r4428 and r4961

| file | bytes | sha256 (first 16) |
|---|---|---|
| `r4428/CLOVERX64.EFI` | 740,032 | `7FF61BB1A92686B8` |
| `r4428/boot7` | 450,048 | `728A84A534BD53B0` |
| `r4961/CLOVERX64.EFI` | 926,752 | `DD97A6B41FB59923` |
| `r4961/boot7` | 450,048 | `F298D4E30E0B7638` |

Provenance: extracted from the old Clover v2.4k ISO/BDU payloads that were
unpacked under `tmp\oldclover` during the Clover investigation
(`iso4428` from the r4428 BDU bundle, `iso4961` from
`CloverISO-4961.tar.lzma`). These releases are hard to obtain now, which is why
the small prebuilt `CLOVERX64.EFI` and `boot7` are kept. The newer r5176
release tree (`clover_src\CloverV2-5176`, prebuilt `CLOVERX64.EFI` 1,533.1 KB
and `boot7` 439.5 KB) is upstream and was not copied; it is listed in the
manifest.

`boot7` is identical in size between the two releases but **not** byte-identical
(hash differs); keep both.

## Why these and not the images

Each file above is <= 1,048,576 bytes except the Clover `CLOVERX64.EFI` files
(<= 926,752) and the FV (1 MiB). Committing them adds ~6.3 MB to git, which is
acceptable; committing the 610 MB-1 GB images would not be. The images are
recorded by SHA256 and rebuild recipe in `MANIFEST.md` / `MANIFEST.sha256`
instead.
