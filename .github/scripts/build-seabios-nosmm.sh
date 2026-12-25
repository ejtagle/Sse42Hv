#!/usr/bin/env bash
#
# Build SeaBIOS 1.16.0 without CONFIG_CALL32_SMM.
#
# The stock Bochs SeaBIOS uses an SMM trampoline to switch between its 16-bit
# and 32-bit C code.  That trampoline relies on returning from SMM to a
# non-unrestricted-guest VMX guest with CR0.PE=PG=0.  Intel SDM Vol. 3C
# 26.7/26.8 and 34.14.2 require RSM to set the fixed VMX CR0 bits (PE, PG and,
# independently of unrestricted guest, NE) on this class of CPU.
#
# The direct path built here uses SeaBIOS's ordinary 16/32-bit transitions,
# which use only CR0 values that are architecturally valid in VMX non-root.
# The VMM's nested-PM model handles those transitions.
#
# Usage: build-seabios-nosmm.sh OUTPUT_BIOS
set -euo pipefail

out="${1:?usage: build-seabios-nosmm.sh OUTPUT_BIOS}"
seabios_sha=d239552ce7220e448ae81f41515138f7b9e3c4db
src_parent="${RUNNER_TEMP:-/tmp}"
src="$(mktemp -d "$src_parent/seabios-nosmm.XXXXXX")"
trap 'rm -rf "$src"' EXIT

git clone -q --depth 1 --branch rel-1.16.0 \
  https://github.com/coreboot/seabios.git "$src"
test "$(git -C "$src" rev-parse HEAD)" = "$seabios_sha"

# CONFIG_CALL32_SMM has no prompt, so setting it in .config does not stick;
# change the pinned source's default.  Refuse if the exact block moved.
python3 - "$src/src/Kconfig" <<'PY'
import sys
from pathlib import Path

p = Path(sys.argv[1])
s = p.read_text()
old = (
    "    config CALL32_SMM\n"
    "        bool\n"
    "        depends on USE_SMM\n"
    "        default y\n"
)
new = (
    "    config CALL32_SMM\n"
    "        bool\n"
    "        depends on USE_SMM\n"
    "        default n\n"
)
if s.count(old) != 1:
    raise SystemExit("CALL32_SMM Kconfig block was not unique")
p.write_text(s.replace(old, new))
PY

make -C "$src" -j"$(nproc)"
test "$(stat -c%s "$src/out/bios.bin")" -eq 262144
install -m 0644 "$src/out/bios.bin" "$out"
echo "SeaBIOS 1.16.0 without CALL32_SMM: $out"
sha256sum "$out"
