#!/usr/bin/env bash
# Run one headless Bochs rig and stop it at the arm's completion marker.
#
# The assertion script is a separate step on purpose: this script only runs the
# emulator and captures evidence, so a missing marker still reaches
# assert-rig.ps1 and is reported as a specific missing pass marker instead of a
# generic "step failed".
#
# Usage:
#   .github/scripts/run-rig.sh --cpu 2 --mode linux --guest rig/guest/guest-s3.bin \
#       --marker "GUEST: DONE" [--timeout 900] [--ips 400000000] \
#       [--cpu-model core2_duo_merom_t7700]
#
# --mode launcher means "no BX_LOADFILE": the embedded CiLauncher runs its own
# CPUID workload and halts.  Any other value exports BX_LOADFILE=<guest>, which
# the embedded harness/SelfTest loads through Bochs' 0x4F0..0x4F9 hooks.

set -uo pipefail

ROOT="$PWD/rig"
CPU=1
MODE="launcher"
GUEST=""
MARKER=""
TIMEOUT=600
IPS=400000000
MEGS=1024
# The board-target model every arm has always used.  The Merom arm overrides it
# with core2_duo_merom_t7700 (hw/bochs/README.md, "CPU models") so the same
# driver runs on a CPU that has no SSE4.1/SSE4.2/POPCNT/XSAVE.
CPU_MODEL="core2_penryn_t9600"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --cpu) CPU="$2"; shift 2 ;;
        --mode) MODE="$2"; shift 2 ;;
        --guest) GUEST="$2"; shift 2 ;;
        --marker) MARKER="$2"; shift 2 ;;
        --timeout) TIMEOUT="$2"; shift 2 ;;
        --ips) IPS="$2"; shift 2 ;;
        --megs) MEGS="$2"; shift 2 ;;
        --cpu-model) CPU_MODEL="$2"; shift 2 ;;
        *) echo "run-rig: unknown argument $1" >&2; exit 2 ;;
    esac
done

if [ -z "$MARKER" ]; then
    echo "run-rig: --marker is required" >&2
    exit 2
fi

test -x "$ROOT/bochs/bochs" || { echo "run-rig: missing $ROOT/bochs/bochs" >&2; exit 1; }
test -f "$ROOT/ovmf/OVMF.fd" || {
    echo "run-rig: missing $ROOT/ovmf/OVMF.fd (copy the arm's firmware there)" >&2
    exit 1
}

mkdir -p "$ROOT"
cat > "$ROOT/bochsrc.txt" <<EOF
# CI-only: OVMF from romimage, no disk, no network, no GUI.
megs: $MEGS
romimage: file="$ROOT/ovmf/OVMF.fd", address=0xffc00000
vgaromimage: file="$ROOT/bochs/VGABIOS-lgpl-latest.bin"
cpu: count=$CPU, model=$CPU_MODEL, ips=$IPS
display_library: nogui
vga: extension=vbe
fw_cfg: enabled=1
com1: enabled=1, mode=file, dev="$ROOT/com1.out"
com2: enabled=1, mode=file, dev="$ROOT/com2.out"
log: "$ROOT/bochs.log"
panic: action=report
error: action=report
clock: sync=none, time0=local
port_e9_hack: enabled=1
EOF

rm -f "$ROOT/com1.out" "$ROOT/com2.out" "$ROOT/bochs.log" "$ROOT/run-status.txt"

echo "run-rig: mode=$MODE cpu=$CPU model=$CPU_MODEL marker=[$MARKER] guest=[${GUEST:--}]"
# BX_VGA_DUMP (patch 0003) writes the 80x25 text screen whenever it changes.
# The Linux arms capture it as a second console: if the kernel's earlycon or
# ttyS0 console never comes up, the VGA text screen still says where the boot
# stopped (and the driver's panic/fail-close screen is painted there).
if [ "$MODE" = "launcher" ]; then
    env -u BX_LOADFILE "$ROOT/bochs/bochs" -q -unlock -f "$ROOT/bochsrc.txt" \
        > "$ROOT/bochs.stdout.txt" 2> "$ROOT/bochs.stderr.txt" &
else
    test -f "$GUEST" || { echo "run-rig: missing guest container $GUEST" >&2; exit 1; }
    # BX_VGA_RGB (patch 0003) dumps the VBE linear framebuffer; BX_VGA_GEOM
    # gives it the geometry and the LFB base.  OVMF's GOP runs this Bochs VBE
    # adapter at 1280x800x32 with the framebuffer at 0xC0000000 (the same
    # geometry the WinPE captures use), and the loader fills
    # boot_params.screen_info from that mode, so `console=tty0' can paint there.
    # A guest that never reaches fbcon leaves the file blank; publishing it is
    # the assertion's business, not this script's.
    BX_LOADFILE="$(realpath "$GUEST")" BX_VGA_DUMP="$ROOT/vga.txt" \
        BX_VGA_RGB="$ROOT/vga.rgb" BX_VGA_GEOM="1280x800x32,0xC0000000" \
        "$ROOT/bochs/bochs" -q -unlock -f "$ROOT/bochsrc.txt" \
        > "$ROOT/bochs.stdout.txt" 2> "$ROOT/bochs.stderr.txt" &
fi
pid=$!

hit=0
elapsed=0
while [ "$elapsed" -lt "$TIMEOUT" ]; do
    sleep 2
    elapsed=$((elapsed + 2))

    if [ -f "$ROOT/com1.out" ] && grep -qF -- "$MARKER" "$ROOT/com1.out"; then
        hit=1
        break
    fi

    # A kernel panic (or a guest-side hard failure marker) will never produce
    # the completion marker; stop waiting instead of burning the whole budget.
    if [ -f "$ROOT/com1.out" ] && grep -qE 'Kernel panic|GUEST: FAIL' "$ROOT/com1.out"; then
        echo "run-rig: guest reported a fatal condition at t=${elapsed}s"
        break
    fi

    if ! kill -0 "$pid" 2>/dev/null; then
        echo "run-rig: bochs exited on its own at t=${elapsed}s"
        break
    fi
done

if kill -0 "$pid" 2>/dev/null; then
    kill "$pid" 2>/dev/null || true
    # Bochs' nogui build does not always retire on SIGTERM; a stuck `wait`
    # would burn the job timeout and take the assertion down with it.
    sleep 2
    kill -9 "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
fi
sleep 1

echo "marker_seen=$hit"
echo "marker_seen=$hit" > "$ROOT/run-status.txt"
echo "elapsed_s=$elapsed" >> "$ROOT/run-status.txt"

for f in com1.out com2.out bochs.log; do
    if [ -f "$ROOT/$f" ]; then
        echo "$f bytes: $(wc -c < "$ROOT/$f")"
    fi
done

if [ "$hit" -ne 1 ]; then
    echo "--- bochs stderr tail ---"
    tail -40 "$ROOT/bochs.stderr.txt" 2>/dev/null || true
    echo "--- com1 tail ---"
    tail -60 "$ROOT/com1.out" 2>/dev/null || true
    echo "--- com2 tail ---"
    tail -60 "$ROOT/com2.out" 2>/dev/null || true

    # Public check-run annotations are the only diagnostics visible without
    # the runner's log; make a missing marker name the actual stop point.
    com1_tail=$(tail -4 "$ROOT/com1.out" 2>/dev/null | tr '\r\n' '  ' | cut -c1-700)
    com2_tail=$(tail -4 "$ROOT/com2.out" 2>/dev/null | tr '\r\n' '  ' | cut -c1-700)
    echo "::error title=RIG MARKER MISSING::$MODE marker=[$MARKER] com1=[$com1_tail] com2=[$com2_tail]"
fi

# Missing markers are the assertion's business, not this step's.
exit 0
