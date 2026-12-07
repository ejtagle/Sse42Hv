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
KERNEL="${1:?usage: build-guest.sh <bzImage> <outdir>}"
OUT="${2:?usage: build-guest.sh <bzImage> <outdir>}"
CC="${CC:-gcc}"

test -s "$KERNEL" || { echo "missing kernel image: $KERNEL" >&2; exit 1; }
mkdir -p "$OUT"

CFLAGS=(
    -std=c11 -static -nostdlib -ffreestanding -fno-builtin
    -fno-stack-protector -fno-pie -no-pie -Os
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

mkdir -p "$OUT/initramfs"
for name in dev proc sys tmp; do
    mkdir -p "$OUT/initramfs/$name"
done

echo "=== packing the initramfs ==="
python3 "$ROOT/hw/ci/guest/mk-cpio.py" "$OUT/initramfs-normal.cpio" \
    --dir dev --dir proc --dir sys --dir tmp \
    --file "init=$OUT/init"
gzip -9 -n -c "$OUT/initramfs-normal.cpio" > "$OUT/initramfs-normal.cpio.gz"

python3 "$ROOT/hw/ci/guest/mk-cpio.py" "$OUT/initramfs-s3.cpio" \
    --dir dev --dir proc --dir sys --dir tmp \
    --file "init=$OUT/init-s3"
gzip -9 -n -c "$OUT/initramfs-s3.cpio" > "$OUT/initramfs-s3.cpio.gz"

rm -rf "$OUT/initramfs"

echo "=== packing the SSE4 containers ==="
python3 "$ROOT/hw/ci/guest/mk-container.py" \
    --kernel "$KERNEL" --initrd "$OUT/initramfs-normal.cpio.gz" \
    "$OUT/guest-normal.bin"
python3 "$ROOT/hw/ci/guest/mk-container.py" \
    --kernel "$KERNEL" --initrd "$OUT/initramfs-s3.cpio.gz" \
    "$OUT/guest-s3.bin"

cp "$KERNEL" "$OUT/bzImage"
if [ -f "$(dirname "$KERNEL")/kernel.config" ]; then
    cp "$(dirname "$KERNEL")/kernel.config" "$OUT/kernel.config"
fi

( cd "$OUT" && sha256sum bzImage initramfs-normal.cpio.gz initramfs-s3.cpio.gz \
    guest-normal.bin guest-s3.bin > SHA256SUMS )
cat "$OUT/SHA256SUMS"
