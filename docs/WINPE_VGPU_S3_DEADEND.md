# WinPE virtio-gpu S3 experiment — current state

**Current state:** the tool-absence finding in the former dead-end verdict does
not hold.  The media injects the tools into `boot.wim` (`powercfg`, `pnputil`
and `rundll32` echo PRESENT in the guest; `findstr`/`find`/`wmic` remain absent),
and the device-gated ladder runs: the guest writes its own journal
(`VGPU-LADDER-START` / `VGPU-BEFORE-SLEEP` / `VGPU-AFTER-SLEEP rc=0` /
`VGPU-LADDER-DONE`) and the screen/root-file markers `VGPU-S3-BEFORE` /
`VGPU-S3-AFTER rc=0` work.  The current media is 513.8 MB and the journal is
readable.  **Current evidence and verdict:** [WINPE_VGPU_S3.md](WINPE_VGPU_S3.md)
and `CI.md` "The four-cell S3 matrix" / "The WinPE S3 cells".  Measured current
state: the ladder runs; `SetSuspendState` returns rc=0 without sleeping; S3 is
still reported unavailable (WinPE + Graphics); and `viogpudo` does not bind
because the guest sees `SUBSYS_1AF41100` while the INF requires
`SUBSYS_11001AF4`.

## History notes

### The 2026-12-15 dead-end record

> **This is the 2026-12-15 record of a dead-end verdict that the 2026-12-16 run
> overturned.**  The current state is above.

**Date:** 2026-12-15
**Branch:** `ci/vg-winpe-s3` (PR #15, closed)
**Master:** `a72cb1e` (merge of the arm + ladder fixes)
**Verdict:** **(d) proved dead end** — WinPE lacks the power-policy tools required for the S3 experiment.

### What was proven

**The device works (patch 0018, on master)**
- Enumerated at 0:05.0, 16 KiB BAR0, 2 split rings (ctrl+cursor), IRQ 255→10 assigned.
- Guest booted to the cmd.exe console with `BX_VIRTIO_GPU=1` (console_vgpu.png, run 49526423310).
- Device did not break boot; Linux arms stay green on every commit (rig runs 49485230386, 49526352618).

**The ladder ran but hit a wall (run 49526423310)**
The startnet.cmd ladder executed and probed the tool environment:

`
[tools] findstr ABSENT
[tools] find ABSENT
[tools] wmic ABSENT
[tools] powercfg ABSENT      ← the S3 probe tool itself
[tools] pnputil ABSENT       ← the driver installer
[tools] rundll32 PRESENT     ← the ONLY tool present
`

**This minimal WinPE (512 MB, ADK 10.1.26100.9457) has no powercfg, no pnputil, no wmic.**

- The ladder cannot probe S3 support (`powercfg /a`).
- The ladder cannot install the viogpudo driver (no pnputil).
- The journal stayed 65 KiB of pure NUL — the ladder died before reaching any journal write.

**The guest never reached a writable shell prompt**
COM2 shows the hypervisor KATs and boot progress, then the CR3w thrash pattern. The guest reached the console (screenshot proves it) but the ladder's journaling code never executed.

### Why this is a dead end

The user's hypothesis was confirmed: *"maybe a full Windows install will work because it provides S3."*

WinPE is a minimal preinstallation environment. It lacks powercfg, pnputil, and wmic — the core tools for the S3 experiment. No amount of arm-side fixing can add them to a 512 MB WinPE without a full Windows component store.

### What would work instead

A **full Windows installation** would provide powercfg (built into Windows since Vista), pnputil (same), and the full driver stack and power-policy engine. The virtio-gpu device (patch 0018) is ready and proven. The next experiment would be:
1. Build a full Windows install image (e.g., Windows 10/11 evaluation ISO).
2. Inject viogpudo from the virtio-win ISO during setup or post-install.
3. Run the S3 ladder with the full power-policy stack present.

### Branch state

- `ci/vg-winpe-s3` contained the ladder fixes, the arm, and the tool-probe diagnostics.
- The device (patch 0018) is already on master (`0b7393b`).
- PR #15 is **closed** with this verdict.
- The merge `a72cb1e` brought the arm + ladder fixes to master for posterity.

### Next steps (user decision)

1. **Delete the branch** `ci/vg-winpe-s3` (optional, keeps history clean).
2. **Remove the worktree** `tmp/vg-e2e/repo` (frees ~2 GiB on C:).
3. **Consider a full-Windows experiment** if the user wants to pursue real-OS S3.

The device is ready. The blocker is the environment, not the code.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-22 | c0137d3 | docs: restructure the SVM/VTX/ROM investigation docs to current-state-first (AGENTS.md 11) |
| 2026-12-16 | dc623d3 | svm: map the PDPT entry for the block's 1-GiB window; gate SHUTDOWN on its exit code; promote WinPE S3 / AMD-V to a required CI cell |
| 2026-12-15 | 4d4d818 | docs: WinPE virtio-gpu S3 dead-end verdict (tool environment, not device) |
