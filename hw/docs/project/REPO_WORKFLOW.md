# The repo, and how to work in it

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Layout

```
work/Sse42HvDxe/            <- the git repo (driver sources only)
  .git/
  *.c *.h *.S *.asm *.dec *.inf
  .gitignore                <- build outputs
```

The build tree (`edkenv/edk2/Sse42Hv/Sse42HvDxe/`) is **not** versioned: it is a
copy target.  Every build copies the repo over it first:

```powershell
foreach ($ext in @("*.c","*.h","*.S","*.asm","*.dec","*.inf")) {
  Get-ChildItem work\Sse42HvDxe -Filter $ext | Copy-Item -Destination edkenv\edk2\Sse42Hv\Sse42HvDxe -Force
}
```

## History

```
2d1966c diag: log the CPUID leaf (verbose only)
7628d38 io: trap the FADT-reported PM1a_CNT port instead of hardcoded ranges
6201254 baseline: v4 snapshot (generic RIP write-back, INVLPG, interrupt queue,
        EFER via MSR lists, SIPI shadow sync)
```

`6201254` is the `v4.zip` snapshot: the state that builds to a 151 KB driver whose
entry self-tests pass, the KATs pass, both APs launch into non-root, the BSP
launches, and LifeboatLinux's EFI stub starts (stopping later at the known
post-CPUID triple fault).

## Why this exists

Two files were damaged earlier by bulk line-based rewrites (`Vmx.c` lost every
standalone brace line; a brace vanished from `VmxWrite`).  Recovering meant
restoring a snapshot by hand and re-applying changes, which is exactly what a
repo makes free.

## Working rules that follow from that

1. **Never** rewrite a whole C file with a line filter or a regex replace.
   Use an exact-text edit; after any structural edit, check brace balance:

   ```powershell
   $o=0;$c=0; foreach($l in (Get-Content $f)){ $o+=([regex]::Matches($l,'\{')).Count; $c+=([regex]::Matches($l,'\}')).Count}; "$o/$c"
   ```

2. Commit after every change that builds, with a message that says *why*.
3. If an edit goes wrong: `git checkout HEAD -- <file>` and redo it.  No more
   hand-repairing.
4. Keep the rig loop honest: build -> repack container -> run -> check the
   health markers (`self-test CPUID OK`, no `KAT FAIL`, `all APs launched`,
   `launching BSP`, `kernel StartImage`).  A change that breaks one of those is
   not a change, it is a regression.

## Current state

* Driver 151,456 bytes, three commits on top of the v4 baseline.
* PM1a_CNT is now trapped dynamically from the FADT.  In this rig that port is
  **0xB004**, which the old hardcoded 0x400-0x4FF / 0x600-0x6FF ranges missed
  entirely - so the S3 interception was dead here too, not only on the ICH7 board.
* Remaining known gap: the boot fault after a CPUID exit
  (`VM-entry failed; previous exit reason 10, this one 2`, guest RIP
  `0xFFFFFFFF<var>D869`).  Not yet diagnosed; the next experiment is the
  no-hypervisor baseline.
