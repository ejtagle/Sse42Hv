# Manifest: what is in git, what is not, and how to rebuild it

This repository versions the **source, scripts, patches, documentation and
small binaries** of the Sse42Hv project. The multi-gigabyte disk images,
upstream source trees and build environments are deliberately **not** in git.
This file is the bridge: every large artifact is named, sized, hashed and tied
to a rebuild recipe.

Paths in this inventory are relative to the workspace
root, `C:\Users\ejtagle\Documents\deepseek-harness\default-workspace`.

Two files:

* `MANIFEST.md` (this file) - human-readable inventory, provenance and rebuild
  recipes.
* [`MANIFEST.sha256`](MANIFEST.sha256) - machine-readable SHA256 list for all
  89 large artifacts below (20.74 GB total). Format is `sha256  <path>` relative
  to the workspace root, so `sha256sum -c MANIFEST.sha256` works from there
  (`Get-FileHash` on Windows).

> **Hashes in `out\*.sha256.txt` are stale.** Several files were regenerated
> after those snapshots were written (notably
> `out\Sse42Hv_DUET_csm_final.img` after a read-only probe let DUET write its
> NV store back through Bochs). `MANIFEST.sha256` is authoritative.

---

## 1. Committed in this import

| path | contents | size |
|---|---|---|
| `tools/` (root, 190 files) | all build scripts (`build_v*.ps1`, `build_hw.ps1`, `build_efi.ps1`, ...), KD tooling (`kd_ack.py`, `kd_cpuprobe.py`, `win_syms.py`, `crash_detect.py`, `merge_audit.py`), FAT/image tools, probe scripts, small probe `.bin`s, `backup/hw/s3/S3Resume.c.preWin` | 1.4 MB |
| `tools/bochstest/` | 107 rig `.ps1` drivers + `sse42hv.bochsrc`; `par/` runner scripts, 163 JSON specs and 38 claim files | 0.9 MB |
| `hw/duet/` | six `git apply` patches against `edk2-stable201808`, `series`, README, 32 build/probe scripts and helpers, `bs32.dis.txt`, build provenance | 0.4 MB |
| `hw/bochs/` | USB-enabled Bochs `config.h`, `config-usb.diff`, `bxversion.h`, VS2019 project files, README and the 2.5 MiB prebuilt `bochs-3.1-usb-uhci-ehci-ohci.exe` | 2.5 MB |
| `hw/docs/` | all `out/*.md` + `out/*.txt` evidence docs (36 files) and the 129-file workspace `docs\` archive | 1.8 MB |
| `hw/blobs/` | 18 small, irreplaceable binaries: 4 hypervisor drivers, DUET FV/loaders/launcher/boot sectors, Clover r4428/r4961 `CLOVERX64.EFI`+`boot7`; plus README and `SHA256SUMS` | 6.3 MB |
| `hw/install/` | the GPT/ESP install feature: `gptstage1.asm` (446-byte stage 1), the two generators, `mkgptdisk.py` (offline GPT/ESP image builder and verifier), `probe_gptboot.py`, the installer (`Sse42HvInstall.c/.h`) and its README - plus two **generated** headers carrying the exact stage-1 and ESP-VBR bytes | 0.3 MB |

The committed payload is about **14 MB**, almost all text. Every binary in
`hw/blobs/` is <= 1 MiB except the two Clover `CLOVERX64.EFI` (740,032 and
926,752 B).

## 2. Large artifacts: key deliverables

### 2.1 DUET / CSM images (610.31 MiB each)

All four are 1,249,920-sector FAT32 disk images built by the same
`hw/duet/scripts/build_image.cmd` + `mkduet.py` pipeline; they differ in the
DUET firmware volume/PCDs and the hypervisor driver in the root directory.

| artifact | bytes | sha256 | what / rebuild |
|---|---|---|---|
| `out/Sse42Hv_DUET.img` | 639,959,040 | `FA93659888AE7E25AB874085E48A996D0EDC4A334ECAE4029B2C387FCFA59E47` | base DUET image (before the CSM block driver), profile `hw_hw`. Rebuild: `build_duet_rel.cmd` -> `build_fv.cmd` -> `build_image.cmd` with `DUET_DRIVER=hw/blobs/hypervisor/Sse42HvDxe_hw_hw.efi` |
| `out/Sse42Hv_DUET_csm.img` | 639,959,040 | `9C78AE8ABD0406E518FDD225BED8C9F42DE2A74F7BDDCD894FD8D81AC45E2062` | first CSM image (adds `BiosBlockIoDxe`, launches at driver entry; hangs after `VMLAUNCH`). Rebuild: same, with `PcdSse42HvLaunchAtEntry=TRUE` and `BiosBlockIoDxe` in the FV |
| `out/Sse42Hv_DUET_csm_ebs.img` | 639,959,040 | `C8E06D9D5C0985D999AEBFF669C7462AB4F99B6E4BA28E0BA21EC4503EEB79FE` | CSM + launch deferred to `ExitBootServices`, **before** the VM86 HLT fix (`Sse42Hv_DUET_csm_ebs_README.md`) |
| `out/Sse42Hv_DUET_csm_final.img` | 639,959,040 | `D1E656ED8B718C2DA59D41902FE604B19E5F882C7DBF3465D217F80E779F11BD` | **final deliverable**: HLT fix + EBS-default launch, shipped driver `F0C59473...FC88`. Rebuild from `work/Sse42HvDxe_hw` with `-Profile hw`, RELEASE FV, `Efildr20Pure`, WinPE payload; the README documents that byte-identity was not reproduced after the NV-write regeneration |

Note: `out/Sse42Hv_DUET_csm_final.sha256.txt` still says
`C144E6AB...6F02` (pre-regeneration). The manifest hash is current.

### 2.2 Clover images (1,074,790,400 B = 1025 MiB each)

| artifact | bytes | sha256 | what / rebuild |
|---|---|---|---|
| `out/Sse42Hv_Clover_OLD.img` | 1,074,790,400 | `05CD2659AB3F2FC927318B700897868612EE4F670A4BBE9E782AE615D3C0FEA7` | Clover r4428 boot chain + Sse42Hv driver, base layout |
| `out/Sse42Hv_Clover_OLD_boot0ss.img` | 1,074,790,400 | `5CF2CDAD864FC89EB18156F3450AC85AB881A15B547E6926A9D53DE46A5A59EE` | boot0/boot-sector variant used to isolate the Clover chain |
| `out/Sse42Hv_Clover_OLD_boot1f32alt.img` | 1,074,790,400 | `80D618180436E0FD89EB179703DBF637BA4E884C5CEEB25637E7388FAB1B16FD` | alternate FAT32 boot-sector variant |
| `out/Sse42Hv_Clover_OLD_LBA.img` | 1,074,790,400 | `3115FA967A0FDABD6D440F3E886DA3412E3D92429D30BFEB8F2037D5C782D190` | LBA-forced variant |
| `out/Sse42Hv_Clover_OLD_r4961.img` | 1,074,790,400 | `0E1AB5323B8E29A5CD632729105248C84544F9EE57C9AD6F2445F1FF3DB284D4` | same image with the r4961 `CLOVERX64.EFI`/`boot7` from `hw/blobs/clover/r4961` |

Rebuild: `out/Sse42Hv_Clover_OLD_README.md`, the scripts under `tools/`
(`make_clover_*.py`, `clover_s3_boot7.py`, `make_clover_s3.py`) and the
committed r4428/r4961 binaries. The upstream Clover build trees are not
committed (section 3.2).

### 2.3 USB stick images and ISO

| artifact | bytes | sha256 |
|---|---|---|
| `out/Sse42Hv_USB.iso` | 538,804,224 | `B63A50C228D5D5B56C41409A7702F93E110BB1E5DE2199D9B5F34D8B67F57125` |
| `out/Sse42Hv_USB_v62_check.img` | 537,919,488 | `031204F1CB6E39CA17AD335B1AA028FCF5FE092C07BF386B8C5B0D90C1E8E78E` |
| `out/Sse42Hv_USB_v62_safe1.img` | 537,919,488 | `0AA53388004E273129B9189A45D611E052A34F41694206679E3D597269AE1C5C` |
| `out/Sse42Hv_USB_v62_safe4.img` | 537,919,488 | `DCE0BA72CB9D13067B61374D6E2F1072BA275C19D9B1CAD78572C5AE6F22F9E2` |
| `out/Sse42Hv_USB_boot7trace_hi.img` | 537,919,488 | `A60508B2DA84ABFD818CBB542E101D934F1D77E3C064B9F6A196AC77DFC18426` |
| `out/Sse42Hv_USB_boot7trace_lo.img` | 537,919,488 | `5413F72170928BEE3AF0FBC9A396E6AB511598962B68602ACAC32D77DA97AF2A` |
| `out/Sse42Hv_USB_chain_bigstub450k.img` | 537,919,488 | `2EDCBB2A4E34BB45C5A261F1EE251C530133C9CAD6E2C938FBFF2EEB2EEA9952` |

What they are: the v58-v62 USB boot-chain lineage, each an intermediate
measured step (the READMEs `out/Sse42Hv_USB_*_README.md` explain the
differences and quote the probe output). Rebuild with the `make_clover_*` /
`clover_s3_boot7.py` scripts plus the corresponding `bochstest/Sse42HvDxe_*.efi`
profile. Only the r4961/final DUET images are design deliverables.

### 2.4 bochstest master and rig images

| artifact | bytes | sha256 | what / rebuild |
|---|---|---|---|
| `bochstest/winpe_m2_pristine.img` | 538,804,224 | `55FD134B05B36B58EFBD92AEE5C46884C8DD545551E5238DB83AAE0AAB7884AD` | pristine WinPE disk, master for every Windows rig |
| `bochstest/winpe_m2_kd.img` | 538,804,224 | `DDC70CE814CA84FE45870A86CD14377C518BF740E21FE254BA0F8E0C12DF5F13` | WinPE master with KD/WinDbg bootstrap |
| `bochstest/clover_n_s3_master.img` | 330,301,440 | `7955FD3FA36D19906D1E353F8D54EBFE49D2D8497B24421EE5953C24EFEA237D` | Clover + S3 rig master |
| `bochstest/usb_hw.img` | 538,804,224 | `AA6DA018DBE0D2ED0E2EC18346B436DC5DA3C8DB7ED9A07CCECE28A9106CAC7B` | hardware USB image |
| `bochstest/usb_legacy_exact.img` | 639,959,040 | `DB86AAB97F8C0DFF8125F9761CC3AB021C695777F805CC79E7B5DE2FFFA52CD1` | legacy BIOS USB, exact copy |
| `bochstest/usb_legacy_hwtest.img` | 639,959,040 | `CC5EFDAF4686F72B0D6FAC6D818F5B9FC93B64351E39EBED456FA73814A9BABD` | legacy USB hardware test |
| `bochstest/usb_legacy_panic.img` | 639,959,040 | `6B723DC1E4CA0686BA2AF3DB8FD6A60CE9ADB537686923B012A73AE944B3716D` | legacy USB panic capture |
| `bochstest/usb_legacy_test.img` | 639,959,040 | `6CF2CB2F38C18E8DA6C120E834EE5AD59C9706CBB7F23246F6BB038CB743C751` | legacy USB probe |
| `bochstest/v58_chain_boot6.img` | 537,919,488 | `46928E153F0F7C8BF805E5BA25FFD54B87123AD15A66352D4198F7C4AE71ED10` | v58 chain, boot6 payload |
| `bochstest/v58_chain_drv.img` | 537,919,488 | `3189F61FA23A57C238A850FF959DBB75578771B13FDC6D4F0EC32BC3B8B320C6` | v58 chain, driver payload |
| `bochstest/v58_chain_marker.img` | 269,484,032 | `6F0EAC6D24B7220CBD3F41B79E431F82851A3E6B669F062FDC7E65D3CE0D0C5B` | v58 chain, marker image |
| `bochstest/v58_chain_nodrv.img` | 537,919,488 | `3B7D7CA86C6B8F71A67ED6826795B6EFDD9DB8F5E7B918343918A0E3D7C35346` | v58 chain, no-driver control |
| `bochstest/par/usb_legacy_exact_legacyexact.img` | 639,959,040 | `5E0F0CD94FB051366987171307C15AD7359DA4D34BC4AB85A30FF87DCFA03C1E` | parallel-pool copy of the legacy-exact run |
| `bochstest/par/v58_chain_nodrv_v58p_nodrv.img` | 537,919,488 | `9CB53F32A31A6D73DCC2C8C0D27335B83971036E61C6B7C96F2987BA4E0C93E3` | parallel-pool copy of the v58 no-driver run |

Rebuild: `tools/mk_winpe_usb.py`, `tools/make_clover_*.py`,
`tools/clover_s3_boot7.py`, and the rig scripts; the WinPE input is the
Microsoft `work/duet/winpe` tree (section 2.5). The exact per-image command is
in the matching `bochstest/*.meta.txt` / `*.out` / `*.summary.txt` and
`bochstest/par/specs/*.json`.

### 2.5 DUET/CSM rebuild inputs (WinPE + final probe image)

| artifact | bytes | sha256 | what |
|---|---|---|---|
| `work/duet/probe_csm/fincheck.img` | 639,959,040 | `70B2FE312BDA8DDC36E101598F9960C0191BFE621ABFAC87F1F9C4AC3D5AD0A4` | the `fincheck` probe image from the nested-PM round (source of `Sse42Hv_DUET_csm_final.img`) |
| `work/duet/winpe/SOURCES/BOOT.WIM` | 340,134,390 | `FBCBDB1C6651AB3A69384E9D4F95F2C02321318603849453B252E21E827C8197` | Microsoft WinPE boot image embedded by `mkduet.py` |
| `work/duet/winpe/EFI/MICROSOFT/BOOT/BOOTMGFW.EFI` | 2,756,512 | `34347D4B7E1683F981D7B45CA660D32D9BF1CAC3A20F5FDFEFF6049F49A5384A` | Windows Boot Manager payload |
| `work/duet/winpe/BOOT/BOOT.SDI` | 3,170,304 | `CD2C00CE027687CE4A8BDC967F26A8AB82F651C9BECD703658BA282EC49702BD` | WinPE SDI |

The full `work/duet/winpe` tree is 330 MB. These Microsoft binaries are
proprietary and are **not** committed; `mkduet.py` needs them to build the
image. Their hashes identify the exact payload.

### 2.6 Rig firmware fixtures in `out/`

`out/OVMF*.fd` (11 files, 3.5-4 MB each), `out/MEMFD.fd` (15.5 MB) and
`out/OVMF_CODE.fd` (3.48 MB) are per-rig firmware volumes, not project source.
`out/xsave/*.bin` (4 files, ~34.98 MB each) are XSAVE lifeboat disk images.
Every one is in `MANIFEST.sha256` with its full hash:

```
out/MEMFD.fd
out/OVMF.fd
out/OVMF_B5.fd
out/OVMF_CODE.fd
out/OVMF_LB.fd
out/OVMF_LBv.fd
out/OVMF_Loader.fd
out/OVMF_Madt.fd
out/OVMF_S3.fd
out/OVMF_SelfTest.fd
out/OVMF_Sse42Hv.fd
out/OVMF_TC.fd
out/xsave/lb_xsln.bin
out/xsave/lb_xsln3.bin
out/xsave/lb_xsls3.bin
out/xsave/lb_xsls3c.bin
```

Rebuild with `tools/build_ovmf.ps1`, `tools/bochstest/xsave_build.ps1` and the
matching rig script; the OVMF tree is `edkenv/edk2` (not committed).

`out/Clover_r4961_BDU.zip` (4,243,419 B, SHA256
`D95F4652563D9BF840CBC38B8834481F5AD5CBC5908BBA55FAFA5EBD388C52CE`) is the
Clover BDU r4961 installer archive from the same lineage as the r4961 binaries.
It is kept only as a manifest entry because the 4 MB archive is not needed to
rebuild the image and its provenance is less clear than the extracted
`CLOVERX64.EFI`/`boot7` (see Ambiguity).

### 2.7 Lifeboat containers (`bochstest/par/lb_*.bin`)

35 files, 33.6 MB each (1.08 GB total), format
`'SSE4' | hv_size | kernel_size | initrd_size | hv | kernel | initrd`.
Each is a hypervisor + self-contained Linux EFI payload for one rig
(`lb_ebs_*`, `lb_fin_*`, `lb_hw_*`, `lb_v52_*`, `lb_v53_*`, `lb_v54_*`,
`lb_v56_*`). Full SHA256 for all 35 is in `MANIFEST.sha256`.

Rebuild:

```bat
python tools\mk_container.py bochstest\par\lb_fin_kat.bin ^
  --hv bochstest\Sse42HvDxe_hw_diag.efi --kernel <LifeboatLinux.efi>
```

The Lifeboat Linux UKI (self-contained EFI) is not preserved; the source
kernel tree is `linux-6.10.14` (only `arch/` is present) and `work/linux`
contains `vmlinuz64.bin` (7.8 MB). This is one of the ambiguous inputs in
section 5.

---

## 3. Large trees and build environments (not committed)

These are directories, not single artifacts; sizes are the on-disk totals.
None is needed in git, but their provenance matters.

### 3.1 EDK2 / DUET

| tree | size | status |
|---|---|---|
| `work/duet/edk2-201808` | 776 MB, 25,500 files | upstream clone at `edk2-stable201808` + our 34 modified + 39 new files. **Our diff is the thirteen patches in `hw/duet/patches`**; the clone itself is reproducible with `git clone` + `git apply` |
| `work/duet/bt32` | 40 MB | frozen EDK2 BaseTools binaries (`GenFds.exe`, `GenFw.exe`, ...) used by `build_fv.cmd`. Upstream EDK2 BaseTools build output; replaceable by building BaseTools from the same tag |
| `work/duet/py27` | 57 MB | Python 2.7 runtime for GenFds/PostBuild; replaceable |
| `work/duet/vsroot` | 2.9 GB | Visual Studio 2019/2015 toolchain subset; replaceable |
| `work/duet/msvc_x86`, `msvc_x64` | 52 / 63 MB | MSVC toolchain copies; replaceable |
| `work/duet/bochs_usb` | 110 MB, 2,121 files | Bochs 3.1.devel source + local VMX/APIC diagnostics + `obj-release` build. Config diff + project files + prebuilt exe committed; **source tree not committed** (see Ambiguity) |
| `work/duet/probe_csm` | 4.96 GB | per-run probe outputs (`*.img`, `bochs_*.log` up to 1.8 GB). Only `fincheck.img` is in the manifest; the rest is test output |
| `work/duet/winpe` | 330 MB | Microsoft WinPE payload; proprietary, hashes in section 2.5 |
| `work/duet/probe`, `cltest`, `tmp`, `__pycache__` | 3.6 MB + small | probe outputs/scratch; not preserved |

### 3.2 Clover

| tree | size | status |
|---|---|---|
| `clover_src` | 17 MB | CloverV2-5176 prebuilt tree (`CLOVERX64.efi` 1,533.1 KB, `boot7` 439.5 KB) + utils. Upstream release; not committed, but r5176 is easy to re-download |
| `clover_new` | 583 MB | `CloverBootloader-master` + `OpenCorePkg-master` sources; upstream, large |
| `clover_master` | 68 MB | `clover-master` source tree; upstream |
| `cloverbuild` | 256 MB | Clover build area with `edk2/` + `s3fw/`; generated |

The prebuilt r4428/r4961 binaries are the only hard-to-replace pieces; they
are committed in `hw/blobs/clover/`. **Only `boot7`'s 3,584-byte start block is
rebuildable from source** (and it is byte-reproducible); the payload and both
`CLOVERX64.EFI` are opaque, and r4428/r4961 were never run on hardware - see
`hw/clover/README.md` §6-7.

The upstream baselines are pinned in [`hw/clover/README.md`](hw/clover/README.md):

| baseline | supplied archive SHA256 |
|---|---|
| `CloverBootloader-master` (post-r5176 trunk) | `C4BD837738FA311800A7B27DB0ADD3EC943FC289B5DF728AD4CB4A3651BC70AC` |
| `OpenCorePkg-master` (Clover fork, 1.0.9) | `6696699419568191056582183407010F779BF898CFD9A6D31F3A48B609C034E7` |

They are unmodified apart from the six patches in `hw/clover/patches/`
(11 files). The digest rows below hash the *working* `clover_*` trees with the
section 3.4 formula, which is not the same as the archive digests quoted in
`hw/clover/README.md` §1; use the README digest to verify an archive, these to
verify a working tree.

### 3.3 Environments and scratch

| tree | size | reason not committed |
|---|---|---|
| `edkenv` | 1.80 GB | EDK2 build environment used by `build_hw.ps1`; rebuildable, contains `Build/` outputs |
| `symbols` | 1.01 GB | pruned KD/Windows symbol evidence; too big, not source |
| `tmp` | 963 MB | scratch, including `tmp/oldclover` (source r4428/r4961 ISOs/logs). The binaries extracted from it are committed; the rest is disposable |
| `tools/perl` | 987 MB | vendored Perl distribution; replaceable download |
| `tools/cygwin` | 8.3 MB | vendored Cygwin subset; replaceable |
| `tools/nasm-3.02` | 2.8 MB | NASM 3.02 used to build DUET/EDK2; archived upstream, could be committed if desired |
| `acpica_obj` (3 MB), `iasl_stage` (3 MB), `openssl_stage` (122 MB) | small-medium | build dependencies for ACPICA/OpenSSL; replaceable |
| `linux-6.10.14` | 4 files, `arch/` only | Linux source fragment for the lifeboat UKI; not a complete kernel tree |
| `snap_audit`, `src_v02510`, `tests`, `_y`, `tools_extra` | <15 MB total | small scratch/audit/test trees; not imported |

### 3.4 Tree digests

For the large source trees that stay out of git, the digest is a SHA256 over
the sorted file list: for every file, feed `relpath\0size\0file_sha256\n` into
one outer SHA256 (paths use `/`, sizes are decimal bytes). Directories are not
listed; file contents and names determine the digest. Excluded from every
digest: `.git`, `Build`, `Conf`, `obj-release`, `__pycache__`; Bochs also
excludes `*.log`. This makes the digest a hash of the *source* tree, not of a
particular build output.

| tree | files hashed | bytes hashed | tree SHA256 |
|---|---|---|---|
| `work/duet/edk2-201808` (tag + our 6 patches) | 15,449 | 196,458,285 | `dea212591dd47853c31830996d098bc0cf3792c03d02de3ae76c40f3d35a3547` |
| `work/duet/bochs_usb` (source without `obj-release`) | 1,271 | 33,117,690 | `3829210770e3998ec04091c03c6903c4e642111d665194eaeaceb6f50cca8d89` |
| `clover_src` | 267 | 18,431,547 | `cf567e41671e7f5f88bd838c0c510ee2118ecbcb913eb13ed060b679e0dd283e` |
| `clover_new` | 18,097 | 522,148,781 | `2bb1db3e74c923c4aeff7778e62bb5e56c27750f0413e095600c8c0cee4dc349` |
| `clover_master` | 5,786 | 73,113,497 | `3c39780a50cdc406d32715366416719dfda0130b797487811bb4c61eedaf08e5` |

`cloverbuild` (256 MB, generated from the Clover trees + `edk2/`) and `edkenv`
(1.8 GB, EDK2 build environment) are intentionally **not** digested: they are
build outputs / replaceable environments, not sources. Their size and role are
recorded above.

### 3.5 Workspace-root scratch that was not imported

`build_nf.log` (20 MB), `com2_st.*.out` (serial logs), `lb_u.bin` (34.7 MB
lifeboat container), `hw/platform/DxeMain.c`/`hw/guest/Msr.c`/`hw/s3/S3Resume.c`/`hw/vmx/VmxExit.c` copies,
`fixes_c6_c8.patch` (103 KB) and the empty `build_v36.ps1`/`run_m2.ps1` stubs
are scratch copies of files that already exist in the hypervisor repo history.
They were left in place (nothing was moved or deleted) and are **not** in git.
`fixes_c6_c8.patch` is the only one that might be documentation-grade; it is
flagged in section 5.

---

## 4. How to verify the import

From the workspace root:

```powershell
# large artifacts still on disk:
Get-Content work\Sse42HvDxe\MANIFEST.sha256 | ForEach-Object {
    $h,$p = $_ -split '  ',2
    $a=(Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash
    if ($a -ne $h) { "MISMATCH $p" }
}

# small blobs committed in git:
Get-Content work\Sse42HvDxe\hw\blobs\SHA256SUMS | ForEach-Object {
    $h,$p = $_ -split '  ',2
    $a=(Get-FileHash -LiteralPath (Join-Path 'work\Sse42HvDxe' $p) -Algorithm SHA256).Hash
    if ($a -ne $h) { "MISMATCH $p" }
}
```

The manifest was generated after the last write to every listed file; if a rig
is running, stop it before re-verifying (the images are writable by Bochs).

## 5. Deliberately left out, and ambiguities for the user

### Left out on purpose

* **All disk images and ISOs** - 0.5-1 GB each, ~20 GB total. Hashed and
  rebuildable; git is not a blob store.
* **Upstream source trees** - EDK2 (776 MB), Clover (924 MB across four
  trees), Bochs (110 MB), EDK2 env (1.8 GB), Perl/Cygwin/VS toolchains.
  Replaceable by download/clone; our changes are captured as patches/config.
* **Microsoft WinPE payloads** (~330 MB) - proprietary, cannot be
  redistributed; hashes recorded.
* **Per-run test output** - `bochstest` VGA frames (`vga_rgb_*.bin`, ~300
  files), per-run OVMF/FV copies (`*.fd`), Bochs logs, probe logs, pool
  outputs. These are measurements, not deliverables; the docs cite them and
  the masters are hashed.
* **`symbols/`** - KD symbol evidence, 1.0 GB, pruned once already; not
  documentation-grade.
* **`tmp/`, `probe_csm/` logs, scratch copies at workspace root** - disposable.

### Ambiguous - kept out, needs a decision

1. **`fixes_c6_c8.patch`** (workspace root, 103 KB): a text patch of the
   hypervisor work. Probably already in git history, but it is small. Add it
   under `hw/patches-archive/` if you want every historical patch kept.
2. **`bochstest/winfix_*.patch`** (15 files, 0-1.8 MB; `winfix_all_lf.patch`
   is 1.78 MB) and `full_wip_final.patch` (176 KB), `s3_chain_wip_pre_fix.patch`
   (172 KB): historical winfix/WIP bundles, mostly duplicated by git history.
   Not committed because they are large and superseded. Say if you want the
   small ones archived.
3. **`bochstest/winfix_backup/`** (16 source files, 1.0 MB): pre-winfix copies
   of `hw/vmx/VmxExit.c`, `hw/guest/Sipi.c`, etc. They duplicate versions in git history.
4. **`out/Clover_r4961_BDU.zip`** (4.24 MB): a BDU installer archive whose
   exact upstream provenance is less clear than the extracted r4961 binaries.
   Hash is recorded; commit it if you want the archive itself.
5. **Bochs source edits**: `work/duet/bochs_usb` contains local VMX/APIC
   diagnostic edits that predate the USB work, in addition to the config.
   Reconstructing a clean diff would need a pristine 3.1.devel baseline that
   was not kept. Only the config/project files/prebuilt exe are committed.
6. **NASM 3.02** (`tools/nasm-3.02`, 2.8 MB): a small, archived toolchain.
   Left as a vendored download; could be committed under `tools/` if you want
   the build to be self-contained.
7. **`work/linux/vmlinuz64.bin`** (7.8 MB) and the `LifeboatLinux.efi` UKI:
   inputs to the `lb_*.bin` containers. Not committed; the container format
   and rebuild command are documented, but the exact UKI is not preserved.

Nothing under `bochstest\`, `out\`, `clover_*\`, `edkenv\` or `tmp\` was moved
or deleted; every import was a copy into `work\Sse42HvDxe`.

## History notes

### Provenance moved out of the body

* The inventory was taken on 2026-12-06: the dates of the tree totals in §3 and the build/artifact references in §1-2 are as of that date (paths and hashes included).
* `out/Sse42Hv_DUET_csm_final.img` was rebuilt from `work/Sse42HvDxe_hw` at `aeeac4b`/`a40c856`.
* `work/duet/edk2-201808` is an upstream clone at `edk2-stable201808` (`cb5f4f45`) plus our 34 modified and 39 new files.
* The Clover/OpenCore baseline upstream commits are `f9e97c85b001efae4015dcfbd9f52605de95aa28` (CloverBootloader-master) and `c13ae0ffe5cbddfe7aaaab706e661e83e8676a1c` (OpenCorePkg-master). The supplied archive SHA256 digests remain in the §3.2 table.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11: history table added. |
| 2026-12-12 | `3a757f0` | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | `a4a850b` | build: move CPUID/APIC and ACPI/S3 into hw/cpuid/ and hw/s3/ (source-tree step 3/4) |
| 2026-12-12 | `2b1746e` | build: move the VT-x backend into hw/vmx/ (source-tree step 1/4) |
| 2026-12-10 | `1771405` | duet: fail the build when PostBuild cannot assemble the loader |
| 2026-12-10 | `0072853` | duet: ship patch 0013 and rebuild the FV/loader blobs |
| 2026-12-09 | `caa1d41` | feat(duet): ship OHCI, one BlockIo per medium, and the measured [U] path |
| 2026-12-09 | `5abb4dc` | feat(duet): unify the patch series, rebuild the FV, and dedup the block devices |
| 2026-12-09 | `99f0f05` | feat(duet): re-land the INT13 BlockIo path read-write, with the NVF gate |
| 2026-12-08 | `f5eec94` | revert(duet): read-only BlockIo breaks config, install and NV writes |
| 2026-12-08 | `a8cee0f` | feat(duet): one storage path - INT13 BlockIo, native USB/ATA stacks pruned |
| 2026-12-07 | `bec5098` | feat(install): GPT/ESP boot chain - stage 1, and install/verify/repair on the menu |
| 2026-12-07 | `c3d198d` | fix(duet): initialise the BiosVideo thunk IRET EFLAGS word |
| 2026-12-06 | `d3a4473` | hw/clover: pin the Clover and OpenCorePkg baselines, recover the Clover patch series |
| 2026-12-06 | `002d44e` | MANIFEST: add reproducible tree digests for EDK2, Bochs and Clover |
| 2026-12-06 | `5064db0` | MANIFEST: correct DUET script count and committed payload size |
| 2026-12-06 | `906766c` | hw/blobs: add small irreplaceable binaries and the large-artifact manifest |
