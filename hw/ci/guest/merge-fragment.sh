#!/usr/bin/env bash
# Merge the CI config fragment into a kernel tree's .config.
#
# `scripts/kconfig/merge_config.sh -m` alone leaves newly visible symbols (and
# symbols whose dependencies just changed) unresolved, so `olddefconfig` is
# part of the operation, not a separate step the caller may forget.
#
# Usage: merge-fragment.sh <linux-src> <fragment>

set -euo pipefail

SRC="$1"
FRAGMENT="$2"

test -x "$SRC/scripts/kconfig/merge_config.sh" || {
    echo "not a Linux source tree: $SRC" >&2
    exit 1
}

cd "$SRC"
scripts/kconfig/merge_config.sh -m -O . .config "$FRAGMENT"
make -s ARCH=x86_64 olddefconfig

# merge_config.sh reports unmet dependencies on stderr but still exits 0; the
# caller's explicit require_set/require_unset checks are the real gate.
test -f .config
