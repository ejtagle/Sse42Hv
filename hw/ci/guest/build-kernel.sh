#!/usr/bin/env bash
# Build the CI Linux guest kernel from a pinned upstream tag plus the committed
# config fragment (hw/ci/guest/x86_64_ci.config).  See docs/CI.md.
#
# The tarball is pinned by URL *and* SHA256, so a moved tag or a tampered
# mirror fails the job instead of silently changing the guest.  Nothing is
# committed: the bzImage is a CI artifact and is cached by the workflow.
#
# Usage:
#   hw/ci/guest/build-kernel.sh --tag v6.10.14 \
#       --sha256 55e5... --out kernel-out [--jobs N]
#
# Requires: curl, xz, tar, make, gcc, flex, bison, bc, libelf-dev, libssl-dev.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
FRAGMENT="$ROOT/hw/ci/guest/x86_64_ci.config"

TAG=""
SHA256=""
OUT="kernel-out"
JOBS="$(nproc 2>/dev/null || echo 2)"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --tag) TAG="$2"; shift 2 ;;
        --sha256) SHA256="$2"; shift 2 ;;
        --out) OUT="$2"; shift 2 ;;
        --jobs) JOBS="$2"; shift 2 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

if [ -z "$TAG" ] || [ -z "$SHA256" ]; then
    echo "usage: $0 --tag vX.Y.Z --sha256 <tarball sha256> --out DIR" >&2
    exit 2
fi

case "$TAG" in
    v6.*) SERIES="v6.x" ;;
    v5.*) SERIES="v5.x" ;;
    *) echo "unsupported tag series: $TAG" >&2; exit 2 ;;
esac

TARBALL="linux-${TAG#v}.tar.xz"
URL="https://cdn.kernel.org/pub/linux/kernel/${SERIES}/${TARBALL}"

# OUT is used after `cd "$SRC"`, so make it absolute now.  A relative path
# would silently write the artifacts into the temporary source tree (and the
# EXIT trap would then delete them).
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# The workflow reads the last annotation on failure; name the command that
# failed so a red job does not require the build log to explain itself.
set -o errtrace
trap 'rc=$?; echo "::error title=KERNEL BUILD FAILED::rc=$rc line=$LINENO cmd=[$BASH_COMMAND]"' ERR

echo "=== fetching $URL ==="
curl -fL --retry 3 --retry-delay 2 -o "$WORK/$TARBALL" "$URL"
echo "$SHA256  $WORK/$TARBALL" | sha256sum -c -
echo "tarball sha256 verified: $SHA256"

tar -C "$WORK" -xf "$WORK/$TARBALL"
SRC="$WORK/linux-${TAG#v}"
test -d "$SRC" || { echo "expected source tree $SRC missing" >&2; exit 1; }

cd "$SRC"

# Linux 6.10.14 predates the -std=gnu11 addition to the boot/decompressor
# Makefiles, which reset KBUILD_CFLAGS from scratch; with a compiler whose
# default is C23 (the GitHub runner's GCC) the decompressor then fails with
# "cannot use keyword 'false' as enumeration constant" in <linux/stddef.h>.
# Add the flag to those two local assignments only - the same one-line change
# later kernels carry - and prove it took before spending a build on it.
python3 - <<'PY'
import pathlib
import re

fixes = [
    ("arch/x86/boot/compressed/Makefile",
     r"(?m)^KBUILD_CFLAGS := -m\$\(BITS\) -O2 \$\(CLANG_FLAGS\)\s*$",
     "KBUILD_CFLAGS := -m$(BITS) -O2 $(CLANG_FLAGS) -std=gnu11"),
    ("arch/x86/boot/Makefile",
     r"(?m)^KBUILD_CFLAGS\s*:=\s*\$\(REALMODE_CFLAGS\)\s*-D_SETUP\s*$",
     "KBUILD_CFLAGS := $(REALMODE_CFLAGS) -D_SETUP -std=gnu11"),
    # The EFI libstub (used by the CONFIG_EFI_STUB kernel) rebuilds
    # KBUILD_CFLAGS from cflags-y the same way; tpm.o then hits the same C23
    # bool/keyword problem.
    ("drivers/firmware/efi/libstub/Makefile",
     r"(?m)^cflags-y\s*:=\s*\$\(KBUILD_CFLAGS\)\s*$",
     "cflags-y := $(KBUILD_CFLAGS)\ncflags-y += -std=gnu11"),
]
for name, pattern, replacement in fixes:
    path = pathlib.Path(name)
    text = path.read_text()
    if "-std=gnu11" not in text:
        text, count = re.subn(pattern, replacement, text, count=1)
        if count != 1:
            raise SystemExit("cannot add -std=gnu11 to %s: flag assignment not found" % name)
        path.write_text(text)
    if "-std=gnu11" not in path.read_text():
        raise SystemExit("failed to add -std=gnu11 to %s" % name)
    print("gnu11: %s" % name)
PY

echo "=== defconfig + fragment ($(basename "$FRAGMENT")) ==="
make -s ARCH=x86_64 defconfig
bash "$ROOT/hw/ci/guest/merge-fragment.sh" "$SRC" "$FRAGMENT"

echo "=== verifying the merged .config ==="
require_set() {
    if ! grep -q "^$1=y$" .config; then
        echo "CONFIG $1 is not =y after the merge" >&2
        exit 1
    fi
}

require_unset() {
    if grep -q "^$1=y$" .config; then
        echo "CONFIG $1 is unexpectedly =y after the merge" >&2
        exit 1
    fi
}

require_set CONFIG_SMP
require_set CONFIG_X86_X2APIC
require_set CONFIG_ACPI
require_set CONFIG_SUSPEND
require_set CONFIG_ACPI_SLEEP
require_set CONFIG_BLK_DEV_INITRD
require_set CONFIG_DEVTMPFS
require_set CONFIG_BINFMT_ELF
require_set CONFIG_FB
require_set CONFIG_FB_VESA
require_set CONFIG_FRAMEBUFFER_CONSOLE
require_unset CONFIG_MODULES
require_unset CONFIG_RANDOMIZE_BASE
# The guest CPU is the emulated Penryn (the whole project is validated on 45/65
# nm Core 2).  If the kernel is built for the compiler's default target instead
# (x86-64-v3 on the CI runner's GCC 15), generic code comes out with BMI2
# instructions - measured in run 47889048264: SHLX in cgroup_init_subsys, SARX
# in vsnprintf - which this CPU does not implement, and the guest dies on the
# first one with a #UD cascade.  Pin the target and prove it.
if ! grep -q '^CONFIG_MCORE2=y$' .config; then
    echo "CONFIG_MCORE2 is not =y after the merge: the kernel would be built for" >&2
    echo "the compiler's default -march (x86-64-v3 on this runner) and would emit" >&2
    echo "BMI2/AVX in generic code, which the emulated Penryn raises #UD on." >&2
    exit 1
fi
if grep -q '^CONFIG_GENERIC_CPU=y$' .config; then
    echo "CONFIG_GENERIC_CPU is =y: the target ISA is not pinned (see CONFIG_MCORE2)" >&2
    exit 1
fi
if ! grep -q '^CONFIG_PHYSICAL_START=0x10000000$' .config; then
    echo "CONFIG_PHYSICAL_START did not take effect (0x10000000 requested);" >&2
    echo "it needs CONFIG_EXPERT=y or olddefconfig resets it to 0x1000000," >&2
    echo "which OVMF owns - the decompressor would overwrite firmware memory." >&2
    exit 1
fi
# The real-mode AP trampoline needs a sub-1-MiB page; when the loader's
# e820 gives the kernel none, reserve_real_mode() fails and init_real_mode()
# panics with "Real mode trampoline was not allocated" (measured: run
# 49076345858, arm bootmenu-linux).  X86_RESERVE_LOW_640K makes the kernel
# reserve the low 640 KiB itself, so the trampoline always has room.
if ! grep -q '^CONFIG_X86_RESERVE_LOW=y$' .config; then
    echo "CONFIG_X86_RESERVE_LOW is not =y after the merge: the guest would" >&2
    echo "panic with 'Real mode trampoline was not allocated' whenever the" >&2
    echo "loader's e820 leaves no usable page below 1 MiB." >&2
    exit 1
fi
if ! grep -q '^CONFIG_X86_RESERVE_LOW_640K=y$' .config; then
    echo "CONFIG_X86_RESERVE_LOW_640K is not =y after the merge (the 640 KiB" >&2
    echo "reservation that covers the whole low window was not taken)." >&2
    exit 1
fi
echo "merged config: SMP, X2APIC, ACPI S3, initrd, no modules, no KASLR, kernel at 256 MiB"

echo "=== building bzImage (-j$JOBS) ==="
make -j"$JOBS" ARCH=x86_64 bzImage

cp arch/x86/boot/bzImage "$OUT/bzImage"
# The guest is booted as a raw vmlinux: the bzImage decompressor's CR3/EFER
# changes triple-fault under this VMX guest model, while the vmlinux entry
# (paging stays on) is the path the rigs use.  vmlinux is a bzImage
# prerequisite, so it already exists here.
cp vmlinux "$OUT/vmlinux"
cp .config "$OUT/kernel.config"
make -s ARCH=x86_64 kernelrelease > "$OUT/kernel.release"
test -s "$OUT/bzImage" || { echo "bzImage not produced" >&2; exit 1; }
test -s "$OUT/vmlinux" || { echo "vmlinux not produced" >&2; exit 1; }

# The guest CPU is a Penryn: an instruction it does not implement is a #UD in
# early boot, before any console exists.  This is not hypothetical - the
# 2026-12-07 runs died exactly that way (SHLX in cgroup_init_subsys, SARX in
# vsnprintf), so the two functions that actually execute before the first
# console are checked instruction by instruction.
#
# The check is deliberately narrow.  Generic code must be Penryn-safe, but the
# kernel legitimately carries BMI2/AVX implementations of crypto, RAID6, CRC
# and checksum routines: they are compiled with per-file -m flags and reached
# only through a CPUID dispatch, so flagging them would be a false positive
# (measured: a whole-vmlinux grep stops on arch/x86 crypto objects).
#
# The group below is the full docs/ISA_BASELINE.md denylist, not only BMI2:
# the two functions must be clean of SSE4.2/POPCNT/MOVBE/AES/XSAVE/AVX/BMI/SHA.
# The pattern is anchored on the tab before objdump's mnemonic column, so a
# call to a symbol such as vprintk (an operand) cannot match the AVX branch.
isa_check() {
    local bad=$'\t(v[a-z0-9]+|shlx|shrx|sarx|bzhi|andn|mulx|rorx|pdep|pext|blsi|blsr|blsmsk|popcnt|movbe|crc32|pcmpistri|pcmpistrm|pcmpestri|pcmpestrm|pcmpgtq|aesenc|aesenclast|aesdec|aesdeclast|aesimc|aeskeygenassist|pclmulqdq|xsave|xsave64|xsaveopt|xsavec|xsaves|xrstor|xrstor64|xrstors|xgetbv|xsetbv|rdrand|rdseed|rdtscp|invpcid|sha1msg1|sha1msg2|sha1nexte|sha1rnds4|sha256msg1|sha256msg2|sha256rnds2)\\b'
    local sym
    for sym in cgroup_init_subsys vsnprintf; do
        if objdump -d --disassemble="$sym" "$OUT/vmlinux" 2>/dev/null |
               grep -qE "$bad"; then
            echo "disallowed instruction inside $sym - the emulated Penryn has none:" >&2
            objdump -d --disassemble="$sym" "$OUT/vmlinux" |
                grep -E "$bad" >&2
            exit 1
        fi
    done
}
isa_check
echo "ISA check: cgroup_init_subsys and vsnprintf are Penryn-safe (no BMI/SSE4.2/AVX/...)"

echo "kernel: $(cat "$OUT/kernel.release")  $(wc -c < "$OUT/bzImage") bytes bzImage  $(wc -c < "$OUT/vmlinux") bytes vmlinux"
sha256sum "$OUT/bzImage" "$OUT/vmlinux"
echo "::notice title=KERNEL::$(cat "$OUT/kernel.release") bzImage=$(sha256sum "$OUT/bzImage" | cut -d' ' -f1) vmlinux=$(sha256sum "$OUT/vmlinux" | cut -d' ' -f1)"
