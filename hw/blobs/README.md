# Small, irreplaceable binaries

These are the binaries that are small enough for git (each well under 2 MB),
cannot be rebuilt from source without the exact proprietary/toolchain inputs,
and are needed to reproduce or identify a delivered image. (One exception is
`boot7`'s 3,584-byte start block, which **is** reproducible - precisely which
bytes are rebuildable is set out in [`../clover/README.md`](../clover/README.md)
§6.) Every file here is also listed in [`SHA256SUMS`](SHA256SUMS) and in the
top-level [`MANIFEST.md`](../../MANIFEST.md).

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
history; these files are kept because rebuilding requires the private EDK2
environment described in
`../duet/README.md` and because the exact `hw` PCD set is not a named commit.

## `duet/` - DUET firmware pieces

| file | bytes | role |
|---|---|---|
| `fv/DUETEFIMAINFV.Fv` | 1,048,576 | RELEASE DUET firmware volume (GenFds + PostBuild output; 16 x 64 KiB blocks) |
| `fv/Efildr20` | 495,616 | 32-bit DUET EFI loader (`mkduet.py` copies this as `EFILDR20`; page table at `0x73000`) |
| `fv/Efildr20Pure` | 469,277 | pure loader used by the CSM image (under the `0x73000` page-table offset) |
| `launcher/Sse42HvLauncher.efi` | 9,152 | `\EFI\BOOT\BOOTX64.EFI` launcher that loads and starts `Sse42HvDxe.efi` before bootmgfw |
| `launcher/NvTest_pad.efi` | 9,152 | test-only NV-variable probe app (never in the shipped FV) |
| `bootsector/Mbr.com` | 512 | DUET MBR; `mkduet.py` grafts the partition table |
| `bootsector/bs32.com` | 512 | upstream `DuetPkg/BootSector/bin/bs32.com` |
| `bootsector/bs32-vbr-fix.com` | 512 | `bs32.com` after the 22-byte VBR patch from `mkduet.py` |
| `bootsector/bootsect.com`, `bs16.com` | 512 each | stock DUET boot-sector stages, for comparison |
| `bootsector/Start32.com` | 4,096 | stock 32-bit start stage |

The FV and `Efildr20` are built from the **unified thirteen-patch
series** (master 0001-0009, native USB on request 0010, ATA/SCSI/NVMe and the
one-BlockIo-per-medium dedup rule 0011, OHCI 0012, the PCI function-0 scan 0013),
plus the no-media LUN, zero-`BlockSize` and FAT logical-sector-size corrections
in 0010.  The series also carries the **CSM low-memory shrink** in 0008: the INT13
bounce buffer drops from 17 to 4 pages, the transfer cap from `0xFE00` to `0x3E00`,
the 8259 redirect is kept, and the thunk region gets a 4-page floor - all
to hand the kernel 13 free sub-1-MiB pages for its real-mode trampoline (see
`hw/duet/patches/0008-*.patch` and `docs/CI.md`, "The boot matrix").  The pinned
SHA-256 digests are
`745AD0476CEFAD627F1729CE938E8C9F1CDAC6CE499BA9F3097470FBBC3130D3` (1,048,576 B,
16 x 64 KiB blocks - the six native storage drivers and the five gated USB
drivers do not fit the old 15-block envelope; no driver was dropped) and
`CCC5CD41D8B60EA30D1C61D3856FFDF00A2B681DF36B1D62AC1CA28D253FDA99` (495,616 B);
`Efildr20Pure` is
`66B9E128CA5B965D767EFA84736DBACDB9D2899347BC782020F388B856C04160` (469,277 B).
The loader is 495,616 B because the page table sits at `0x73000` (absolute
`0x93000`, ending at `0x99000`) instead of the nine-patch `0x70000`; patch 0011
carries that offset in `GenPage` and in the three `St*_64.com` boot stubs.
`Efildr20Pure` is 469,277 B, 1,763 B under the offset.
The release gate assembles the boot image from this `Efildr20` plus the
driver/menu built by the same commit and records the image hash in the release;
the boot-image hash is not pinned here because it is not a DUET artifact.

The FV and loader were the exact inputs used to build
`out\Sse42Hv_DUET_csm_final.img`; the image is 639,959,040 bytes and its current SHA256 is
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
(hash differs); keep both. The **first 0xE00 bytes** (the start block) are
identical across r4428, r4961 and the r5176 package,
SHA256 `DDD0FD82FA0D452BB9C516B282910D4ECA331AEE02195F485F6911CA185250DB`; only
the payload from `0xE00` onward differs.

### What is rebuildable, and what is not

Full details, recipe and verification are in [`../clover/README.md`](../clover/README.md) §6.

| part | size | rebuildable? |
|---|---|---|
| `boot7` start block, bytes `0x00..0xDFF` | 3,584 | **yes** - from `CloverEFI/BootSector/bin/Start64H4.com` + `efi64.com3` + `GenPage` (the tree's own build pipeline), then byte `0xA9` set to `'7'`. Reproduces the stock block byte-for-byte. |
| `boot7` payload, bytes `0xE00..end` | 446,464 | **no** - it is the release's own compressed `EfiLoader/DxeIpl/DxeMain/DUETEFIMAINFVX64`. A build from the pinned post-r5176 trunk produces a different payload. |
| `CLOVERX64.EFI` (both releases) | 740,032 / 926,752 | **no** - never rebuilt; the pinned tree's `Clover.dsc` compiles the application out and no `CLOVERX64.efi` exists in `Build/`. |

The instrumented trace loaders were made by rebuilding the start block and
splicing the stock payload from `0xE00`; the two worked examples
(`boot7trace_lo` 450,048 B `2C291136...`, `boot7trace_hi` 482,816 B
`4A0E196E...`) are **not preserved** - their `tmp\v62\` images were deleted and
the hashes are quoted from the trace-loader investigation.

### Hardware status

**Neither of these two binaries has ever run on the target board.** r4428 and
r4961 are Bochs-proven candidates only: the `out/Sse42Hv_Clover_OLD*.img`
variants built from them were probed under Bochs and never burned. The Clover
release that did run on the P5G41T-M LX is **r5176**, and it **failed** (printed
its `7` marker, reset in under a second). Do not describe r4428/r4961 as a
validated fallback; the board's high-water mark is plain DUET reaching
`WELCOME TO EFI WORLD!`. See [`../../README.md`](../../README.md) §8 and
[`../clover/README.md`](../clover/README.md) §7.


## Why these and not the images

Each file above is <= 1,048,576 bytes except the Clover `CLOVERX64.EFI` files
(<= 926,752) and the FV (1 MiB). Committing them adds ~6.3 MB to git, which is
acceptable; committing the 610 MB-1 GB images would not be. The images are
recorded by SHA256 and rebuild recipe in `MANIFEST.md` / `MANIFEST.sha256`
instead.

## History notes

* The FV and `Efildr20` were rebuilt on 2026-12-21 with the unified
  thirteen-patch series (the CSM low-memory shrink in 0008 and the 0011 loader
  offset change were part of that rebuild).
* `out\Sse42Hv_DUET_csm_final.img` predates the 2026-12-07 rebuild.
* The hypervisor repo history for the shipped v57d/delivered images is
  `work\Sse42HvDxe_hw` at `aeeac4b` / `a40c856`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-21 | 2d47092 | blobs: re-pin the DUET pair rebuilt with the 8259 redirect restored - earlier FV/loader pins: `AFD9A29B...`/`06BF6CB5...` (reverted read-only INT13 attempt), `E64FBF2E...`/`D26888A4...` (seven-patch series), `7D32DA0D…`/`311E951C…` (before the PCI-VGA fix) |
| 2026-12-21 | 41019f8 | blobs: re-pin the DUET pair rebuilt from the CSM-shrink patch series |
| 2026-12-11 | 2a56b09 | duet: publish a sane BlockSize for a no-media USB LUN |
| 2026-12-11 | 6fbeb18 | docs: make the repin's own numbers add up, and describe the merged [D] page |
| 2026-12-10 | 3ba9799 | duet: publish no-media LUNs as empty, refuse short FAT BPB |
| 2026-12-10 | 0072853 | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-09 | caa1d41 | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
| 2026-12-09 | 5abb4dc | feat(duet): unify the patch series, rebuild the FV, and dedup the block devices |
| 2026-12-09 | 99f0f05 | feat(duet): re-land the INT13 BlockIo path read-write, with the NVF gate |
| 2026-12-08 | f5eec94 | revert(duet): read-only BlockIo breaks config, install and NV writes |
| 2026-12-08 | a8cee0f | feat(duet): one storage path - INT13 BlockIo, native USB/ATA stacks pruned |
| 2026-12-07 | c3d198d | fix(duet): initialise the BiosVideo thunk IRET EFLAGS word |
| 2026-12-06 | b9a355d | docs: correct the Clover hardware record and what is rebuildable - replaced an earlier blanket "cannot be rebuilt" statement |
| 2026-12-06 | 906766c | hw/blobs: add small irreplaceable binaries and the large-artifact manifest |
