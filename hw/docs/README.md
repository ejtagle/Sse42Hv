# Documentation: DUET, CSM, USB, thunk and hardware evidence

Two sets of text are preserved here.

## `out/` - the write-ups that were sitting next to the deliverable images

These are the `out\*.md`, `out\*.txt` and `out\*.sha256.txt` files from the
workspace root. They were **not** in any git repository before this import,
even though they are the design/evidence record for the DUET, CSM, USB,
nested-PM and hardware work. They are small (the whole directory is ~400 KB)
so they are committed verbatim.

Highlights:

| document | what it records |
|---|---|
| `Sse42Hv_DUET_README.md` | base DUET image: bs32 VBR fix, EndOfDxe signal, `\EFIVAR.BIN`, PCDs, build and probe |
| `Sse42Hv_DUET_csm_README.md` | CSM legacy INT 13h block driver (`BiosBlockIoDxe`) and why the BIOS's USB emulation forces it |
| `Sse42Hv_DUET_csm_ebs_README.md` | EBS-deferred launch fix; superseded by the HLT document |
| `Sse42Hv_DUET_csm_final_README.md` | final image, six-rig verification, shipped-driver hash, regeneration note |
| `Sse42Hv_DUET_USBDIAG.md` | USB diagnostic path/rig |
| `Sse42Hv_THUNK_NESTED_PM.md` | nested 32-bit protected mode inside the firmware thunk |
| `Sse42Hv_EBS_DEFERRAL_AUDIT.md`, `Sse42Hv_EBS_BOOTSERVICES_AUDIT.md` | boot-services audit of the deferred launch |
| `Sse42Hv_HLT_FIX_AND_ENTRY_ATTEMPT.md`, `Sse42Hv_HLT_ENTRY_ATTEMPT.txt` | VM86 HLT retirement and the entry-launch experiment |
| `Sse42Hv_Clover_OLD_README.md` | r4428/r4961 Clover image investigation |
| `Sse42Hv_USB_*_README.md`, `Sse42Hv_USB*.sha256.txt` | USB stick image lineage (v58-v62) |
| `Sse42Hv_DUET_*_probe.txt` | raw probe transcripts referenced by the READMEs |

The `.sha256.txt` files are **snapshots from when each image was written**.
They are kept as evidence but are not authoritative: the final DUET+CSM image
and several profile drivers were later regenerated (see the update note at the
top of `Sse42Hv_DUET_csm_final_README.md`). For the current hashes use
[`../../MANIFEST.sha256`](../../MANIFEST.sha256).

`Sse42Hv_Clover_OLD_r4428_BOCHS_DEBUG.LOG` (7 KB) is the one small log kept
here because the README cites it; the multi-megabyte Bochs logs stay out of git
and are covered by the manifest where they are evidence.

## `project/` - the workspace `docs\` archive

`project/` is a verbatim copy of the unversioned workspace-root `docs\`
directory: 129 files (~1.4 MB) of design notes, audit responses, session
handoffs and per-version evidence (`APPLIED_FIXES.md`, `S3_*`, `V*`, `WINPE_*`,
`WIN_IOMMU_*`, `X2APIC_*`, `XSAVE_*`, `CLOVER_*`, `BOCHS_TEST_RIG.md`,
`PARALLEL_RIG.md`, `REPO_WORKFLOW.md`, etc.).

This is **not** the hypervisor repo's own `docs/` directory. The repo already
tracks 29 versioned docs under `Sse42HvDxe/docs/`; the workspace-root `docs/`
tree was separate and unversioned. It is imported here under its own name so
nothing is overwritten and the two sets can be compared.

The two large patches in that tree (`BATCH_E_WIP.patch` 102 KB and
`BATCH_E_WIP_core.patch` 74 KB) are historical work-in-progress bundles. They
are committed because they are text and part of the record, but the final
source is in the hypervisor git history.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-06 | 0f9c960 | hw/docs: import the DUET/CSM/USB evidence docs and the docs archive |
