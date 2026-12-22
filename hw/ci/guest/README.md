# The CI Linux guest

This directory contains everything needed to build the guest the `rig` workflow
boots under the hypervisor.  The guest exists so S3 and x2APIC are exercised by
a real OS in CI; it is not part of the product and it is never shipped.

* `x86_64_ci.config` - a Kconfig fragment applied on top of
  `make ARCH=x86_64 defconfig`.
* `init.c` - the guest's `init`, a static libc-free x86-64 program (raw
  syscalls, no libc, no busybox).  It mounts proc/sys, prints the evidence the
  assertions read, and in the `S3_ARM` build requests ACPI S3 and reports each
  of its three suspend/resume cycles (`S3_CYCLES=3`): per cycle
  `S3INIT: cycle=N/3`, `S3INIT: WAKE-OK cycle=N`, `GUEST: S3-OK cycle=N
  cpu1_online=1`, then `GUEST: S3-CYCLES-OK cycles=3` and `GUEST: DONE`.  The
  assertion (`assert-rig.ps1`, modes `linux-s3` / `svm-linux-s3`) requires
  every cycle and the driver milestones 3x.
* `mk-cpio.py` - deterministic newc cpio writer (no `cpio` dependency, no
  timestamps).
* `mk-container.py` - writes the `'SSE4' | hv | kernel | initrd` container the
  loader (`harness/SelfTest.c`) reads through Bochs' `BX_LOADFILE`.
* `build-kernel.sh` - downloads the pinned Linux tarball, verifies its SHA256,
  merges the fragment and builds `bzImage`.
* `build-guest.sh` - compiles both inits, packs both initramfs images and both
  containers.

## Licensing

The kernel is Linux, **GPL-2.0-only**; it is downloaded from kernel.org at a
pinned tag and is never committed or redistributed by this repository.  The
guest init and the packing scripts in this directory are original code under
**BSD-2-Clause-Patent**, the same licence as the CI-only loader in `harness/`.
There is no BusyBox, no third-party static binary and no WinPE: the whole
user-space guest is `init.c` compiled by the runner's `gcc`.

## Reproducing locally

```sh
# 1. kernel (needs curl, tar, xz, make, gcc, flex, bison, bc, libelf-dev, libssl-dev)
hw/ci/guest/build-kernel.sh --tag v6.10.14 \
    --sha256 55e5bcbc68d66776fc46896291f0a24844beb57817345a854d65e3d055fa423e \
    --out kernel-out

# 2. init + initramfs + containers
hw/ci/guest/build-guest.sh kernel-out/bzImage guest-out

# 3. boot the S3 build (the firmware must carry harness/SelfTest and the
#    s3test PCDs; docs/CI.md describes the CI firmware variants)
BX_LOADFILE=guest-out/guest-s3.bin bochs -q -f rig.bxrc
```

The kernel version is pinned to `v6.10.14` in `rig.yml`; the tarball SHA256 is
the one published by kernel.org in `sha256sums.asc` for that release.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-21 | c88ea48 | docs: three suspend/resume cycles in every S3 test - all four cells green on fd88f7d |
| 2026-12-07 | 7131488 | feat(ci): boot a Linux guest built from source; add 2-CPU, x2APIC and S3 arms |
