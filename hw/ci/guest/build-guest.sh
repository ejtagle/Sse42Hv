#!/usr/bin/env bash
# Build the CI Linux guest payload from the repository alone:
#
#   * hw/ci/guest/init.c          -> two static, libc-free x86-64 inits
#                                    (normal and S3)
#   * mk-cpio.py                  -> deterministic newc initramfs
#   * gzip -9 -n                  -> deterministic compressed initrd
#   * mk-container.py             -> the 'SSE4' container harness/SelfTest.c
#                                    reads through BX_LOADFILE
#
# Nothing is downloaded here and no binary is committed: the inputs are the
# kernel bzImage built by build-kernel.sh and the sources in this directory.
#
# Usage: hw/ci/guest/build-guest.sh <bzImage> <outdir>

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
KERNEL_ARG="${1:?usage: build-guest.sh <bzImage> <outdir>}"
OUT="${2:?usage: build-guest.sh <bzImage> <outdir>}"
CC="${CC:-gcc}"

# The guest is booted as a raw vmlinux (the bzImage decompressor's CR3/EFER
# changes triple-fault under this VMX guest model); the vmlinux sits next to
# the bzImage the workflow passes in.
KERNEL_DIR="$(cd "$(dirname "$KERNEL_ARG")" && pwd)"
if [ -s "$KERNEL_DIR/vmlinux" ]; then
    KERNEL="$KERNEL_DIR/vmlinux"
else
    KERNEL="$KERNEL_ARG"
fi
test -s "$KERNEL" || { echo "missing kernel image: $KERNEL" >&2; exit 1; }
mkdir -p "$OUT"

CFLAGS=(
    -std=c11 -static -nostdlib -ffreestanding -fno-builtin
    -fno-stack-protector -fno-pie -no-pie -Os
    # The guest CPU is a Penryn.  Without an explicit -march the compiler's
    # default target decides, and on the CI runner (GCC 15, Ubuntu) that is
    # x86-64-v3, whose BMI2 instructions this CPU raises #UD on - the same
    # defect that killed the kernel in the 2026-12-07 runs (see
    # build-kernel.sh).  Userspace must get the same pinning.
    -march=core2 -mtune=generic
    -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-ident
    -Wall -Wextra -Werror
)

build_init() {
    local output="$1"
    shift
    # Each remaining argument is one compiler flag.  Passing "-DS3_ARM=1
    # -DGUEST_BUILD_S3=1" as a single string would make gcc define S3_ARM to
    # the rest of that string; passing an empty string would make it an empty
    # input file ("cannot find : No such file or directory").
    # shellcheck disable=SC2086
    $CC "${CFLAGS[@]}" "$@" -Wl,-e,_start -Wl,--build-id=none \
        -o "$output" "$ROOT/hw/ci/guest/init.c"
    if readelf -l "$output" 2>/dev/null | grep -q 'INTERP'; then
        echo "init is dynamically linked (PT_INTERP present): $output" >&2
        exit 1
    fi
    echo "init: $output  $(wc -c < "$output") bytes  ($(file -b "$output"))"
}

echo "=== building the guest inits ==="
build_init "$OUT/init"
build_init "$OUT/init-s3" -DS3_ARM=1 -DGUEST_BUILD_S3=1
# The AMD-V arm's guest: the SVM launch pins the MADT to the BSP, so this
# variant expects ONE CPU (hw/ci/guest/init.c, EXPECT_CPUS).  Same kernel, same
# loader, same init source; only the expected CPU count differs.
build_init "$OUT/init-1cpu" -DEXPECT_CPUS=1
build_init "$OUT/init-s3-1cpu" -DS3_ARM=1 -DGUEST_BUILD_S3=1 -DEXPECT_CPUS=1

# The guest CPU is a Penryn: an instruction it does not implement is a #UD in
# user space, and there is no console to report it.  -march=core2 above pins
# the target, but prove the result: the init is small and has no CPUID-
# dispatched code, so a whole-binary scan has no false positives here.
# (objdump puts the mnemonic after a tab; the pattern is anchored on it so a
# call to vsnprintf cannot match the AVX alternative.)
ISA_BAD=$'\t(v[a-z0-9]+|shlx|shrx|sarx|bzhi|andn|mulx|rorx|pdep|pext|popcnt|movbe|crc32|pcmpistri|pcmpistrm|pcmpestri|pcmpestrm|pcmpgtq|aesenc|aesenclast|aesdec|aesdeclast|aesimc|aeskeygenassist|pclmulqdq|xsave|xsave64|xsaveopt|xsavec|xsaves|xrstor|xrstor64|xrstors|xgetbv|xsetbv|rdrand|rdseed|rdtscp|invpcid|sha1msg1|sha1msg2|sha1nexte|sha1rnds4|sha256msg1|sha256msg2|sha256rnds2)\\b'
isa_check_init() {
    local bin="$1" bad
    bad="$(objdump -d -M intel "$bin" | grep -E "$ISA_BAD" || true)"
    if [ -n "$bad" ]; then
        echo "disallowed instruction in $bin - the Penryn target cannot execute it:" >&2
        echo "$bad" >&2
        exit 1
    fi
    echo "ISA check: $(basename "$bin") is Penryn-safe (no BMI/SSE4.2/AVX/...)"
}
isa_check_init "$OUT/init"
isa_check_init "$OUT/init-s3"
isa_check_init "$OUT/init-1cpu"
isa_check_init "$OUT/init-s3-1cpu"

mkdir -p "$OUT/initramfs"
for name in dev proc sys tmp; do
    mkdir -p "$OUT/initramfs/$name"
done

# The kernel's initramfs unpacker dispatches on the first two bytes of the
# stream (1f 8b for gzip).  A redirection through a text-mode host pipeline
# silently replaces those bytes, and the guest then reports only
# "invalid magic at start of compressed archive" - after a two-minute boot.
# Prove the artefact here, where the failure names the file and the bytes.
check_initrd() {
    local gz="$1" cpio="$2" magic
    magic="$(od -An -tx1 -N2 "$gz" | tr -d ' \n')"
    if [ "$magic" != "1f8b" ]; then
        echo "$gz is not a gzip stream (first bytes $magic); it was produced" >&2
        echo "through a text-mode pipeline.  Build it with a binary redirect:" >&2
        echo "    gzip -9 -n -c $cpio > $gz" >&2
        exit 1
    fi
    gzip -t "$gz"
    if [ "$(od -An -tc -N6 "$cpio" | tr -d ' \n')" != "070701" ]; then
        echo "$cpio is not a newc cpio archive" >&2
        exit 1
    fi
    echo "initrd check: $(basename "$gz") is a gzip stream ($magic) over newc"
}

echo "=== packing the initramfs ==="
python3 "$ROOT/hw/ci/guest/mk-cpio.py" "$OUT/initramfs-normal.cpio" \
    --dir dev --dir proc --dir sys --dir tmp \
    --file "init=$OUT/init"
gzip -9 -n -c "$OUT/initramfs-normal.cpio" > "$OUT/initramfs-normal.cpio.gz"
check_initrd "$OUT/initramfs-normal.cpio.gz" "$OUT/initramfs-normal.cpio"

python3 "$ROOT/hw/ci/guest/mk-cpio.py" "$OUT/initramfs-s3.cpio" \
    --dir dev --dir proc --dir sys --dir tmp \
    --file "init=$OUT/init-s3"
gzip -9 -n -c "$OUT/initramfs-s3.cpio" > "$OUT/initramfs-s3.cpio.gz"
check_initrd "$OUT/initramfs-s3.cpio.gz" "$OUT/initramfs-s3.cpio"

python3 "$ROOT/hw/ci/guest/mk-cpio.py" "$OUT/initramfs-1cpu.cpio" \
    --dir dev --dir proc --dir sys --dir tmp \
    --file "init=$OUT/init-1cpu"
gzip -9 -n -c "$OUT/initramfs-1cpu.cpio" > "$OUT/initramfs-1cpu.cpio.gz"
check_initrd "$OUT/initramfs-1cpu.cpio.gz" "$OUT/initramfs-1cpu.cpio"

python3 "$ROOT/hw/ci/guest/mk-cpio.py" "$OUT/initramfs-s3-1cpu.cpio" \
    --dir dev --dir proc --dir sys --dir tmp \
    --file "init=$OUT/init-s3-1cpu"
gzip -9 -n -c "$OUT/initramfs-s3-1cpu.cpio" > "$OUT/initramfs-s3-1cpu.cpio.gz"
check_initrd "$OUT/initramfs-s3-1cpu.cpio.gz" "$OUT/initramfs-s3-1cpu.cpio"

rm -rf "$OUT/initramfs"

echo "=== packing the SSE4 containers ==="
python3 "$ROOT/hw/ci/guest/mk-container.py" \
    --kernel "$KERNEL" --initrd "$OUT/initramfs-normal.cpio.gz" \
    "$OUT/guest-normal.bin"
python3 "$ROOT/hw/ci/guest/mk-container.py" \
    --kernel "$KERNEL" --initrd "$OUT/initramfs-s3.cpio.gz" \
    "$OUT/guest-s3.bin"
python3 "$ROOT/hw/ci/guest/mk-container.py" \
    --kernel "$KERNEL" --initrd "$OUT/initramfs-1cpu.cpio.gz" \
    "$OUT/guest-normal-1cpu.bin"
python3 "$ROOT/hw/ci/guest/mk-container.py" \
    --kernel "$KERNEL" --initrd "$OUT/initramfs-s3-1cpu.cpio.gz" \
    "$OUT/guest-s3-1cpu.bin"

cp "$KERNEL" "$OUT/guest-kernel"
if [ -s "$KERNEL_DIR/bzImage" ]; then
    cp "$KERNEL_DIR/bzImage" "$OUT/bzImage"
fi
if [ -s "$KERNEL_DIR/kernel.config" ]; then
    cp "$KERNEL_DIR/kernel.config" "$OUT/kernel.config"
fi

# BX_LOADFILE refuses files >= 64 MiB; the vmlinux + initrd must stay under it.
for image in guest-normal.bin guest-s3.bin guest-normal-1cpu.bin guest-s3-1cpu.bin; do
    bytes=$(wc -c < "$OUT/$image")
    if [ "$bytes" -ge $((64 * 1024 * 1024)) ]; then
        echo "$image is $bytes bytes, over the 64 MiB BX_LOADFILE limit" >&2
        exit 1
    fi
done

( cd "$OUT" && sha256sum guest-kernel guest-normal.bin guest-s3.bin guest-normal-1cpu.bin guest-s3-1cpu.bin \
    initramfs-normal.cpio.gz initramfs-s3.cpio.gz initramfs-1cpu.cpio.gz initramfs-s3-1cpu.cpio.gz > SHA256SUMS )
cat "$OUT/SHA256SUMS"
