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
#       [--cpu-model core2_duo_merom_t7700] [--pci-vga] [--vga-geom WxHxBPP,LFB]
#
# --mode launcher means "no BX_LOADFILE": the embedded CiLauncher runs its own
# CPUID workload and halts.  Any other value exports BX_LOADFILE=<guest>, which
# the embedded harness/SelfTest loads through Bochs' 0x4F0..0x4F9 hooks.
#
# --pci-vga adds `slot1=pcivga' to the PCI bus.  That is what gives OVMF a GOP
# at all (a legacy-only VGA adapter produces no Graphics Output protocol), so
# the loader can fill boot_params.screen_info with a VESA linear framebuffer
# and the Linux guest can paint console=tty0 into a capturable screen.  Off by
# default: the launcher arms never had a framebuffer and do not need one.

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
# PCI VGA.  Without it Bochs exposes the VGA adapter as a legacy ISA device
# only, OVMF's QemuVideoDxe never binds, and the firmware has no GOP at all -
# which is why boot_params.screen_info used to describe VGA text mode and the
# kernel had no framebuffer to paint (measured: "Console: colour dummy device
# 80x25", no fb0, blank BX_VGA_RGB capture).  `slot1=pcivga' is the same PCI
# VGA the pcivga boot-menu arm uses; the guest then gets the Bochs VBE adapter
# at 00:02.0 [1234:1111].
PCI_VGA=0
# The geometry BX_VGA_RGB (Bochs patch 0003) reads: WxHxBPP,LFB-base.  The LFB
# base is the PCI BAR OVMF assigns, so it is a measured value, not a guess:
# 0x80000000 for this firmware, device set and 16 MiB VBE aperture.  The loader
# prints the mode it actually published in boot_params.screen_info and
# assert-rig.ps1 fails the arm if it does not match this, so a firmware that
# moves the BAR is a named failure rather than a silently black PNG.
VGA_GEOM="1280x800x32,0x80000000"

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
        --pci-vga) PCI_VGA=1; shift ;;
        --vga-geom) VGA_GEOM="$2"; shift 2 ;;
        *) echo "run-rig: unknown argument $1" >&2; exit 2 ;;
    esac
done

PCI_LINE=""
if [ "$PCI_VGA" -eq 1 ]; then
    PCI_LINE='pci: enabled=1, chipset=i440fx, slot1=pcivga'
fi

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
$PCI_LINE
fw_cfg: enabled=1
com1: enabled=1, mode=file, dev="$ROOT/com1.out"
com2: enabled=1, mode=file, dev="$ROOT/com2.out"
log: "$ROOT/bochs.log"
panic: action=report
error: action=report
clock: sync=none, time0=local
port_e9_hack: enabled=1
EOF

rm -f "$ROOT/com1.out" "$ROOT/com2.out" "$ROOT/bochs.log" "$ROOT/run-status.txt" \
      "$ROOT/vga-geom.txt" "$ROOT/vga-before.rgb" "$ROOT/vga-before.rgb.tmp"

echo "run-rig: mode=$MODE cpu=$CPU model=$CPU_MODEL pci-vga=$PCI_VGA marker=[$MARKER] guest=[${GUEST:--}]"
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
    # gives it the geometry and the LFB base it reads from guest physical
    # memory.  Both must be the mode the *firmware* actually set and the loader
    # published in boot_params.screen_info - with --pci-vga that is the Bochs
    # VBE adapter at 00:02.0, 1280x800x32, BAR0 at 0x80000000 (measured; see
    # VGA_GEOM above).  The geometry is recorded next to the capture so
    # assert-rig.ps1 can compare it with the loader's own line: a mismatch means
    # the PNG is not this boot's screen and the arm must not claim it is.
    # A guest that never reaches fbcon leaves the file blank; publishing it is
    # the assertion's business, not this script's.
    echo "vga-geom=$VGA_GEOM" > "$ROOT/vga-geom.txt"
    BX_LOADFILE="$(realpath "$GUEST")" BX_VGA_DUMP="$ROOT/vga.txt" \
        BX_VGA_RGB="$ROOT/vga.rgb" BX_VGA_GEOM="$VGA_GEOM" \
        "$ROOT/bochs/bochs" -q -unlock -f "$ROOT/bochsrc.txt" \
        > "$ROOT/bochs.stdout.txt" 2> "$ROOT/bochs.stderr.txt" &
fi
pid=$!

hit=0
elapsed=0

# The framebuffer capture is rewritten every ~1 s by Bochs patch 0008.  Keep a
# copy of the *first* complete frame as the pre-console reference: with
# --pci-vga the firmware's GOP screen is already up when the loader runs, so
# this is the screen the kernel is about to replace.  The capture step compares
# the final frame against it and asserts the kernel's console text is in the
# final frame and absent from this one (rig.yml step 11).
FRAME_BYTES=0
if [ "$MODE" != "launcher" ]; then
    fw=${VGA_GEOM%%x*}; rest=${VGA_GEOM#*x}
    fh=${rest%%x*}; rest=${rest#*x}
    fbpp=${rest%%,*}
    FRAME_BYTES=$(( fw * fh * fbpp / 8 ))
fi

copy_stable() {
    src="$1"; dst="$2"
    [ -s "$src" ] || return 1
    [ "$(stat -c%s "$src" 2>/dev/null)" = "$FRAME_BYTES" ] || return 1
    a="$(sha256sum "$src" | cut -d' ' -f1)"
    sleep 0.2
    b="$(sha256sum "$src" | cut -d' ' -f1)"
    [ "$a" = "$b" ] || return 1
    # Only publish the destination once the copy has hashed back to the same
    # frame: a torn pre-console reference would make step 11's comparison
    # meaningless, and an interrupted copy must not block a retry.
    cp "$src" "$dst.tmp" 2>/dev/null || { rm -f "$dst.tmp"; return 1; }
    c="$(sha256sum "$dst.tmp" | cut -d' ' -f1)"
    [ "$a" = "$c" ] || { rm -f "$dst.tmp"; return 1; }
    mv "$dst.tmp" "$dst"
}

while [ "$elapsed" -lt "$TIMEOUT" ]; do
    sleep 2
    elapsed=$((elapsed + 2))

    # Snapshot the firmware screen once, before the guest paints over it.
    if [ "$MODE" != "launcher" ] && [ ! -s "$ROOT/vga-before.rgb" ]; then
        copy_stable "$ROOT/vga.rgb" "$ROOT/vga-before.rgb" || true
    fi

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
if [ "$MODE" != "launcher" ]; then
    if [ -s "$ROOT/vga-before.rgb" ]; then
        echo "vga-before.rgb bytes: $(wc -c < "$ROOT/vga-before.rgb") (pre-console frame)"
    else
        echo "vga-before.rgb: MISSING (no complete firmware frame was captured)"
    fi
fi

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
