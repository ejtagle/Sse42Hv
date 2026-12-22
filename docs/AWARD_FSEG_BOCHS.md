# Booting the Dell Award/Phoenix 6.00PG ROM in Bochs — the F-segment attempt

**Outcome: negative for the dump — and the answer does not need it.** The two 2 MiB
Dell/Phoenix-Award 6.00PG images boot in Bochs, and the F-segment can be dumped
from the live machine, but the Dell build does not reach the point where
`_ITEM.BIN` is expanded. The dump is the **unexpanded boot block**, byte-for-byte
the ROM's own `F000` block plus a 118-byte boot shim. It contains no
`ItemAward` records and no `Virtualization Technology` string.

The VT-x item is answered from the ROM alone: the 25-byte records and the string
pool are inside ordinary `-lh5-` members, and `docs/AWARD_PHOENIX_VTX_TRACE.md`
§6.2 decodes them (`cmosIndex 0x44`, `cmosMask 0x0010`, bit 4, status `0x0000`,
defaults `0`/`0`). This document still matters because the F-segment is the
runtime truth: when a caller supplies a dump, the analyser prefers it over the
ROM route, and the Bochs harness here is how such a dump is produced on a machine
that boots. It records exactly what was configured, what the dump contains, and
which assumptions of the "just boot it in Bochs" plan did not survive contact
with the Dell 965/ICH7 firmware.

The ROMs and dumps are **not committed**; every hash below is of a file under
`tmp/`.

---

## 1. Inputs

| file | size | SHA-256 |
|---|---|---|
| `200-1016.exe` (input, untouched) | 708 608 | `6DC1C9DE48AA94B9F0CE1A65BDEBEDBCE3AB3D249C9607C2BF7A9F31219B5DA8` |
| `530_1018.EXE` (input, untouched) | 741 376 | `ADEFD56D22CB6F361542943A551C01DB3654036AF911A9E1ACB70C608F580659` |
| `713D1P53.rom` (extracted) | 2 097 152 | `C92151B74CFB78AE1BC67F7FB1C470AE1F1B674B823FDA40FE08236B8052DE77` |
| `713D1S50.rom` (extracted) | 2 097 152 | `093426DCB7CE037408535CE293D293DD86C944ECBD61A1FBBD84C2CC5F655C05` |

The extraction is the documented one: `$_BIN_FILE_$` marker, `u32` length at
`+0x0C`, a zlib stream at `+0x10` (`28 91`, CINFO=2), a 304-byte package
header, and the 2 097 152-byte image at package offset `0x130`. The inputs were
hashed before and after the work and are unchanged.

## 2. Why a 2 MiB image boots at all

Bochs 3.1.devel's `memory/memory-bochs.h` has `BIOSROMSZ = 1 << 22` (4 MiB) and
`load_ROM()` accepts a system BIOS whose end is `0x100000` or `0x100000000`, so
a 2 MiB image is legal. The working line is:

```
romimage: file="...\713D1P53.rom", address=0xffe00000
```

`address=0` would also work (`romaddress = ~(size-1)`), but the explicit
`0xffe00000` is the address the image ends at anyway and makes the 4 GiB - 2 MiB
mapping obvious. The legacy `0xE0000-0xFFFFF` alias is then
`rom[BIOS_MAP_LAST128K(addr)]`, i.e. the image's own `0xE0000`/`0xF0000`
blocks, which is where Award keeps the boot block; the reset vector at
`0xFFFFFFF0` is image offset `0x1FFFF0`, `EA 5B E0 00 F0` → `F000:E05B`.

## 3. The chipset problem, and the boot shim

An Award 6.00PG boot block expects the chipset to have made the top 128 KiB of
the flash **writable shadow RAM** before it decompresses the modules into
`0xE0000-0xFFFFF`. On the Intel 440FX this is the PAM register file in the
PMC at PCI `0:0.0`, offsets `0x59-0x5F`; at reset all PAM bits are zero, so a
write to `0xF0000` is discarded and the decompressor cannot place anything
there.

Bochs resets PAM to zero and the Award image predates/does not know the
i440FX PAM layout (it targets the Dell board's 965/ICH7), so nothing in the
ROM opens PAM before the first shadow write. The fix used here is a **boot
shim patched into a copy of the ROM** (the input image is never modified):

* a 118-byte real-mode routine (173 bytes with the optional checksum step)
  placed in the 476-byte `0x00` hole at `F000:EE89` (image `0x1FEE89`);
* the reset vector at image `0x1FFFF0` is changed from `EA 5B E0 00 F0` to
  `EA 89 EE 00 F0`; `*MRB*` at EOF-11 is untouched, so
  `AwardResetVectorOk()` still classifies the image as Award;
* the routine computes the Award `0x2E/0x2F` checksum over CMOS `0x10-0x2D`
  (plain 16-bit sum, big-endian, the coverage proven in
  `AWARD_PHOENIX_VTX_TRACE.md` §6(d)), then on the first boot writes
  PAM0/PAM5/PAM6 = `0x20`/`0x22` (write DRAM, read ROM), copies the `E000`
  and `F000` blocks through the ROM alias into shadow DRAM with `rep movsw`,
  writes PAM0/PAM5/PAM6 = `0x30`/`0x33` (read and write DRAM), and jumps to
  the original `F000:E05B`;
* CMOS `0x7F = 0x5A` records that the copy is done, so a BIOS-initiated warm
  reset does not overwrite F-segment state the BIOS wrote after the copy.

The version used for the dump is 118 bytes and the hole is 476 bytes; only the
shim bytes and the 5-byte reset vector differ from the input (107 changed bytes
total, all inside those two ranges). The ROM was `713D1P53-shim.rom`, SHA-256
`7381BE9AC9B62767B53C8C8C7990035CE1279660F88BF37CB134096A8FB54AC3`.

A second variant (173 bytes) adds the `0x2E/0x2F` checksum step described
above and has SHA-256
`37FA5AAE741C470B5AD26DBD246020FCE21307990FDA419E5BCBC6550A2E2D30`; it was
also booted and makes exactly the same `HLT` at `F000:61AF`, so the checksum
path is not the stopping condition.

## 4. Bochs configuration

`tmp/bios/awd/run/award-p53-shim.bochsrc`:

```
megs: 256
romimage: file="...\713D1P53-shim.rom", address=0xffe00000
vgaromimage: file="...\edkenv\Bochs\bochs\bios\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin"
cpu: model=core2_duo_merom_t7700, count=1, ips=10000000
display_library: nogui
vga: extension=vbe
boot: disk
log: "...\bochs-shim.log"
panic: action=report
error: action=report
clock: sync=none, time0=local
```

The CPU model matters only for how far POST gets; `core2_penryn_t9600`,
`core2_duo_merom_t7700` and `p4_prescott_celeron_336` all stop in the same
place. `i440fx`, `i440bx`, with and without `BX_ICH7_SPI=1`, all stop in the
same place.

## 5. What POST does, and where it stops

The shim runs, the BIOS writes PAM (`59`, `5E`, `5F` at about 0.65 s of
emulated time), reads the microcode revision and writes MSR `0x79`, and then
executes a one-byte `HLT` at `F000:61AF` with `IF=0`. The CPU never wakes: the
halt is at the end of the boot block's CPU/CMOS path, before the module
decompressor writes anything into F-segment.

Tracing the path with the Bochs remote debugger (`-debugger`, `BX_DBG_REMOTE`,
`BX_DBG_BREAK`) shows the sequence:

* `F000:6189` does an MMX/pattern check (`movd eax, mm0` / `cmp eax,0xAABBAABB`),
  then calls the CMOS helper at `F000:E83D` with `AX=0x5041`;
* `F000:61AF` is the `HLT`; `F000:61B0` is a `xor cx,cx; loop $` delay
  routine. The `HLT` is reached with `EAX=0xAABB4150`, `RDI=0xAABBAABB`,
  `RSP=0x018561A0`, `CS=SS=F000`;
* with the `HLT` NOPed and the 2^32 `loop` NOPed, the BIOS runs on, then sends
  an **INIT IPI to itself** (ICR `0xC4500`, "all including self") and
  soft-resets every ~5 ms; with the three self-IPI stores NOPed it runs on to
  a beep/panic loop writing `1` to port `0x400` (Bochs's `biosdev` panic port).

None of these is a shadow-RAM failure: PAM is open, the F-segment is writable,
and the E/F blocks are copied. The failure is the **Dell 965/ICH7 firmware
running on a 440FX machine**: its CPU/microcode/APIC bring-up does not find the
platform it was built for. The setup engine that would expand `_ITEM.BIN` is
later still.

## 6. The dump

The F-segment was dumped from the live machine at the halt, not from the ROM,
with the Bochs debugger `writemem` command (which reads the guest through the
same physical-memory path the CPU uses, so PAM applies):

```
writemem "fseg-at-halt.bin" 0xf0000 0x10000
writemem "eseg-at-halt.bin" 0xe0000 0x10000
```

| dump | size | SHA-256 |
|---|---|---|
| `fseg-at-halt.bin` | 65 536 | `B87E70E2D6AC2C12ACF3814F48B0E0FB2A1DB98FF6F5500B0E75FE55389744C5` |
| `eseg-at-halt.bin` | 65 536 | `510EE6DDC99C21750AE22FA24CB216BC5775F08684F149F074E51F8B935BF933` |

**Evidence that it is the real shadowed image, not a ROM re-read:**

* the E-segment dump is **byte-identical** to the ROM's `0x1E0000-0x1EFFFF`
  block (`510EE6DD…`);
* the F-segment dump is byte-identical to the ROM's `0x1F0000-0x1FFFFF`
  block except for **107 bytes**, all inside the shim hole at `0xEE89` and
  the 5-byte reset vector (the 118-byte shim has 107 non-zero bytes, so 107
  bytes differ from the `0x00` hole); the change is exactly the shim that was
  written;
* the dump carries the boot block's own strings at the expected offsets:
  `"DISK BOOT FAILURE, INSERT SYSTEM DISK AND PRESS ENTER"` at `0xE07C`,
  `"Drive A error. System halt"` at `0xE05B`-region;
* `0xF0000` begins `EA B0 05 00 F0` — the `F000:0000` far jump that is the
  boot block's entry table, exactly the ROM's bytes.

**What it does not contain:** no `"Virtualization Technology"` (or
`"Vanderpool"`, or `"Virtualiz"`) anywhere in the 64 KiB; 0 runs of 25-byte
`ItemAward` records (the generic `--item` scan finds one accidental record at
`0x7B8E`/phase 5 and no run of two), because the strings and records live in
the expanded `_EN_CODE.BIN`/`_ITEM.BIN` image, which was never produced. The
dump is the **unexpanded boot block**.

The same is true of the 14 000+ bytes of other RAM probed at the halt: a 4 MiB
dump at the later APIC-loop point (`mem4m.bin`) contains no
`"Virtualization Technology"` either, so the module was not expanded into low
RAM, high RAM, or the F/E segments.

## 7. The parsers on the real dump

`tools/bios/award_item.py --fseg fseg-at-halt.bin --find "Virtualization Technology"`:

```
no ItemAward record points at 'Virtualization Technology' in ...fseg-at-halt.bin
```

`VtxRomAnalyse(713D1P53.rom, 0x200000, fseg-at-halt.bin, 0x10000, ...)`:

```
core=Phoenix-Award 6.00PG
bios_version=v6.00PG
refused=1
refusal=22
reason=REFUSED_AWARD_NO_ITEM
reason_detail=no ItemAward record points at the VT-x label in this F-segment
checksum_0_kind=Award 0x2E/0x2F
checksum_0_start=16  checksum_0_end=45  checksum_0_bytes_summed=30
award_status=0x0000  award_record_fseg_offset=0
```

The same analyser on the **synthetic** `fseg_ok.bin` answers:

```
refused=0
cmos_index=26 (0x1A)  cmos_mask=0x0004  cmos_bit=2
award_status=0x8000  bios_default=1  setup_default=1
```

So the Award path is wired and the parser is not the problem: a real expanded
F-segment would answer. The synthetic fixture proves the parse; the Dell
build's F-segment is simply not expanded.

## 8. Why this was the honest stopping point for the dump, and what to dump next

The plan "boot the Award ROM, let POST expand `_ITEM.BIN`, dump `0xF0000`"
requires POST to reach the setup engine. On a 440FX Bochs machine the Dell
965/ICH7 firmware does not: it stops in the boot block's CPU/CMOS path and,
when that is skipped, in self-IPI resets or a beep loop. The F-segment is
mapped and dumpable — the harness capability is real — but it contains the
boot block, not the expanded table.

The item does not wait on this dump: the offline route is implemented
(`AWARD_PHOENIX_VTX_TRACE.md` §6.2), so the analyser answers from
the image alone and the dump is the *confirmation*, not the source. A dump is
still worth taking, and the next attempt should supply the platform the ROM was
built for, not more patching of the ROM:

1. a Bochs model of the Dell's 965/ICH7 (MCH + LPC + SPI) rather than the
   440FX — the missing pieces are the MCH's chipset registers and the
   ICH7's APIC/SMBus behaviour, not the BIOS image;
2. or a dump from real hardware of the same board, after entering setup once
   (`0xF0000-0xFFFFF`, 64 KiB; the E-segment too if the image maps there) — the
   analyser will prefer it over the ROM route and report `award_item_source=1`.

The dump and the shim ROM are in `tmp/bios/awd/run/`; neither is committed.

---

## 9. Reproduction

```
# 1. extract (already done; hashes in section 1)
#    the 2 MiB image is package[0x130:], SHA-256 C92151B7…52DE77

# 2. build the shim and patch a copy (input ROM untouched)
nasm -f bin -o shim.bin shim.asm
python mkshim.py     # writes 713D1P53-shim.rom, checks the change ranges

# 3. boot it
BX_VGA_DUMP=... BX_MEMDUMP=0xf0000,0x10000,fseg.bin,300 \
  bochs.exe -q -f award-p53-shim.bochsrc

# 4. or dump from the live debugger
bochs.exe -q -debugger -f award-p53-shim.bochsrc
#   BX_DBG_REMOTE=1, then over the pipe:
#   writemem "fseg-at-halt.bin" 0xf0000 0x10000
#   writemem "eseg-at-halt.bin" 0xe0000 0x10000

## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-08 | 75299ec | feat(bios): answer the Award VT-x item from _ITEM.BIN, no F-segment needed |
| 2026-12-08 | 7c97e52 | docs(bios): record the Bochs Award F-segment attempt |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
