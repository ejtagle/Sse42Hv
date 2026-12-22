# hw/ - the hardware, DUET, Bochs and documentation work

The hypervisor itself lives at the repository root and in `docs/`,
`Sse42HvSerialLib/`. This directory preserves the *rest* of the project: the
DUET firmware modifications, the CSM block driver, the USB Bochs rig, the
evidence write-ups and the small binaries that are hard to rebuild.

```
hw/
  duet/       patches against edk2-stable201808, build/probe scripts, README
  bochs/      USB-enabled Bochs config diff, VS2019 project files, prebuilt exe
  docs/       out/*.md evidence docs + the workspace docs\ archive
  clover/     Clover + OpenCorePkg baselines, patch series, boot7 recipe
  blobs/      small irreplaceable drivers/FV/boot sectors/Clover binaries
```

Start with:

* [`duet/README.md`](duet/README.md) - exact upstream tag, the thirteen patches and
  what each one fixes, the bs32 VBR patch, and the full build recipe.
* [`bochs/README.md`](bochs/README.md) - the pinned Bochs 3.1.devel baseline,
  the **eighteen-patch series** in `bochs/patches/`
  that adds the remote debugger pipe, the VGA/keyboard/log-ring remote control,
  the ACPI S3 waking vector, the Merom CPU model, the USB backing-image swap,
  the adapter-side framebuffer capture and the read-only ICH7 SPI flash
  controller, the two `config.h` variants, and how to rebuild the executable.
* [`toolchain/README.md`](toolchain/README.md) - every external tool the build
  needs (ACPICA/IASL, NASM, Python 2.7, Perl, m4/flex/bison, MSVC) with version,
  hash and whether we patch it. Only ACPICA is patched; the patch is in
  `toolchain/patches/`.
* [`clover/README.md`](clover/README.md) - the pinned Clover post-r5176 trunk
  and OpenCorePkg fork (1.0.9): supplied-archive
  hashes, the **six-patch** Clover series in `clover/patches/`, the verified
  `boot7` start-block recipe, and which bytes of the old release binaries are
  actually rebuildable.
* [`docs/README.md`](docs/README.md) - what the DUET/CSM/USB/thunk evidence
  documents record and which hashes in them are stale.
* [`blobs/README.md`](blobs/README.md) - every committed binary with its role
  and SHA256.
* [`../MANIFEST.md`](../MANIFEST.md) - every **large** artifact that is not in
  git, with size, SHA256 and a rebuild recipe; [`../MANIFEST.sha256`](../MANIFEST.sha256)
  is the machine-readable list.

## What is deliberately not here

The 610 MB-1 GB disk images, the EDK2/Clover/Bochs upstream trees, the
Microsoft WinPE payloads and the build environments are not in git. They are
listed and hashed in `../MANIFEST.md` / `../MANIFEST.sha256`. The rule is:
**text, patches, docs and small irreplaceable binaries go in git; large
artifacts get a manifest entry and a rebuild recipe.**

The build scripts under `hw/duet/scripts/` and `tools/` hardcode the original
absolute workspace root, `C:\Users\ejtagle\Documents\deepseek-harness\default-workspace`,
because they were preserved as used. Either recreate that layout or edit the
`ROOT` / `WORKSPACE` variables.

## Provenance in one paragraph

The DUET work is a set of edits on `tianocore/edk2` tag `edk2-stable201808`,
captured as six `git apply` patches. The CSM block driver
is a self-contained subset of Intel's CSM `BlockIoDxe`; the launcher and the
NV runtime-flush hooks are ours. The Bochs executable is a local MSVC 2019
build of a 3.1.devel tree with USB host controllers and the debugger enabled;
the config and project files are committed, the whole source tree is not. The
Clover r4428/r4961 binaries are prebuilt `CLOVERX64.EFI` + `boot7` extracted
from the old v2.4k payloads; they were never run on hardware (only the failing
r5176 was), and only `boot7`'s 3,584-byte start block is rebuildable from the
pinned Clover tree (recipe in `clover/README.md`). The documentation is the
`out/*.md` evidence set plus the previously unversioned workspace `docs\`
archive.

## History notes

* The pinned Bochs 3.1.devel baseline is upstream commit `8012eb41a`; the pinned
  Clover trunk is `f9e97c85b` and the OpenCorePkg fork is `c13ae0ff` (1.0.9);
  the DUET work is edits on `tianocore/edk2` tag `edk2-stable201808` at commit
  `cb5f4f45`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-10 | 0072853 | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-09 | caa1d41 | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
| 2026-12-09 | 5abb4dc | feat(duet): unify the patch series, rebuild the FV, and dedup the block devices |
| 2026-12-09 | 99f0f05 | feat(duet): re-land the INT13 BlockIo path read-write, with the NVF gate |
| 2026-12-09 | 6e667c3 | bochs: patch 0010 - SVM harness fidelity (HSAVE page, VMRUN intercept) |
| 2026-12-08 | f5eec94 | revert(duet): read-only BlockIo breaks config, install and NV writes |
| 2026-12-08 | a8cee0f | feat(duet): one storage path - INT13 BlockIo, native USB/ATA stacks pruned |
| 2026-12-08 | 2719d22 | feat(bochs): ICH7 SPI flash controller, and the rung-1 readback arm that proves it |
| 2026-12-07 | c3d198d | fix(duet): initialise the BiosVideo thunk IRET EFLAGS word |
| 2026-12-06 | d3a4473 | hw/clover: pin the Clover and OpenCorePkg baselines, recover the Clover patch series |
| 2026-12-06 | 3489272 | hw: recover the Bochs source modifications as a five-patch series |
| 2026-12-06 | da5a2d3 | licence: correct authorship and adopt the emulation-disclosure licence |
