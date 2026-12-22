# `IA32_FEATURE_CONTROL` (MSR 0x3Ah) in an ASUS/AMI BIOS of the G41 era

**Target:** ASUS **P5G41T-M LX**, BIOS **1101**, dated **06/08/2012**
**ROM:** `P5G41T-M-LX-ASUS-1101.ROM`, 1 048 576 B
**SHA-256:** `371F4F4917EB40B3D761F2CABB306F8F7C570934596967A6EB4C93AE8DE97403`
**Question:** what gates `IA32_FEATURE_CONTROL`, and does a warm-boot flag skip it?

Everything below is static analysis of the ROM image. Nothing was flashed, no AMI
utility was run, nothing was written to the board.

Convention: **file offset** = byte offset in the 1 MiB ROM image. The image is mapped
flat at physical `0xFFF00000`–`0xFFFFFFFF` (proved in §3.3), and the top 128 KiB is
additionally aliased at `0x000E0000`–`0x000FFFFF` for real mode. So
`file offset X ⇔ 0xFFF00000 + X` in flat mode, and `seg:off` in the boot block is
`X = seg*16 + off`.

Every claim is tagged **[proved]** or **[inferred]**.

---

## 0. Answers first

| Question | Answer |
|---|---|
| Does this BIOS program MSR 0x3Ah at all? | **Yes — it reads *and* writes it, and locks it.** Four sites, all in the decoded SLAB module (§14.5): `0x124B0` (read), **`0x12A9D` and `0x12DDD` (write)**, `0x35FCF` (read, setup-server cross-check). **[proved by decode]** |
| So what gates VT-x here? | **Setup question `0x1557`, "Intel(R) Virtualization Tech".** The POST gate clears the two `VMXON` enable bits, sets bit 2 only when question `0x1557` reads back non-zero, then sets `LOCK` and writes the MSR (§14.5). The setup item is real and wired, not decorative: its title and help text are in the Multilanguage part (`Intel(R) Virtualization Tech`, *"When enabled, a VMM can utilize the additional HW Caps. provided by Intel(R) Virtualization Tech. Note: A full reset is requried to change the setting."*), and the setup server at `0x35FCF` compares the live MSR against that question. **[proved]** |
| Does `0040:0072 = 0x1234` skip the MSR programming? | **No — and it cannot.** The ROM contains **no reference to `0040:0072` in any of 9 instruction encodings**, no `mov ax,0x1234`, and **no read of CMOS `0x0F`**. Independently: MSRs are cleared by the reset that *causes* a warm boot, so no warm-boot path can "keep" MSR 0x3A programmed. **[proved]** |
| Is there a ROM patch point for VT-x? | **Yes, and now a known one.** The gate is `and al,0xF9` + `or al,1` + `wrmsr` at `0x12AD4`/`0x12AD6` (and the twin at `0x12E05`/`0x12E07`): patching the `24 F9` (`and al,0xF9`) to `0C 04`/`0C 02`-style `or`, or the conditional `or al,4` at `0x12AD2`, enables VT-x while keeping the lock. The no-reflash route is the setup item `0x1557` itself (§14.6). |
| Decompressor cracked? | **Yes (§14).** The region is not a 4 KiB block codec at all: `0x30`–`0x20838` is the AMI95 part `0x11` "P6 Microcode" (28 Intel microcode updates with the standard 48-byte header and a zero dword sum), and the modules are AMIBIOS8 parts compressed with **LH5** (LHA/LZH: 8 KiB LZSS + static Huffman). The Python decoder in `tools/bios/lh5.py` reproduces the bios_extract reference decode byte-for-byte for all 19 modules. **[proved]** |
| Did MMTool 3.26 extract the modules? | **No — it never opened the ROM.** Its CLI is real (`/e`, `/ec`, `/i`, `/r`, `/d`; §13.2) but it dies with `STATUS_ACCESS_VIOLATION` at `MMTOOL326+0x112B5` before issuing a single file-open (§13.3). It does not matter any more: §14 decodes the modules without it. |

**Practical consequence for the "hidden option" problem (§14.6):**
this board *does* have a VT-x setup item, it is question `0x1557`, and the BIOS **locks
`IA32_FEATURE_CONTROL` on every boot** — with `VMXON outside SMX` already set when the item
is enabled, and clear (and permanently locked) when it is not. So the runtime
`wrmsr(0x3A, …)` trick only helps if the MSR reads `0x0`/`0x4`; on this ROM it will read
`0x1` or `0x5`. The route that works is the setup item `0x1557` (§6.3, §14.6); a ring-0
driver can only *report* the state:

```c
u64 fc = rdmsr(0x3A);
if (fc & 1) {
    /* locked by POST: 0x1 = VT-x off for this boot, 0x5 = on. Nothing to do at runtime. */
} else {
    if (!(fc & 4)) wrmsr(0x3A, fc | 0x5);   /* only if the BIOS did not run the gate */
}
```

See §6.3 for the decision table and §9.5 for why reflashing is still the last
resort on this board.

---

## 1. Inputs, tools, reproducibility

| Item | Value |
|---|---|
| ROM source | `P5G41T-M-LX-ASUS-1101.zip` (ASUS download: P5G41T-M LX, BIOS 1101) → `P5G41T-M-LX-ASUS-1101.ROM` |
| Working copy | outside this repository; `tools/bios/rompath.py` resolves it from `$BIOS_ROM` (or a local copy, or the original `tmp/bios/`) |
| Disassembler | `ndisasm` 3.02 (`-b 16` / `-b 32`); not vendored — set `$NDISASM` or use `tools/nasm-3.02/` |
| Python | 3.12 with **capstone 5.0.7–5.0.9** (used for the recursive-descent work) and `pefile` |
| Scripts | `tools/bios/*.py` (list in §11) |
| Carved modules | `tools/bios/modules/` + `manifest.json` (regenerated, git-ignored) |

**Provenance of the ROM.** `P5G41T-M-LX-ASUS-1101.zip`, ASUS **P5G41T-M LX**,
BIOS **1101** (06/08/2012), 1 048 576 B, SHA-256
`371F4F4917EB40B3D761F2CABB306F8F7C570934596967A6EB4C93AE8DE97403`. It is
**not redistributed with this repository** — it is ASUS firmware. Every result
below is reproducible from your own copy of that file: put it behind
`BIOS_ROM` and re-run the scripts in `tools/bios/` (§11).

> **Gotcha that cost time:** do not name a helper `dis.py` in the working directory — it
> shadows the stdlib `dis` module and makes `import capstone` fail with a confusing
> traceback from `inspect`. The helper is named `ndis.py` here.

---

## 2. ROM layout recovered

The image is not a uniform blob. It is a container of *uncompressed* modules separated
by long `0xFF` runs, plus three high-entropy (compressed) regions.
Fill runs and module extents were measured exactly (§11 `codec_test.py`, `extract_modules.py`).

| File range | Size | Entropy | Content |
|---|---|---|---|
| `0x00000`–`0x000BF` | 192 B | – | **ASUS/AMI ROM header.** `"ASUSTEK"` at +0. Dword **`0x0001067A`** (= Penryn CPUID signature) at +0x3C and +0x84; BCD date `0x09282010` at +0x38 and `0x20100928` at +0x74. **[proved]** |
| `0x000C0`–`0x7E751` | 517 777 B | 7.818 (first 128 K) / 7.995 | **High-entropy container.** Presumed compressed AMIBIOS8 module set. **Not decompressed.** **[proved that it is high-entropy; inferred that it holds the module set]** |
| `0x7E751`–`0x0AFFEC` | 202 907 B | – | `0xFF` fill |
| `0x0B0000`–`0x0B7FFF` | 32 768 B | ~6.6 | **16-bit CPU/early-init module.** See §3.2 |
| `0x0B8000`–`0x0BFFFF` | 32 768 B | 7.948 | High-entropy blob, not decompressed |
| `0x0C0000`–`0x0C0FFF` | 4 096 B | ~8 | High-entropy blob, not decompressed |
| `0x0C1000`–`0x0C9900` | 35 072 B | ~6.3 | **PE32 module** (see §3.4) |
| `0x0C9900`–`0x0CB900` | 8 192 B | – | `0xFF` fill |
| `0x0CB900`–`0x0CFFFF` | 18 175 B | | **AMI/OEM ID block**: `"$ASUSAMI$"`, `"P5G41T-M-LX"`, `"1101"`, `"06/08/2012-10:18:22"`, `"Eaglelake"`, `"ASUS"`, `"rombuild420"` at `0xCC0D0`–; `"AMIBIOSC"` at `0xCFFEA` |
| `0x0D0000`–`0x0DFFFF` | 65 536 B | – | `0xFF` fill |
| `0x0E0000`–`0x0E892C` | 35 116 B | | **`AMIEBBLK` module**: `Name[8]` + `0x2C`-byte AMI header, then a **byte-identical copy of the PE32 module above** at `0x0E002C`. Ends exactly at `0x0E892C` ( = `0xE0000 + 0x2C + 0x8900` ). `0xFF` follows. **[proved by byte comparison]** |
| `0x0E892C`–`0x0EFFFF` | 30 420 B | – | `0xFF` fill |
| `0x0F0000`–`0x0FC5CC` | 50 636 B | 6.4 | **Boot block.** ROM ID `"P5G41TM ROM"` at +0x40, service jump table at +0x70, `"AMIBIOSC"` at +0x39C, 16-bit code, compressed blob `0xF7000`–`0xFBFFF`, `"$IIS$BTS"` / `"A1527000"` at +0xFFD6 |
| `0x0FC5CC`–`0x0FEFFF` | 10 804 B | – | `0x00` fill |
| `0x0FF000`–`0x0FFFFF` | 4 096 B | | Reset vector, date, build tag |

**Two facts worth highlighting.**

1. **`0x0E002C` is an exact duplicate of `0x0C1000`.** Byte comparison is identical for
   `0xA900` bytes — that is `0x8900` (the PE `SizeOfImage`) followed by `0x2000` bytes of
   `0xFF` on *both* sides. This is the cleanest possible confirmation of both module
   extents. **[proved]**
2. The `0x0B0000` module is **not** a PE and **not** 32-bit-flat: it is 16-bit code using
   `0x66`/`0x67` operand/address-size overrides to touch 32-bit registers in unreal mode.
   That is why a naive `ndisasm -b 32` over it produces garbage.

### 2.1 AMI module header (as instantiated at `0x0E0000`)

```
0E0000  41 4d 49 45 42 42 4c 4b   "AMIEBBLK"          Name[8]
0E0008  18 00 00 00               u32 0x18
0E000C  00 00 01 00               u32 0x00010000
0E0010  fa 8d 69 6f               u32
0E0014  20 00 00 00               u32 0x20
0E0018  00 89 00 00               u32 0x8900   <-- == PE SizeOfImage
0E001C  06 b3 36 ca               u32
0E0020  ff ff ff ff               u32
0E0024  00 89 15 90               u32
0E0028  00 00 00 00               u32
0E002C  4d 5a ...                 PE32 image (MZ, e_lfanew = 0xB8)
```
The header is exactly `0x2C` bytes and the payload at +0x2C is a **PE32** image.
`0x8900` at +0x18 matches the PE `SizeOfImage` exactly, and `0x2C + 0x8900` lands exactly
on the `0xFF` fill. **[proved]**

---

## 3. Control flow recovered

### 3.1 Reset chain (all verified byte-for-byte)

```
file 0xFFFF0 : EA AA FF 00 F0        jmp  F000:FFAA
file 0xFFFAA : E9 C3 00              jmp  0xFFFAD + 0x00C3 = 0x100070 -> IP wraps to 0x0070
file 0xF0070 : E9 27 61              jmp  0xF0073 + 0x6127 = 0xF619A   <- POST entry (table entry 0)
file 0xF619A : B8 10 83 / BF A3 61 / E9 2B D5
                                     mov ax,0x8310 ; mov di,0x61A3 ; jmp 0x36CE
```
The 16-bit IP wrap in step 2 is the reason the trampoline at `0xFFFAA` reaches `F000:0070`
and not `0x100070`. **[proved]**

`F000:0070` is a **49-entry `E9 rel16` service table** (`0xF0070`–`0xF0102`). Full
target list (§11 `jumptable.py`), entry → target:

```
[0] 619A  [1] 1E4D  [2] 1EDF  [3] 02C0  [4] 3C0F  [5] C338  [6] 0303  [7] 17F0
[8] 0BF8  [9] 38E4 [10] 3FE1 [11] 3EF3 [12] 5C94 [13] 2A34 [14] 2B14 [15] 2C92
[16] 53BA [17] 5F46 [18] C3C0 [19] 443C [20] 443F [21] 2B04 [22] 380C [23] 5F40
[24] 4EFC [25] 6223 [26] 4FD0 [27] 5C9A [28] 45FC [29] 4656 [30] 4C7A [31] 44C1
[32] 194A [33] 02E2 [34] 16AB [35] 60BA [36] 030C [37] 032F [38] 0363 [39] 3109
[40] 2C76 [41] 5B7D [42] 2A47 [43] 3B66 [44] 5C97 [45] 5FCE [46] 5C9D [47] 05A1
[48] 02CF
```

The boot block's own workload is a chain of *continuation-passing jobs*: each block does
`mov ax,<service>; mov di,<next block>; jmp <dispatcher>` (`0x36CE`, `0xC4D0`, `0xC51E`,
`0x3C9F` are the dispatchers). That is why linear disassembly of the boot block looks like
a list of `mov ax,imm; mov di,imm; jmp` triples.

### 3.2 The `0x0B0000` module (the CPU / early-init module)

```
0B0000  60 00 00 00   u32 0x60        <- code starts at +0x60
0B0004  08 00 10 00 18 00            <- 8 / 0x10 / 0x18
0B0010  47 00 18 00                  <- 0x47 / 0x18
0B0020  fc 92 00 00 fb 9b 00 ff ...  <- 8-byte descriptor table
0B0060  8C C8 / 83 F8 08 / 74 05 / 8E D0 / E9 94 00
        mov ax,cs ; cmp ax,8 ; jz .pm ; mov ss,ax ; jmp ...
0B007B  B5 00 / BB 30 00 / 8E D3 / 66 BB 96 00 00 00 / 67 66 2E FF 2B
        mov ch,0 ; mov bx,0x30 ; mov ds,bx ; mov ebx,0x96 ; jmp fword [cs:ebx]
0B0096  A0 FF 00 00 28 00            <- far pointer: offset 0xFFA0, selector 0x28
0B0100  E9 ....  (44 x E9 rel16)     <- second service table
```
This module is entered in **protected mode** (`cmp ax,8` tests for selector 8) and falls
back to a real-mode path. Its far-thunk at `0x0B0082` jumps through a pointer in the code
segment, i.e. it is a *relocatable* module: the `0x28:0xFFA0` pointer is patched at load
time. **[proved for the bytes; the "relocatable/patch-at-load" reading is inferred]**

It is the module that does **all** the early CPU MSR programming (see §5).

### 3.3 The ROM must be read through the flat `0xFFF00000` window

Direct evidence that a file offset `X` is reached as `0xFFF00000 + X`:

```
0B12B4  66 B8 05 00 F0 FF        mov eax,0xFFF00005
0B12C5  66 B8 00 08 F0 FF        mov eax,0xFFF00800
0B12BF  66 BA 0F 00 00 00        mov edx,0x0000000F
        0F 30                    wrmsr                -> MTRR 0x201
0F6727  66 BE 00 00 F0 FF        mov esi,0xFFF00000   ; "ROM base" helper
0F6732  66 81 CF 00 00 F0 FF     or  edi,0xFFF00000   ; file offset -> flat pointer
F31E3   66 BE 94 88 0E 00        mov esi,0x000E8894   ; DS base is 0xFFF00000 (unreal mode)
```
So `wrmsr(0x201, mask=0xFFF00800, edx=0xF)` sets `V=1` over `0xFFF00000`–`0xFFFFFFFF`
(4 GiB − 1 MiB) and `wrmsr(0x200, base=0xFFF00005...)` types it `WP` — i.e. **the BIOS
write-protects its own 1 MiB ROM window via MTRR**. **[proved]**

A second, narrower MTRR pair protects the *boot block* at `0x000E0000`–`0x000FFFFF`:

```
0F35D5  66 B8 05 00 0E 00        mov eax,0x000E0005
0F35DE  66 B9 02 02 00 00        mov ecx,0x202
0F35E4  66 B8 00 08 0E 00        mov eax,0x000E0800   (mask, V=1)
0F35F2  66 B9 03 02 00 00        mov ecx,0x203
```
This proves the top **128 KiB of the ROM is also aliased at `0x000E0000`** — which is why
`F000:FFAA` works in real mode. **[proved]**

### 3.4 The PE32 module (AMI's boot-block module format)

This is the single most reusable finding for other ASUS/AMI ROMs of this era.

```
file 0xC1000  MZ
  +0x3C  e_lfanew = 0x000000B8
file 0xC10B8  'P','E',0,0
  Machine              = 0x014C (i386)
  NumberOfSections     = 2
  TimeDateStamp        = 0
  SizeOfOptionalHeader = 0x00E0
  Characteristics      = 0x210F
  Optional magic       = 0x010B  (PE32)
  SizeOfCode           = 0x6AE0
  SizeOfInitializedData= 0x1C20
  AddressOfEntryPoint  = 0x00000200
  BaseOfCode           = 0x6CE0      <- NB: swapped vs. the usual layout
  BaseOfData           = 0
  ImageBase            = 0x0
  SectionAlignment     = 0x20
  FileAlignment        = 0x20
  SizeOfImage          = 0x8900
  SizeOfHeaders        = 0x200
  NumberOfRvaAndSizes  = 16
  DataDirectory[6] Debug  RVA 0x8890 size 0x1C
  .text  VSZ 0x6ADC  VA 0x0200  RawSize 0x6AE0  RawPtr 0x0200  Ch 0x60000020
  .data  VSZ 0x1C0F  VA 0x6CE0  RawSize 0x1C20  RawPtr 0x6CE0  Ch 0xC0000040
  => file 0xC1200..0xC7CE0 (.text) and 0xC7CE0..0xC9900 (.data)
```
The DOS stub is the normal MSVC one (`0E 1F BA 0E 00 B4 09 CD 21 ... "This program cannot
be run in DOS mode."`). `SectionAlignment == FileAlignment == 0x20` and
`ImageBase == 0` mark it as a **firmware-loaded PE, not a Windows PE**. **[proved]**

Entry: the boot block calls this module with a protected-mode far jump:

```
0F3230  66 BB 2C 00 0E 00     mov ebx,0xE002C        ; module base
0F3236  B8 30 00 / 8E C0 / 8E D8 / 8E D0
                              mov ax,0x30 ; mov es,ax ; mov ds,ax ; mov ss,ax
0F323F  66 2B E3              sub esp,ebx
0F3242  66 2B EB              sub ebp,ebx            ; rebase pointers to module-relative
0F3273  66 EA D0 6C 00 00 28 00   jmp word 0x28:dword 0x6CD0
0F32C7  66 EA D6 6C 00 00 28 00   jmp word 0x28:dword 0x6CD6   (second entry)
```
**[proved for the instructions; the exact value of selector `0x28`'s base was not
resolved — see §10]**

There is a **second, identical copy** of the same PE at `0x0C1000`. The boot block uses the
one at `0x0E002C`; the `0x0C1000` copy is what I disassembled (better aligned), and the two
are byte-identical over the full `0x8900` image so all offsets below are given for the
`0xC1000` copy with the `0xE002C` equivalent in parentheses.

---

## 4. The container — **RECOVERED**

What the region really is (details in §14.1–§14.3):

* `0x00030`–`0x020838` is **AMI95 part `0x11`, "P6 Microcode"** — 28 genuine **Intel microcode
  updates**, each with the standard 48-byte header (`HeaderVersion=1`, revision, BCD date,
  CPUID signature, checksum, loader revision, processor flags, DataSize, TotalSize) and a
  dword sum that is exactly zero. That is the high-entropy data the entropy map flagged. This
  is why `zlib`/`lzma`/`bz2` at `0x000C0` found nothing: those bytes were never a compressed
  stream, they are encrypted microcode payload plus 48-byte headers.
* The module set is the **AMIBIOS8 part chain**: the `AMIBIOSC` ABC header at `0x0CFFEA`
  points at the first 20-byte part header, and the parts are chained backwards by `seg:off`
  pointers. The compressed parts use **LH5** — LHA/LZH, i.e. an 8 KiB-window LZSS with static
  Huffman tables rebuilt per block — not a proprietary AMI codec.
* `tools/bios/lh5.py` (pure Python) + `ami_parts.py` + `decode_parts.py` decode the whole
  module set; the output is **byte-identical to the independent `bios_extract` decode for
  all 19 modules** (§14.4). The one chain entry that does not decode (`0xB9308`, `ExpSize`
  51 753 006) is a bogus header, and `bios_extract` fails on exactly the same bytes.

The entropy measurements: `0x000C0–0x20000` **7.8180**, `0x20000–0x7F000` **7.9950**,
`0xB8000–0xC000` **7.9483**, `0xF7000–0xFC000` **7.9910**; `zlib` (wbits 15/−15/31/47),
`lzma` (ALONE/XZ/RAW-LZMA1) and `bz2` at `0x000C0`, `0x20000`, `0xB8000` and `0xF7000`
produced nothing.  The explanation is that the bytes at those offsets are microcode,
not a stream, and that the modules' start offsets (`0x20854`, `0x515C4`, …) are dictated
by the part chain, not by an entropy boundary.  The "why this matters" argument that
"the compressed container can only hold late code" does not hold: the gate is in the
compressed SLAB part (§5.5, §14.5).

---

## 5. Complete MSR audit — every `rdmsr`/`wrmsr` in executable code

### 5.1 Raw opcode census (and why it is not evidence)

`0F 32` (rdmsr) occurs **123** times, `0F 30` (wrmsr) **122** times in the 1 MiB image
(these two totals reconcile exactly with the per-region counts below). **The raw totals are
not evidence**, for two independent reasons:

1. a 2-byte pattern occurs about once per 65 536 bytes by chance, so the 517 777-byte
   compressed container "contains" ≈ 8 of each for free; and
2. even inside real code, `0F 32`/`0F 30` also appear as **bytes of immediates and
   displacements**, so the raw count over-reports the number of actual MSR instructions.

| Region | bytes | `0F 32` | `0F 30` | verdict |
|---|---|---|---|---|
| `0x000C0`–`0x7E751` (compressed container) | 517 777 | 9 | 5 | **noise** — expected ≈ 7.9 each |
| `0xB0000`–`0xB7FFF` (CPU module) | 32 768 | 57 | 54 | code; 69 verified by disassembly (§5.2) |
| `0xB8000`–`0xBFFFF` (blob) | 32 768 | 0 | 1 | noise |
| `0xC0000`–`0xC0FFF` (blob) | 4 096 | 0 | 0 | – |
| `0xC1000`–`0xC9900` (PE module) | 35 072 | 0 | 4 | all 4 verified (MTRR) |
| `0xE0000`–`0xE892C` (PE copy) | 35 116 | 0 | 4 | all 4 verified (MTRR) |
| `0xF0000`–`0xFC5CC` (boot block) | 50 636 | 57 | 54 | code; no `0x3A` (immediate scan, §5.4) |
| everything else (fill / tail) | — | 0 | 0 | – |
| **total** | | **123** | **122** | |

So only **15 of the 245** occurrences are in compressed data, and the remaining 230 are in
byte ranges that do contain code — but a substantial minority of those 230 are operand
bytes rather than instructions (the `0x0B0000` module's 111 raw pairs resolve to 69 actual
`rdmsr`/`wrmsr` instructions). Attribution therefore requires disassembly; that is why §5.2
exists and why no count in this document is quoted without a region and an address.

The `57 / 54` in the CPU module and the `57 / 54` in the boot block are **not** a copy:
byte-identity between `0x0B0000` and its best-aligned offset in the boot block
(`0x0F0BF0`) is only 2 393 / 32 768 = 7.3 %. The two regions each statically link the same
set of CPU-init helper routines, and the coincidence of the counts reflects that shared
library, not duplication. (The one genuine duplication in this ROM is the PE module, §2.)

### 5.2 The CPU module, fully disassembled

`tmp/bios/cpu_module.py` — recursive descent, capstone `CS_MODE_16`, seeded from the module
entry `+0x60`, the 44-entry service table at `+0x100`, and every `E8`/`E9 rel16` target
found by linear sweep (`435` seeds). Result: **572 functions, 5 121 instructions**.

Every `rdmsr`/`wrmsr` in that disassembly, with the MSR number actually loaded into `ECX`:

| MSR | Name | accesses | where |
|---|---|---|---|
| `0x017` | IA32_PLATFORM_ID | 1 rd | `0xB131D` |
| `0x01B` | IA32_APIC_BASE | 3 rd + 1 wr | `0xB0C23`, `0xB0C29`, `0xB0EF0`, `0xB1136` |
| `0x02C` | IA32_EBL_CR_POWERON | 2 rd | `0xB1A39`, `0xB273E` |
| `0x02D` | MSR_TEST_CTL | 1 rd + 1 wr | `0xB1A4D`, `0xB1ADE` |
| `0x08B` | IA32_BIOS_SIGN_ID (microcode) | 4 | `0xB156D`, `0xB1579` |
| `0x11E` | IA32_BBL_CR_CTL3 | 14 | `0xB2BF8`, `0xB2C0E`, `0xB2C3B`, `0xB2C51` |
| `0x198` | IA32_PERF_STATUS | 1 rd | `0xB1928` |
| `0x1A0` | IA32_MISC_ENABLE | 8 | `0xB18E4`, `0xB18EB`, `0xB1CFD`, `0xB2BA1`, `0xB2BA7`, `0xB2CD7`, `0xB2CDD` |
| `0x1A1` | IA32_THERM/… | 2 | `0xB1C1E`, `0xB1C2F` |
| `0x200`,`0x201` | MTRR PHYSBASE0 / PHYSMASK0 | 2 + 2 | `0xB12C3`, `0xB12D7`, `0xB2BB8`, `0xB2BCC` |
| `0x202`,`0x203` | MTRR PHYSBASE1 / PHYSMASK1 | 4 + 4 | `0xB2C1F`, `0xB2C33` |
| `0x2FF` | IA32_MTRR_DEF_TYPE | 16 | `0xB11B8`, `0xB11BD`, `0xB11D7`, `0xB11DC`, `0xB2C59`, `0xB2C61`, `0xB2CB9`, `0xB2CC1` |

Plus one **generic table-driven writer** at `0xB2B79`/`0xB2C91`:

```
0B2B91  ...  0F 30              wrmsr              ; MSR number from the table below
0B2B9x  66 83 C6 02            add esi,2
0B2Bxx  66 4F                  dec edi
0B2Bxx  75 F0                  jnz loop
        with  66 BE 41 2B 00 00   mov esi,0x2B41   (table)
              66 BF 1C 00 00 00   mov edi,0x1C     (28 entries)
```

The table at **file `0x0B2B41`** is 28 words:

```
02FF 0250 0258 0259 0268 0269 026A 026B 026C 026D 026E 026F
0200 0201 0202 0203 0204 0205 0206 0207 0208 0209 020A 020B 020C 020D 020E 020F
```
= `IA32_MTRRdefType`, `IA32_MCG_CAP`-area `0x250/0x258/0x259`, the eight fixed MTRRs, and
the ten variable MTRRs. **No `0x3A`.** The boot block carries an identical table at
`0x0F3506`. **[proved]**

### 5.3 The PE modules

Four `wrmsr` in each copy, all MSR `0x204`/`0x205` (MTRR PHYSBASE2/PHYSMASK2) — the
ROM-window write-protect shown in §3.3:

```
0C7BFB  B9 04 02 00 00 / 0F 30        mov ecx,0x204 ; wrmsr   (eax=0,edx=0 -> MTRR2 off)
0C7C02  B9 05 02 00 00 / 0F 30        mov ecx,0x205 ; wrmsr
0C7C13  B9 04 02 00 00 / 0F 30        mov ecx,0x204 ; wrmsr   (eax=[ebp-4]|5)
0C7C24  B9 05 02 00 00 / 0F 30        mov ecx,0x205 ; wrmsr   (eax=0xFFFFC800,edx=0xF)
```
(identical at `0x0E6C27`, `0x0E6C2E`, `0x0E6C3F`, `0x0E6C50`). No `0x3A`. **[proved]**

### 5.4 The boot block

`0xF0000`–`0xFC5CC`. Same MSR set as §5.2 (it shares statically-linked helper code — e.g.
`0xF1813` is the same `mov ecx,0x1B / rdmsr / bts eax,8 / wrmsr` sequence as `0xB0C23`),
plus the MTRR ROM-window programming of §3.3. Exhaustive immediate search over
`0xF0000`–`0xFC5CC` for `66 B9 3A 00 00 00`, `B9 3A 00 00 00`, `6A 3A 59`, `B1 3A`,
`66 B1 3A`, `BA 3A 00 00 00`, `66 BA 3A 00 00 00` → **0 hits**. No `0x3A` in any table.
**[proved]**

### 5.5 The verdict on MSR 0x3Ah

> **`IA32_FEATURE_CONTROL` is never written by this ROM's *uncompressed* code.**
> **[proved]** for `0x0B0000`–`0x0B7FFF`, `0x0C1000`–`0x0C9900`, `0x0E002C`–`0x0E892C`,
> `0x0F0000`–`0x0FC5CC` — that is 100 % of the code in the image that is not compressed.
>
> *A re-run over the whole 1 MiB with a third, independent implementation of all
> three methods (§13.6): still **0** sites. The only `3A`-bearing byte pattern anywhere in
> the image is `B1 3A` (`mov cl,0x3A`) — 8 occurrences, **all inside the compressed
> container**, i.e. not instructions. The MSR census (122 `wrmsr` / 123 `rdmsr`) and the
> three MSR tables are unchanged.*

### 5.6 **The gate is in the compressed SLAB**

§5.5 covers only the *uncompressed* code and does not establish that the BIOS never
programs 0x3A.  The container is decoded (§14) and the SLAB (POST) part contains four
`mov ecx,0x3A` sites, two of which are followed by `wrmsr`. Complete list, with the
containing SLAB block:

| SLAB offset | load address | block | code | kind |
|---|---|---|---|---|
| `0x124B0` | `4000:1772` | `POST_CSEG` (dest `0x40000`) | `mov ecx,0x3A` / `rdmsr` / `test al,8` / `retf` | **read** (bit 3 = SENTER) |
| `0x12A9D` | `4000:1D5F` | `POST_CSEG` | read, test `LOCK`, clear bits 1–2, `mov ax,0x1557`, `or al,4` conditionally, `or al,1`, **`wrmsr` at `0x12AD6`** | **write** |
| `0x12DDD` | `4000:209F` | `POST_CSEG` | read, test `LOCK`, clear bits 1–2, `mov ax,0x1557`, `or al,2` or `or al,4`, `or al,1`, **`wrmsr` at `0x12E07`** | **write** |
| `0x35FCF` | `4E73:0x…` | `SETSVR_CSEG` (dest `0x4E730`) | read, test `LOCK`, compare `AL & 6` with question `0x1557`, report "reset required" | **read** |

The corresponding negative in §5.5 does not hold either:

> **The ROM *does* test `CPUID.1:ECX[5]`.** SLAB `0x65B7`, inside a routine that first tests
> `IA32_MTRRCAP` bit 11: `xor eax,eax` / `inc ax` / **`cpuid`** / **`bt cx,5`** /
> `jb` / `bt cx,6` (SMX). **[proved by decode]**

A BIOS that gates VT-x has to look at that bit — and this one does, right next to the setup
question it uses for the decision. The exact sites and routines are reproduced by
`tools/bios/audit_decoded.py` (§11) and printed in §14.5.

---

## 6. The gate — answer

### 6.1 There **is** a gate on this board (§14.5)

`IA32_FEATURE_CONTROL` is **not** left at its reset value. The SLAB (POST) module runs a gate
at `0x12A9D` / `0x12DDD` that:

1. reads MSR 0x3A and returns at once if `LOCK` (bit 0) is already set;
2. clears both `VMXON` enable bits (`and al,0xF9`);
3. reads setup question **`0x1557`** (`mov ax,0x1557; lcall F000:8F08`);
4. sets bit 1 or bit 2 only if that item is enabled (bit 2 = `VMXON outside SMX` on the
   primary path at `0x12A9D`; bit 1 or bit 2 depending on `ES:[0x51BA]` at `0x12DDD`);
5. **sets `LOCK` (bit 0) unconditionally** and `wrmsr`s the result at `0x12AD6` / `0x12E07`.

So the MSR ends up at **`0x00000001`** (locked, VT-x off) when the setup item is disabled, or
**`0x00000005`** (locked, `VMXON outside SMX` on) when it is enabled. A ring-0 driver that
arrives after POST finds the MSR locked, and on the disabled path there is *nothing* it can
do. **[proved by decode; the
"which value you will actually see" part is a static prediction, one `rdmsr(0x3A)` settles it]**

### 6.2 The limits: CPU SKU *and* the setup item

On LGA775, VT-x is also a **SKU property** surfaced as `CPUID.1:ECX[5]`; many Core 2 SKUs
(E4xxx, non-VT E7xxx, most Pentium/Celeron of the era) have it fused off, and no BIOS setting
helps then. This ROM *does* consult that bit: at SLAB
`0x65B7` it executes `cpuid` (leaf 1) and `bt cx,5` — and `bt cx,6` (SMX) — so a CPU without
VT-x takes a different path through the same code. **[proved for the ROM; the CPUID/SKU
statement itself is standard platform behaviour]**

### 6.3 Decision table — the setup item is the gate

Read MSR `0x3A` from ring 0 and branch on it. This is one instruction and completely safe:

| `rdmsr(0x3A)` | Meaning | What to do |
|---|---|---|
| `0x0` | unlocked, VT-x off | the gate did not run (or this is not the P5G41T); **`wrmsr(0x3A, 0x5)`** works for this boot |
| `0x1` | locked, VT-x off | **what this board does when setup question `0x1557` is disabled.** This boot is dead; enable the item and reboot, or patch the ROM (§9.4) |
| `0x4` | unlocked, VT-x on | already usable |
| `0x5` | locked, VT-x on | **what this board does when `0x1557` is enabled.** Already usable |
| `0x3` | locked, `VMXON` only inside SMX | the SMX variant at SLAB `0x12DDD`; usable only from SMX code |

On this board, expect **`0x1`** with the item hidden/disabled and **`0x5`** with it enabled.
The way in is therefore the setup item itself
(question `0x1557`, menu text "Intel(R) Virtualization Tech", §14.5), which on a stock AMI
setup may need AMIBCP or a small patch to expose; a ring-0 driver cannot undo a `LOCK` set by
POST. **[The `0x1`/`0x5` prediction follows from §14.5; one `rdmsr(0x3A)` on real hardware
settles it, and that verification is the first thing to do.]**

Reference snippet (ring 0, before any `VMXON`):

```c
static inline unsigned long long rdmsr64(unsigned idx) {
    unsigned lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(idx));
    return ((unsigned long long)hi << 32) | lo;
}
static inline void wrmsr64(unsigned idx, unsigned long long v) {
    __asm__ volatile("wrmsr" :: "c"(idx), "a"((unsigned)v), "d"((unsigned)(v>>32)));
}
#define IA32_FEATURE_CONTROL 0x3A
int vtx_try_enable(void) {
    unsigned long long fc = rdmsr64(IA32_FEATURE_CONTROL);
    if (fc & 1) return (fc & 4) ? 0 : -1;   /* locked: 0 if already on, else permanently off */
    wrmsr64(IA32_FEATURE_CONTROL, fc | 0x5); /* enable VMXON outside SMX + lock */
    return (rdmsr64(IA32_FEATURE_CONTROL) & 4) ? 0 : -2;
}
```

Locking it (bit 0) after enabling is the correct, conservative choice: it prevents another
agent from turning VT-x back off, and it mirrors what a well-behaved BIOS does.

---

## 7. Warm boot: does `0040:0072 = 0x1234` skip the programming?

### 7.1 Direct evidence — there is no such test

Searched every executable region, all instruction forms that could constitute the test:

| Pattern | Meaning | hits |
|---|---|---|
| `A1 72 04` | `mov ax,[0472]` | **0** |
| `A3 72 04` | `mov [0472],ax` | **0** |
| `81 3E 72 04` | `cmp word [0472],imm16` | **0** |
| `39 06 72 04` | `cmp [0472],ax` | **0** |
| `3B 06 72 04` | `cmp ax,[0472]` | **0** |
| `C7 06 72 04` | `mov word [0472],imm16` | **0** |
| `8B 16 72 04` | `mov dx,[0472]` | **0** |
| `A1 70 04` / `A1 74 04` | neighbours `0040:0070` / `0074` | **0** |
| `B8 34 12` | `mov ax,0x1234` | **0** |

The 13 raw `72 04` byte-pair hits all dissolve on inspection: 12 are the `JC rel8`
opcode `72 04` (e.g. `0xF0FFC`, `0xC38D0`, `0xC4BC0` — `jc +4`), and the rest are inside
compressed data. The 8 `34 12` hits are likewise accounted for: 4 form
`B8 34 12 34 12` = `mov eax,0x12341234`, a **PE stack/guard fill constant**, at
`0xC4CEE`/`0xC4CF0` and its twin `0xE3D1A`/`0xE3D1C`; 4 are chance bytes in compressed
regions. **[proved]**

### 7.2 CMOS `0x0F` (shutdown status) is never read either

The complete set of CMOS indices selected by `mov al,imm8 ; out 0x70/0x72,al` in
executable code:

```
01 0B 0E 10 15 22 23 29 35 36 37 39 56 57 63 65 75 79 86 87 8D 8E 90 B5 B6 E5 F5
```

**`0x0F` is absent.** There is no `B0 0F E6 70` and no `B0 0F E6 72` anywhere.
The RTC status registers `0x0B`/`0x0E` *are* touched (normal time-keeping), and
`0x8D`/`0x8E`/`0x56`/`0x57`/`0x63`/`0x65`/`0x75`/`0x79`/`0xB5`/`0xB6`/`0xE5`/`0xF5`
are AMI/ASUS extended-CMOS scratch. **[proved]**

### 7.3 The warm-boot question, answered under the real gate

The architectural argument below applies generally; the ROM-specific gate makes the
answer on this board concrete (§14.5).

`IA32_FEATURE_CONTROL` is a **volatile** MSR. A "warm boot" is by definition a reset (or at
least an `INIT`) that does **not** power-cycle the DRAM but **does** return the CPU's MSRs
to their reset values. Therefore:

> Any code path that requires `IA32_FEATURE_CONTROL` to be programmed **must** program it
> again after the reset — regardless of any warm-boot flag. A warm-boot flag cannot "skip"
> the programming and leave the MSR set, because the MSR is already cleared by the very
> reset that made the boot warm.

So the answer is **no**, twice over: the flag is not tested by this ROM, and even if it
were, it could not have the effect of skipping MSR 0x3A programming.

**Under the real gate the answer is still no, for a sharper reason.** The gate has three
inputs, none of which is `0040:0072`, and none of which is CMOS `0x0F`:

1. `es:[0x51BA]` bit 0 — "CPU supports VMX", built at POST from `CPUID.1:ECX[5]`
   (`4000:0A4F`–`4000:0A75`, §14.5.G);
2. the MSR's own `LOCK` bit, tested at `4000:209F` / `4000:1D5F`;
3. setup question **`0x1557`** = **bit 7 of battery-backed CMOS byte `0xAA`** (§14.5.G).

> **A warm boot cannot change the outcome. [proved]** There is no path from a boot flag to
> any of the three inputs: the value is read out of CMOS-backed setup state, which a warm
> reset does not alter, and it is re-read on every boot. The one place the reader does look
> at boot state is CMOS **`0x0E`** (shutdown status) — *not* `0x0F`, which §7.2 shows is
> never read — in the test at `F000:2398` (`mov bx,0x0E; call F000:A530; test al,0xC0`).
> **Both** branches of that test converge on the same `F000:256A` mirror read
> (`jz 0x23D8` and the `mov al,0 / cmp al,0 / jz 0x23F3` stub both reach `call 0x256A`), so
> even the "warm" branch returns the identical setup bit. **[proved from the two branches]**

Corollary: **a cold boot after clearing CMOS can change it — to the wrong value.** Clearing
CMOS reloads defaults, and the default for this item is "Disabled". **[default inferred;
location proved]**

### 7.4 What a warm-boot flag *can* legitimately skip

For completeness, the things a warm-boot path may legitimately skip are the ones whose
state survives in DRAM: memory sizing/training results, the memory map, and PCI resource
assignment (when `0040:0072`/CMOS `0x0F` says the previous boot got that far). It cannot
skip MSR, MTRR, or chipset-register programming. **[inferred — standard PC firmware
behaviour, not specific to this ROM]**

---

## 8. What I proved vs. what I inferred

**Proved (byte-level, re-checkable):**
1. ROM identity and hash.
2. Reset chain `0xFFFF0 → 0xFFFAA → 0xF0070 → 0xF619A`, including the 16-bit IP wrap.
3. The 49-entry service table at `0x0F0070` and all its targets.
4. The module map of §2, including the byte-identical PE32 duplicate at `0x0E002C` and the
   exact `0xFF` fill boundaries.
5. That the `0x0C1000`/`0x0E002C` payload is a valid PE32 with `SizeOfImage = 0x8900`,
   `.text` `0x6AE0` @ RVA `0x200`, `.data` `0x1C20` @ RVA `0x6CE0`.
6. The AMI `0x2C`-byte module header layout at `0x0E0000`.
7. That the ROM is mapped at `0xFFF00000` and write-protected by MTRR `0x200`/`0x201`, and
   that the top 128 KiB is aliased at `0x000E0000` (MTRR `0x202`/`0x203`).
8. The complete MSR inventory of the `0x0B0000` module (572 functions / 5 121
   instructions) and of the PE module, and the 28-entry MTRR tables at `0x0B2B41` and
   `0x0F3506`.
9. **No `0x3A` MSR reference in the *uncompressed* code** (and none in the decoded modules
   other than the SLAB sites of item 13).
10. **No `0040:0072` reference, no `mov ax,0x1234`, no CMOS `0x0F` read.**
11. Absence of LZMA/zlib/gzip/bzip2 streams at the four high-entropy offsets (they are
    microcode payload bytes, not a stream — §14).
12. **The container's structure** (§14): 28 Intel microcode updates with valid headers and a
    zero dword sum; a 22-entry AMIBIOS8 part chain from the `AMIBIOSC` header at `0x0CFFEA`;
    LH5 as the codec, with a Python decoder that reproduces the independent `bios_extract`
    decode byte-for-byte for all 19 modules.
13. **The gate** (§14.5): four `mov ecx,0x3A` sites in the SLAB (`0x124B0`, `0x12A9D`,
    `0x12DDD`, `0x35FCF`), two of them followed by `wrmsr`; setup question `0x1557` read
    immediately before the conditional enable; a `CPUID.1:ECX[5]` + `[6]` test at `0x65B7`;
    and the setup-menu strings in the Multilanguage part.
14. **No `CPUID.1:ECX[5]` test in the *uncompressed* code** — the only live one is SLAB
    `0x65B7` (item 13).

**Inferred (labelled):**
* That the `F000:8F08` service called with `AX = 0x1557` is AMI's "read setup variable"
  helper. The call site and the argument are proved; the callee is in `RUN_CSEG` (load
  `0xF0000`, §14.5.G) and is decoded: question id in `AX`, result flag in `ZF`.
* That selector `0x28` is the flat/ROM code selector used to call the PE module, and that
  the PE module is relocatable and patched at load.
* The "what a warm-boot flag may legitimately skip" list.

---

## 9. Reusable method for other ASUS/AMI ROMs of this generation

This is the part intended to transfer to other boards.

### 9.1 Step 1 — classify the image before reading any code

Write a 64 KiB-bank entropy + fill-run map first (`tmp/bios/recon.py`,
`tmp/bios/codec_test.py`). On this ROM that immediately separates *four* kinds of region:
code (~6.3–6.6), compressed (~7.9–8.0), `0xFF` fill, `0x00` fill. Without that map, every
later opcode count is garbage.

**Rule of thumb:** in a 1 MiB AMI ROM, `0F 32`/`0F 30` counts around 100 are ~50 % noise.
Never quote a raw count; always attribute each hit to a region with entropy < 7.

### 9.2 Step 2 — find the PE32 modules; they are the real firmware modules

The fingerprint is:

```
4D 5A ?? 00 03 00 00 00 04 00 00 00 FF FF 00 00 B8 00 00 00 00 00 00 00 40 00 00 00
... 00*20 ...
?? at +0x3C == 0xB8
'P','E',0,0 at +0xB8,  Machine == 0x014C, SizeOfOptionalHeader == 0x00E0,
                       Optional magic == 0x010B, SectionAlignment == FileAlignment,
                       ImageBase == 0
```
Scanning for `PE\0\0` **and validating** the COFF/optional headers found exactly two in this
ROM — the module and its duplicate — which is what let me nail the module extents
(`0x8900` and `0x8900`, each followed by `0x2000` of `0xFF`). Validation matters: a bare
`PE\0\0` search produces false positives inside compressed data.

Also check for the AMI name header: an 8-byte `[A-Z0-9_$]` string such that
`name_offset + 0x2C` is an `MZ` with `e_lfanew == 0xB8`. That recovered `AMIEBBLK`.
**[proved for this ROM; [inferred] that the `MZ`/`e_lfanew=0xB8`/PE32 layout is AMI's
generic boot-block module container for this era]**

### 9.3 Step 3 — audit MSR 0x3A three ways, in this order

1. **Immediate forms.** `66 B9 3A 00 00 00`, `B9 3A 00 00 00`, `6A 3A 59`, `B1 3A`,
   `66 B1 3A`, `BA 3A 00 00 00`, `66 BA 3A 00 00 00`, `B8 3A 00 00 00`.
   **Do not stop at `66 B9`** — a 32-bit module uses bare `B9`, and a compiler may use
   `mov cl,0x3A`.
2. **Table-driven loops.** Look for `movzx ecx, word [cs:...]` / `movzx ecx, word [esi]`
   followed by `rdmsr`/`wrmsr`. In this ROM:
   `66 2E 0F B7 0D` (16-bit, `cs:di`), `67 66 2E 0F B7 0E` (32-bit, `cs:esi`),
   `66 2E 0F B7 0E`. Then **dump the table** and check it for `0x3A`. In this ROM the
   tables are the MTRRs (§5.2).
3. **Indirect.** Any `wrmsr` whose `ECX` was not set inside the function — resolve it by
   hand. There were five such sites here; all resolved to `0x2D`, `0x11E`, `0x800` and the
   MTRR table.

Only after all three come back empty can you say "the BIOS does not program 0x3A".

### 9.4 Step 4 — if a board *does* lock it, the patch is one site

If you find the canonical read-modify-lock idiom

```
mov ecx,3Ah ; rdmsr ; test al,1 ; jnz skip ; or eax,1 ; wrmsr ; skip:
```

then the BIOS is locking without enabling, and the fix is to change the **OR immediate**
from `1` to `5` (enable bit 2 as well):

| original bytes | patched bytes | note |
|---|---|---|
| `66 0D 01 00 00 00` (`or eax,1`) | `66 0D 05 00 00 00` | 16-bit code path |
| `0D 01 00 00 00` (`or eax,1`) | `0D 05 00 00 00` | 32-bit code path |
| `83 C8 01` (`or eax,1`, imm8) | `83 C8 05` | most common |
| `0C 01` (`or al,1`) | `0C 05` | if only AL is touched |
| `24 FE` / `83 E0 FE` (`and`, clearing bit 0) | `90 90` / `90 90 90` | alternative: unlock so software can set it |

Prefer the `or …5` form: it enables VT-x *and* keeps the lock, which is what the platform
expects. The `and`-patch leaves the MSR unlocked, which also works (software can then
enable at runtime) and is strictly safer to get right, but is less faithful.

**Before patching, confirm the site is on the live path** — in an AMIBIOS8 ROM the same
statically-linked helper can appear in two or three modules (this ROM has the MTRR helper
at `0x0C7BFB` *and* `0x0E6C27`). Patch all copies, or verify which one runs.

### 9.5 Step 5 — prefer the routes that need no reflash

In order of safety:

1. **Runtime `wrmsr(0x3A, …)` from a ring-0 driver.** Works whenever `rdmsr(0x3A)` reads
   `0x0` or `0x4`. No firmware modification, fully reversible (a reboot undoes it),
   cannot brick anything. **On this board it does not apply** — POST locks the MSR
   (§14.5/§14.6) — but it remains the right first move on any board whose BIOS leaves it
   unlocked, and it is how you *find out* which kind of board you have.
2. **Flip the setup/NVRAM variable.** Only helps if the variable actually feeds a `wrmsr` —
   on this board it does (question `0x1557`, §14.5), which is the route to use here.
   On AMIBIOS8 the setup variable store is *not* UEFI variables — it is a checksummed block
   in CMOS/extended CMOS or in the NVRAM area, so `setup_var`/RU.efi from the UEFI world
   does **not** apply. Use **AMIBCP** for this class of ROM (see §9.6).
3. **ROM patch (§9.4).** Last resort.

### 9.6 Where AMIBCP fits (optional, not required)

AMIBCP for AMIBIOS8 opens these ROMs directly, because it ships AMI's own decompressor —
which is exactly the component I could not reproduce (§4). If you have AMIBCP:

* **To just answer "is there a VT-x option and what controls it?"** — open the ROM, go to
  *Setup Configuration → CPU Configuration*, find *Intel Virtualization Technology*, and
  look at its **Show / Access** flags and its **variable offset**. That tells you
  immediately whether the option exists, whether it is hidden, and which NVRAM bit it owns.
* **To unhide it** — set *Show* to `YES`/`USER`, save, reflash. This is far safer than
  hand-patching bytes, but it still requires a reflash.
* **To finish my §4** — use AMIBCP (or AMI's `MMTOOL`-equivalent for AMIBIOS8) to extract
  and decompress the individual modules, then run the §5.3 audit on the decompressed
  *CPU* and *Setup* modules. That is the single highest-value next step.

AMIBCP is a GUI and was **not** used for any result in this document; nothing here depends
on it.

### 9.7 Limits of the method

* It only proves negatives over **uncompressed** code. A BIOS that keeps its CPU module
  compressed will defeat §5 — the fix is to decode the container (§14: AMIBIOS8 parts +
  LH5), not to give up on the question.
* The `PE\0\0`-plus-validation scan finds AMI PE modules; it will not find modules in a
  different container (e.g. UEFI FFS volumes — a different generation, different tools).
* The `or imm` patch form assumes the canonical idiom. Compilers also emit
  `bts eax,2` (`0F BA E8 02`), `or al,5`, or a value precomputed in a register; always read
  the actual site rather than pattern-matching.
* Entropy thresholds are ROM-specific; recalibrate per image.
* Nothing here says whether *your* CPU has VT-x. That is `CPUID.1:ECX[5]`, full stop.

---

## 10. What remains unresolved

1. **The decompressor / container format — CLOSED (§14).** The region is not a
   codec at all for its first 133 KiB (Intel microcode), and the module set is an AMIBIOS8
   part chain compressed with LH5; both are decoded and the decoded modules are byte-verified
   against an independent implementation. The gate is in there (§14.5).
   → **Still not decoded:** the boot block's own compressed body at `0x0F7000`–`0x0FBFFF`
   (20 KiB, entropy 7.9910). It is not part of the AMI part chain and no immediate reference
   to it exists (§4). The services the SLAB calls at `F000:8xxx` live there, so
   the boot block is self-decompressing; recovering its codec is the next useful step, and it
   is *not* needed for the 0x3A verdict.
2. **Selector `0x28`'s base** when the boot block far-jumps into the PE module at
   `0x0F3273` (`jmp word 0x28:dword 0x6CD0`). The GDT the boot block installs was not
   located, so the mapping from `0x28:0x6CD0` to a physical address is unconfirmed. This
   does not affect any §5 or §7 conclusion.
3. **The `0x0B0000` header fields** (`0x60 / 0x08 / 0x10 / 0x18 / 0x47 / 0x18`) and the
   8-byte descriptor table at `0x0B0020` are not decoded. `0x60` is certainly the code
   offset; the rest is inferred to be entry-point/section metadata.
4. **The 1101 setup menu's VT-x item — RESOLVED (§14.5).** The menu text exists
   ("Intel(R) Virtualization Tech", with a help text that ends *"Note: A full reset is
   requried to change the setting"*), it is setup question `0x1557`, and it is wired to the
   `wrmsr` at SLAB `0x12A9D`/`0x12DDD`. Whether the item is *visible* in a given setup menu
   revision is still a per-image question (AMIBCP answers it), but it is not
   "decorative or absent": the POST code reads it.
5. **`0x0FC5CC`–`0x0FEFFF`, 10 804 zero bytes.** Presumed reserved/padding, unverified.
6. **Runtime confirmation.** Everything about the MSR's actual value on real hardware is
   predicted, not measured. The one-instruction `rdmsr(0x3A)` test in §6.3 settles it.
7. **`0xB030`–`0xB830` (2 KiB inside the microcode part).** Sits between the `0x10660`
   update and the `0xF64` one; it starts with a header-shaped record (`rev 0xB`,
   date 2007-05-10, signature `0x00000F65`) whose DataSize/TotalSize are zero and whose dword
   sum does not validate. Treated as a truncated/other-vendor record; harmless for the
   audit, unexplained in detail.

---

## 11. Scripts and artefacts

All under **`tools/bios/`** (every `tmp/bios/…` path mentioned elsewhere in this
document maps to
`tools/bios/…`). Each script prints the addresses it relied on, so any claim
above can be re-derived. Set `BIOS_ROM` to your own copy of the image first —
see §1 for the SHA-256; `tools/bios/README.md` has the one-line recipe.

| Script | Purpose |
|---|---|
| `recon.py` | size/hash, per-64 KiB entropy, 4 KiB page map, opcode census, string hunt |
| `scan_headers.py` | region hexdumps, 8-char name candidates |
| `find_msr3a.py` | all `0F 32`/`0F 30` with 40-byte context; all `ECX=0x3A` encodings |
| `msr_numbers.py` | per-site MSR-number inference (the heuristic first pass) |
| `layout.py` | reset chain, `E9 C3 00` / `EA …F0` trampolines, region-similarity tests |
| `jumptable.py` | decodes the 49-entry table at `F000:0070` |
| `warmboot.py` | `0x1234` / `0040:0072` / CMOS-port searches |
| `cmos_scan.py` | complete CMOS index census; BDA instruction-form census |
| `find3a.py` | literal `0x3A` search; dumps indirect-`ECX` MSR sites |
| `flataddr.py` | `0xFFF00000`-window and segment-base immediate scan |
| `bb_offsets.py` | boot-block file-offset immediates; blob boundaries |
| `mzscan.py` | `MZ` header scan and validation |
| `codec_test.py` | exact entropies, duplicate-module extent, zlib/lzma/bz2 tests |
| `extract_modules.py` | carves the 11 artefacts into `modules/` + `manifest.json` |
| `cpu_module.py` | **capstone recursive descent of `0x0B0000`; the MSR audit of §5.2** |
| `pe_module.py`, `pe_module2.py` | PE32 parse + capstone recursive descent of the PE module |
| `ndis.py` | thin wrapper around `tools/nasm-3.02/ndisasm.exe` for spot checks |

Added for the MMTool attempt (§13), under `tools/bios/mm/`:

| Script | Purpose |
|---|---|
| `mmtool_cli.py` | run `MMTOOL326.exe` with a hard timeout, scripted stdin keys, full stdout/stderr capture + `meta.json` per run |
| `mmtool_res.py` | parse the PE resource tree: menu bar, dialog captions, string table (the §13.4 click-path) |
| `audit3a.py` | **the independent three-method 0x3A audit of §13.6**, region-attributed from `modules/manifest.json` |

Added for the container decode of §14, under `tools/bios/`:

| Script | Purpose |
|---|---|
| `rompath.py` | resolves the ROM (`$BIOS_ROM`, `./P5G41T-M-LX-ASUS-1101.ROM`, or the original `tmp/bios/`), verifies the SHA-256 |
| `lh5.py` | **pure-Python LH5 (LZH) decoder** — 8 KiB LZSS + static Huffman, LHA's `-lh5-` method |
| `ami_parts.py` | `AMIBIOSC` ABC header + backwards `seg:off` part chain + 20-byte part header |
| `decode_parts.py` | walks the chain and decodes every part with `lh5.py`; writes `out/decoded/*.bin` + `manifest.json` |
| `blockmap.py` | **the real structure map** (§14.1–§14.3): microcode updates, part chain, and what every 4 KiB "block" of the old model is; writes `blockmap.csv` |
| `audit_decoded.py` | **the 0x3A / `CPUID.1:ECX[5]` audit over the decoded modules** (§14.5): hits, aligned disassembly, SLAB block mapping, setup question `0x1557` |

Generated artefacts (all git-ignored; regenerate with `python extract_modules.py` etc.):

| File | Contents |
|---|---|
| `modules/manifest.json` | offsets, sizes, SHA-256 for all 11 carved regions (**committed** — it is metadata) |
| `modules/03_cpu16_module.bin` | the CPU module (the MSR audit target) |
| `modules/05_pe_module.bin`, `07_amiebblk_module.bin` | the PE32 module and its duplicate |
| `modules/08_bootblock_F.bin`, `10_reset_tail.bin` | boot block + reset vector |
| `pe_text.asm` | disassembly listing of the PE module's `.text` |
| `cpu_module.txt` | the full `0x0B0000` MSR dump |
| `fbank.asm` | linear `ndisasm -b 16` listing of `0xF0000`–`0xFFFFF` |

## 12. Safety note

The P5G41T-M LX has a **soldered SPI flash and no dual-BIOS / no recovery jumper**.
A bad reflash therefore means an external SPI programmer and a clip — the board is not
recoverable from software. Given §6.3, **there is no reason to reflash this board at all**:
the runtime `wrmsr(0x3A, 0x5)` path is sufficient, is fully reversible by rebooting, and
cannot brick anything. Any ROM patching described in §9.4 is for *other* boards, and even
there should be treated as a last resort with an external programmer on hand.

---

## 13. The MMTool 3.26 attempt — a dead end, bypassed by §14

Goal: use AMI's own module tool to decompress the container of §4. Outcome: **the tool
cannot run on this machine**. Everything in §5–§7 stands unchanged; §13.6 is an
independent re-run of the §5 audit over the whole image, and §14 decodes the container
without MMTool.

Working copy: `tmp/bios/mm/work.ROM`, byte-identical to the original
(SHA-256 `371F4F49…8DE97403` before **and** after every invocation; the original in
`tmp/bios/` was never passed to MMTool). Artefacts, logs and the full command lines are in
`tmp/bios/mm/` (`manifest.json` there records the attempt).

### 13.1 What the binary is

| Property | Value | How |
|---|---|---|
| Size / SHA-256 | 327 792 B / `C5A64EA7…1BAC98` | `Get-FileHash` |
| PE subsystem | **2 = `WINDOWS_GUI`** (no console allocated by the loader) | PE optional header +0x44 |
| Machine / image base | `0x014C` (i386, WoW64) / `0x400000` | PE |
| Imports | `KERNEL32 USER32 GDI32 ADVAPI32 COMCTL32 oledlg OLEPRO32 WINSPOOL comdlg32 ole32 OLEAUT32` | import directory |
| Own banner | `MMTOOL 2.32 BETA / Copyright (c)2003 American Megatrends, Inc.` | string @ `0x386C0`-ish |
| **No `msvcrt` import** | CRT is statically linked; the *only* file-open API imported is `CreateFileA` (+`ReadFile`/`SetFilePointer`/`GetFileSize`/`CloseHandle`) | import table, 337 functions total |

`Subsystem = 2` is why running it with **no arguments produces no stdout at all**: the GUI
path writes nothing to the inherited handles. It is *not* proof that the tool is GUI-only —
see §13.2.

### 13.2 The CLI is real, and it is documented inside the binary

`MMTOOL326.exe` carries its own usage text at file offsets `0x38778`–`0x38F60`
(read directly out of `.rdata`; no guessing, no black-box probing):

```
  Extract a module:
    MMTOOL <ROM file> </e or /ec> <module id> <module file> [vid] [did]

  Delete an existing module:
    MMTOOL <ROM file> /d <module id> [vid] [did]

  Replace an existing module:
    MMTOOL <ROM file> </r or /rc> <module id> <module file> [vid] [did]

  Insert a new uncompressed or compressed module:
    MMTOOL <ROM file> </i or /ic> <module id> <module file> [vid] [did]

  Insert a new linked PCI Option ROM module:
    MMTOOL <ROM file> </i or /ic> </l> <module id> <vid> <did>

  Insert a new module compressed, using file with uncompressed module:
    MMTOOL <ROM file> </i> </y> <module id> <module file> [vid] [did]

  Argument definitions:
    /e          - Extract module and uncompress it
    /ec         - extract module in compressed form
    /i          - Insert module using uncompressed module file
    /ic         - module being inserted is already compressed
    /r          - Replace module using uncompressed module file
    /rc         - module to replace with is already compressed
    /d          - Delete module from ROM file
    /y          - Compress module when inserting uncompressed module
    /l          - Insert linked PCI Option ROM module      <- NOT "list"
    module id   - 2 digit hexadecimal module id. (i.e. 00 - 3F)
    ROM file    - Path/filename of ROM file with extension
```

Two things worth stating plainly, because the assignment assumed otherwise:

* **`/L` is not a list switch.** `/L` is not recognised at all and falls through to the
  usage menu. **There is no listing command in MMTool 3.26** — module enumeration exists
  only in the GUI (the `SysListView32` controls of dialog 102).
* **Switches are case-sensitive**: `/e` works (reaches the extract code), `/E` falls through
  to the usage menu. The ROM must be **argv[1]**; `MMTOOL /e 0C out.bin rom` also falls
  through to the usage menu.

Observed behaviour (all captured to `tmp/bios/mm/logs/*.stdout.txt`):

| Invocation | Result |
|---|---|
| `MMTOOL326.exe` (no args) | **exit `0xC0000005`** after 1.34 s, 0 bytes stdout |
| `MMTOOL326.exe /?` | prints the menu (589 B) and waits for a key — **this is the only working mode** |
| `MMTOOL326.exe -h` (alone) | exit `0xC0000005` |
| `MMTOOL326.exe <ROM> /L` | prints the usage menu (because `/L` is unknown) |
| `MMTOOL326.exe <ROM> /e 00 out.bin` | exit `0xC0000005` after 1.1 s, no output file |
| `MMTOOL326.exe <ROM> /e 0C out.bin` | exit `0xC0000005`, no output file |
| `MMTOOL326.exe <ROM> /E 0C out.bin` | usage menu (case-sensitive) |

The `/?` menu text, verbatim (this is the only thing the tool ever prints):

```
  ----------------------------------------------------------------------------
  | MMTOOL 2.32 BETA                                                         |
  | Copyright (c)2003 American Megatrends, Inc.                              |
  ----------------------------------------------------------------------------

  1.  Display program usage
  2.  Display program argument definitions
  3.  Display module id codes

  Press Esc to exit MMTool...
```

The menu is **not drivable by redirecting stdin**: a scripted `1`,`2`,`3`,`ESC` sequence on
a stdin pipe produced no reaction (logs `23_usage_menu`), and the binary imports
`ReadConsoleInputA` — it reads the *console input buffer*, not the redirected handle. That
is a console-input API, not a GUI, but driving it would need a real console fed with
synthetic input records, which was not attempted.

### 13.3 Why every operation fails: the tool never opens the ROM

`cdb` (Debugging Tools for Windows, x86) on the failing invocation:

```
(4f48.4e4c): Access violation - code c0000005 (first chance)
ChildEBP RetAddr   Args to Child
001afc54 0040abfb  0044a7d0 0044a7d0 ffffffff  MMTOOL326+0x112b5
001afec4 0042f77f  0041abf7 00000000 00328000  MMTOOL326+0xabfb
001aff74 765a5d49  00328000 765a5d30 001affdc  KERNEL32!BaseThreadInitThunk+0x19
```

Disassembling `0x112B5` (file offset = RVA in `.text`):

```
0112AD  8B 44 24 04        mov  eax,[esp+4]        ; pointer to the ROM image object
0112B1  8B 4C 24 08        mov  ecx,[esp+8]
0112B5  66 8B 80 62 04 00 00   mov ax, word ptr [eax+0x462]   <-- fault, eax = 0
0112BC  66 89 01           mov  [ecx],ax
```

and the caller (`0x110FA`) passes the global `[0x44A890]` as that pointer:

```
011104  FF 35 90 A8 44 00  push dword ptr [0x44A890]
01110A  E8 9E 01 00 00     call 0x112AD
```

`0x44A890` is the **ROM-image global** and it is NULL, because nothing loaded a ROM. Proof
that no ROM was ever *touched*, by breakpointing `NtCreateFile` for the whole run
(`KD`-level, so `CreateFileA`/`CreateFileW`/`_open`/`open` are all covered):

```
>>> NtCreateFile
73702350  "\Device\DeviceApi\CMApi"
>>> NtCreateFile
76dd5514  "\Device\ConDrv\Server"
>>> NtCreateFile
76dc3950  "\Reference"
>>> NtCreateFile
76d8e690  "\Connect"
>>> NtCreateFile
76dd54b4  "\Input"
>>> NtCreateFile
76dd5504  "\Output"
```

**Six opens, all console/device-API. Not one file on disk, so `work.ROM` was never opened.**
This is not a property of the ASUS ROM: the identical crash (`0x112B5`) is produced by a
missing file, by a 1 MiB file of zeros, and by a relative 8.3 path. It is a defect in this
build of MMTool, not a rejection of this ROM. **[proved]**

GUI mode is broken too — with no arguments the tool dies at `MMTOOL326+0x11153`
(`cmp word ptr [esi+0x11Ch],bx`) with `esi = 0xF00DBAAD`, an uninitialised poison pointer,
and again opens no file:

```
00411153  66 39 9E 1C 01 00 00   cmp word ptr [esi+11Ch],bx   ds:002b:f00dbbc9=????
```

Compatibility shims were tried as the obvious remedy (transient `__COMPAT_LAYER`, no
registry change): `WIN7RTM` and `VISTASP2` — still `0xC0000005`; `WINXPSP3` — cannot even
start (`CreateProcess` fails with `WinError 740`, the XP layer requires elevation).
**[proved: those three shims do not fix it]**

### 13.4 What a human with a working MMTool would click

Recovered from the PE resource tree (`tmp/bios/mm/mmtool_res.py`), not guessed:

* Menu bar: **`File`** → **`Load ROM`** (id 32772), **`Save ROM`** (32773).
* Main window (dialog 102, caption `MMTool`) has the buttons **`Load ROM`**, **`Save ROM`**,
  **`Save ROM as..`**, **`&Close`**, and four list controls
  (`SysListView32`: `List0`…`List3`) — `List1` is the module table.
* To **list** modules: `File → Load ROM`, pick the ROM. The module list is then populated
  with one row per module ID (`00`–`3F`). There is no other way — no `/L`, no text mode.
* To **extract**: select the module row, open the **`Extract`** dialog (resource 109), which
  has `Module file:` + `Browse`, `Module ID:`, `Offset:`, `Segment:`, the radio pair
  **`As is in the ROM file`** / **`In uncompressed form`**, and the **`Extract`** button.
  Pick `In uncompressed form` — that is the option that would run AMI's decompressor.
* Related dialogs, for completeness: 106 `Insert`, 107 `Replace`, 108 `Delete`,
  137 `NCB`, 138 `ROM Info` (another list control), 139 `RomHole`, 140 `CPU PATCH`.

For **batch extraction of all 64 IDs** a human would have to repeat dialog 109 sixty-four
times; there is no "extract all".

### 13.5 Consequence for the assignment

> *(§14 obtains the module table, the modules and the answer without MMTool.
> What follows is the record of why the tool was abandoned, and the click-path a
> human would use on a machine where it does run.)*

* **Module table: not obtained.** MMTool has no listing command even in principle, and it
  cannot open the ROM here. The module table lives inside the container, so it is
  inaccessible by the same missing decompressor as everything else.
  For context, the ID legend that MMTool prints (its `3. Display module id codes` page, at
  file `0x38F7C`–`0x391C8`) is the AMIBIOS8 module set this tool expects to find:

  ```
  00..           (not in this build's page)        1B = Single Link Arch BIOS
  04 = Setup Client   05 = Remote     06 = DMI Data   1C = BCP data area
  07 = Green PC       08 = Interface  09 = MP         1D-1F = Reserved
  0A = Notebook       0B = INT 10     0C = ROMID      20 = PCI Option ROM
  0D = INT 13         0E = OEM Logo   0F = ACPI Table Generator
  17 = BIOS Debug     18 = Display Manager  19 = Font Module  1A = Small Logo(s)
                                                     21 = Multi Language
                                                     22-2F = Reserved
  ```

  "`04 = Setup Client`" is the **`Setup` module** the assignment asks about — it is module
  ID `04`, and it would be the one to extract with `/e 04`. Its setup-variable definition
  (name, default, NVRAM/CMOS offset) is inside that module, so it is blocked on the same
  decompression. **No setup variable could be identified, and no `CPUID.1:ECX[5]` test
  exists in any uncompressed code (§5.5)** — so the §6 conclusion is unchanged: there is no
  BIOS gate to flip, hidden or otherwise.
* **Extracted modules: zero.** `tmp/bios/mm/extracted/` is empty and
  `tmp/bios/mm/manifest.json` records `"modules": []` together with the reason and the
  hash of the ROM before/after.
* Task item 4 ("re-run the audit over the extracted set") therefore degenerates to a
  re-run over the ROM itself, which is §13.6.

### 13.6 Independent re-run of the 0x3A audit over the whole 1 MiB

`tmp/bios/mm/audit3a.py` (new implementation, capstone 5.0.7), all three methods, every
byte offset of the image, with each hit attributed to a region from
`tmp/bios/modules/manifest.json`. Full output: `tmp/bios/mm/logs/80_audit3a.txt`.

**Method 1 — immediate forms.** 12 encodings scanned
(`66 B9 3A 00 00 00`, `B9 3A 00 00 00`, `66 BA…`, `BA…`, `66 B8…`, `B8…`, `66 B1 3A`,
`B1 3A`, `6A 3A 59`, `6A 3A 58`, `C6 C1 3A`, `66 C7 C1 3A 00`):

| pattern | hits | where |
|---|---|---|
| all 11 *operand-size-correct* forms | **0** | — |
| `B1 3A` (`mov cl,0x3A`) | 8 | `0x013F85 0x02FB2E 0x03B7EE 0x042E16 0x055756 0x0589C2 0x061FF8 0x079714` — **all inside `01_capsule.raw`** (compressed) |

So the only `3A`-bearing byte pair in the image is 8 bytes of noise in a region that has no
instruction stream. **[proved]**

**Method 3 — indirect.** Every `0F 30`/`0F 32` pair in the image was re-examined by
backward disassembly (16 alignments, best run chosen):

| region | `wrmsr` | `rdmsr` |
|---|---|---|
| `01_capsule.raw` (compressed) | 5 | 9 |
| `02_blob_B8000.bin` | 1 | 0 |
| `03_cpu16_module.bin` | 54 | 57 |
| `05_pe_module.bin` | 4 | 0 |
| `07_amiebblk_module.bin` | 4 | 0 |
| `08_bootblock_F.bin` | 54 | 57 |
| **image total** | **122** | **123** |

(For scale: a 2-byte pattern occurs ~16× by chance in 1 MiB, so the 15 hits in compressed
data are pure noise — exactly as §5.1 says.)

Of the 230 pairs that fall inside code regions, 227 resolve to a nearby `mov ecx,imm` /
`mov cx,imm`; **none of them is `0x3A`** — the immediate set is
`0x017 0x01B 0x02C 0x02D 0x08B 0x0CD 0x0E2 0x0EE 0x0FE 0x079 0x11E 0x194 0x198 0x199 0x19D
0x1A0 0x1A1 0x200–0x20F 0x250 0x258 0x259 0x268–0x26F 0x2FF` (MTRRs, APIC base,
MISC_ENABLE, microcode signature, perf status, MCG caps, and the platform's other CPU
MSRs). The three that did not resolve:

| site | kind | resolution |
|---|---|---|
| `0x0B10D6` | `wrmsr` | **ECX = `0x200`** (`66 B9 00 02 00 00` at `0x0B10D0`) — MTRR PHYSBASE0 |
| `0x0F1CC6` | `wrmsr` | **ECX = `0x200`** (`66 B9 00 02 00 00` at `0x0F1CC0`) — same routine, boot-block copy |
| `0x0B56A7` | "`rdmsr`" | **not an instruction**: `80 E1 0F` (`and cl,0x0F`) followed by `32 ED` (`xor ch,ch`); the `0F 32` is two operand bytes |

**Method 2 — table-driven.** The `[cs:…]`-relative ECX loads resolve to **three** tables
(the earlier audit had two; this audit has eight):

| table | entries | contents | `0x3A`? |
|---|---|---|---|
| `0x0B2B41` (CPU module) | 28 words | `02FF 0250 0258 0259` + fixed MTRRs `0268–026F` + variable MTRRs `0200–020F` | **absent** |
| `0x0F3506` (boot block) | 28 words | identical copy | **absent** |
| `0x0B123F` (CPU module) | 8 words | `0268 0269 026A 026B 026C 026D 026E 026F` (fixed-MTRR fix-up loop at `0x0B120B`) | **absent** |
| `0x0F1E2F` (boot block) | 8 words | identical copy | **absent** |

The fix-up loop is 8 iterations, not 16: `inc cx` appears twice per iteration
(`0x0B121C`, `0x0B1231`) against `cmp cx,0x10`, and `add di,2` per iteration.

**Conclusion of §13.6 — unchanged from §5.5:**

> Over **100 % of the uncompressed image** (every region with an instruction stream:
> `0x0B0000–0x0B7FFF`, `0x0C1000–0x0C9900`, `0x0E002C–0x0E892C`, `0x0F0000–0x0FC5CC`,
> plus `0x0FF000–0x0FFFFF`), there is **no site, of any of the three kinds, that loads
> `0x3A` into ECX**. `IA32_FEATURE_CONTROL` is never written. **[proved]**
> For the compressed container the question is **not answerable by byte search at all** —
> a compressed instruction stream does not contain its own opcodes — so it stays
> **[inferred]**, and §4's codec is still the only way to close it.

### 13.7 The container is segmented, not one monolithic stream

The container is an **AMIBIOS8 part chain with LH5 payloads** chained from `0x0CFFEA`,
not a sequence of 4 KiB compressed records (§14.1–§14.4).  The "4 KiB record" grid is
the *Intel microcode update* grid: every update header sits at `0x30 + 0x400·k`, so the
zero tails of the `0x1000`-sized updates end on
`0x30 + 0x1000·k + 0x90 = 0xC0 + 0x1000·k`, and the "repeated 12-byte prefixes" are the
duplicate payloads of the same CPUID with `ProcessorFlags` `0x10` vs `0x01`
(`0x10676/0x60F` at `0x3030`+`0x4030`, `0x10674/0x404` at `0x5030`+`0x6030`,
`0x10671/0x106` at `0x7030`+`0x8030`).  The 1 024-byte zero runs are the padding of
the `0xC00`-sized `0x0Fxx` updates to that 1 KiB grid.  The modules are AMIBIOS8 parts
with an LH5 payload, not 4 KiB records at all.

### 13.8 Verdict

| Item | Status |
|---|---|
| MMTool 3.26 interface | **CLI exists** (`/e /ec /i /ic /r /rc /d /y /l /?`), case-sensitive, ROM first; **no list command** |
| MMTool 3.26 usable here? | **No.** CLI and GUI both `0xC0000005`; it never opens the ROM file |
| Module table | **not obtained** |
| Extracted modules | **0** |
| 0x3A over uncompressed code | **0 sites** — re-proved, three methods (§13.6) |
| 0x3A over the compressed container | **RESOLVED (§14.5): four sites in the decoded SLAB, two of them writes** |
| Original ROM integrity | **unchanged**, SHA-256 `371F4F4917EB40B3D761F2CABB306F8F7C570934596967A6EB4C93AE8DE97403` |

**The gap is closed** — not by MMTool, but by decoding the container directly (§14). MMTool's
click-path (§13.4) and AMIBCP remain valid routes for a human on another machine, and are no
longer needed for this question.

---

## 14. The container decoded — Intel microcode + AMIBIOS8 parts

Everything in this section is reproducible from the ROM with `tools/bios/`:

```
python tools/bios/blockmap.py        # the map and the header tables of §14.1-§14.3 (+ blockmap.csv)
python tools/bios/decode_parts.py    # LH5-decode all parts, verifies sizes, writes out/decoded/
python tools/bios/audit_decoded.py   # the 0x3A / CPUID.1:ECX[5] audit of §14.5
```

### 14.1 What `0x000C0`–`0x7E751` really is

| Range | Size | Content | Evidence |
|---|---|---|---|
| `0x00030`–`0x020838` | 133 128 B | **AMI95 part `0x11` "P6 Microcode"** (stored, not compressed): 28 Intel microcode updates occupying 118 784 B, the rest 1 KiB-grid padding and one unexplained 2 KiB record (§10.7) | 28 headers with `HeaderVersion=1`, BCD date, CPUID signature, `LoaderRevision=1`, and a **dword sum of exactly 0** over `TotalSize` |
| `0x020840`–`0x07E751` | 384 785 B | **compressed parts of the AMIBIOS8 chain**: SLAB `0x20854` (200 028 B), `0xF2` `0x515C4`, `0xF5` `0x62544`, PCI ROM `0x6ADD4`, Setup Client `0x731DC`, Multilanguage `0x78878`, ADM `0x7CF5C` | part headers + successful LH5 decode (§14.3/§14.4) |

The chain also owns parts *outside* that region (`0xB0000` Memory Sizing, `0xB9330` PCI ROM,
`0xCB914` Interface, `0xCC0D0`… Font/LOGO/ROM-ID, `0xBFC64` SLIC, `0xC0510` ADM Font,
`0xC0AC0` Small Logo, `0xCEA00` DMI, `0xCEDC8` PXE, `0xCF11C` Image Info); the "container" was
never a container, just the largest compressed stretch.

**The three observations that created the 4 KiB-block model are fully explained:**

* *57-byte zero runs ending on `0xC0 + 0x1000·k`*: every microcode header sits at
  `0x30 + 0x400·k`, and the updates are zero-padded to that 1 KiB grid. A `0x1000`-sized
  update ends at `0x30 + 0x1000·k + 0xFD0`; its last `0x39` bytes are padding, so the run
  ends at `0x30 + 0x1000·k + 0x90` = `0xC0 + 0x1000·k`. The `0x1000` stride is the size of
  *those particular* updates, not a block size.
* *1 024-byte zero runs at `0xC430`, `0xD430`, …*: the `0x0Fxx`-era updates are `0xC00` bytes
  long, so each leaves `0x400` bytes of padding — e.g. `0xB830 + 0xC00 = 0xC430`, and the run
  at `0xC430` is the pad up to the next header at `0xC830`.
* *Identical 12-byte prefixes in adjacent 4 KiB windows*: the *payload* of an update is
  duplicated when AMI ships the same CPUID revision with `ProcessorFlags` `0x10`
  (all processors) and `0x01` (single processor). The only difference is the flags field at
  header `+0x18`, so two neighbouring 4 KiB windows share everything after it:
  `0x10676/0x60F` at `0x3030`/`0x4030`, `0x10674/0x404` at `0x5030`/`0x6030`,
  `0x10671/0x106` at `0x7030`/`0x8030`, `0x6F5/0x33` at `0x1A830`/`0x1B830`.
  That is the "repeated 12-byte prefix" — not a header.

**The per-block header hypothesis of §13.7: half right, wrong granularity.** A 12-byte prefix
carrying magic + compressed length + uncompressed length does not exist. What exists is

* a **48-byte Intel microcode header** per update, which *does* carry a signature (the CPUID
  at `+0x0C`), a revision, a date, a checksum, `DataSize` (`+0x1C`) and `TotalSize` (`+0x20`);
  the length fields **do predict the block extent exactly** — `TotalSize` is the stride to the
  next update, and the dword-sum checksum proves it; and
* a **20-byte AMI part header** per module (§14.3) carrying `PartID`, the stored flag,
  `ROMSize` (packed) and `ExpSize` (expanded), and those lengths predict the payload extent
  exactly (every part ends where the next one starts).

### 14.2 Intel microcode update header (as instantiated at `0x002030`)

```
+0x00  u32  HeaderVersion          1
+0x04  u32  UpdateRevision         0x0000070A
+0x08  u32  Date (BCD MMDDYYYY)    0x09292010  -> 2010-09-29
+0x0C  u32  ProcessorSignature     0x00010677  (CPUID.1 EAX)
+0x10  u32  Checksum               0xF3710DB6
+0x14  u32  LoaderRevision          1
+0x18  u32  ProcessorFlags         0x10
+0x1C  u32  DataSize               0x0FD0
+0x20  u32  TotalSize              0x1000
+0x24  ..   reserved, zero
```
Validation rule: the 32-bit sum of every dword of the update, over `TotalSize`, must be 0.
It is, for all 28 records. `DataSize + 0x30 = TotalSize` in every one of them.

| file | CPUID | rev | date | flags | size |
|---|---|---|---|---|---|
| `0x000030` | `0x0001067A` | `0x0A0B` | 2010-09-28 | `0x11` | `0x2000` |
| `0x002030` | `0x00010677` | `0x070A` | 2010-09-29 | `0x10` | `0x1000` |
| `0x003030` | `0x00010676` | `0x060F` | 2010-09-29 | `0x10` | `0x1000` |
| `0x004030` | `0x00010676` | `0x060F` | 2010-09-29 | `0x01` | `0x1000` |
| `0x005030` | `0x00010674` | `0x0404` | 2007-06-08 | `0x10` | `0x1000` |
| `0x006030` | `0x00010674` | `0x0404` | 2007-06-08 | `0x01` | `0x1000` |
| `0x007030` | `0x00010671` | `0x0106` | 2007-03-29 | `0x10` | `0x1000` |
| `0x008030` | `0x00010671` | `0x0106` | 2007-03-29 | `0x01` | `0x1000` |
| `0x009030` | `0x00010661` | `0x0043` | 2010-10-04 | `0x01` | `0x1000` |
| `0x00A030` | `0x00010660` | `0x0004` | 2006-12-06 | `0x03` | `0x1000` |
| `0x00B830` | `0x00000F64` | `0x0004` | 2005-12-23 | `0x34` | `0x0C00` |
| `0x00C830` | `0x00000F62` | `0x000F` | 2005-12-15 | `0x04` | `0x0C00` |
| `0x00E830` | `0x00000F47` | `0x0003` | 2005-04-21 | `0x9D` | `0x0C00` |
| `0x00F830` | `0x00000F44` | `0x0006` | 2005-04-21 | `0x9D` | `0x0C00` |
| `0x011030` | `0x00000F41` | `0x0017` | 2005-04-22 | `0xBD` | `0x1400` |
| `0x012830` | `0x00000F34` | `0x0017` | 2005-04-21 | `0x1D` | `0x1C00` |
| `0x014830` | `0x000006FD` | `0x00A4` | 2010-10-02 | `0x01` | `0x1000` |
| `0x015830` | `0x000006FB` | `0x00BA` | 2010-10-03 | `0x10` | `0x1000` |
| `0x016830` | `0x000006FB` | `0x00BA` | 2010-10-03 | `0x01` | `0x1000` |
| `0x017830` | `0x000006F9` | `0x0082` | 2006-09-03 | `0x01` | `0x1000` |
| `0x018830` | `0x000006F7` | `0x006A` | 2010-10-02 | `0x10` | `0x1000` |
| `0x019830` | `0x000006F6` | `0x00D0` | 2010-09-30 | `0x01` | `0x1000` |
| `0x01A830` | `0x000006F5` | `0x0033` | 2006-05-01 | `0x50` | `0x1000` |
| `0x01B830` | `0x000006F5` | `0x0033` | 2006-05-01 | `0x01` | `0x1000` |
| `0x01C830` | `0x000006F4` | `0x0026` | 2006-03-12 | `0xF5` | `0x1000` |
| `0x01D830` | `0x000006F2` | `0x005D` | 2010-10-02 | `0x01` | `0x1000` |
| `0x01E830` | `0x000006F1` | `0x0012` | 2005-11-29 | `0x27` | `0x1000` |
| `0x01F830` | `0x000006F0` | `0x0005` | 2005-08-18 | `0x01` | `0x1000` |

That is a normal AMI microcode bundle for the LGA775 line (Penryn plus the 65 nm and 90 nm
families), stored verbatim, uncompressed — which is why the entropy map saw 7.8 there.

### 14.3 AMIBIOS8 part chain

The `AMIBIOSC` ABC header at `0x0CFFEA`:

```
+0x00  char[8]  "AMIBIOSC"
+0x08  char[4]  version   "0800"
+0x0C  u16      CRC length 0xFFFF
+0x0E  u32      CRC32      0xE3D9D03C
+0x12  u16      BeginLo   0x0014
+0x14  u16      BeginHi   0xAFFE      -> first part at 0xAFFE0 + 0x14 = 0x0AFFF4
```

Each part is a 20-byte header (12 bytes when stored) followed by its payload:

```
+0x00 u16 PrePartLo  \  previous part, real-mode seg:off; 0xFFFF in either half = last
+0x02 u16 PrePartHi  /
+0x04 u16 CSize        size for STORED parts (0 or 0xFFFF -> 32-bit size in the 8 bytes before)
+0x06 u8  PartID       04 Setup Client, 11 P6 Microcode, 1B SLAB, 20 PCI AddOn ROM, ...
+0x07 u8  IsComprs     0x80 = STORED (the flag is inverted); 0x00 = LH5
+0x08 u32 RealCS       load address / PCI vendor:device / language id
+0x0C u32 ROMSize      packed length            (compressed parts only)
+0x10 u32 ExpSize      expanded length          (compressed parts only)
+0x14 ...  payload     LH5 stream, or raw bytes for stored parts at +0x0C
```

| header | id | name | kind | payload | decoded | sha256[0:16] |
|---|---|---|---|---|---|---|
| `0x0AFFF4` | `0x15` | Memory Sizing | stored | 37 628 | = payload | `FB2D019111474843` |
| `0x000024` | `0x11` | P6 Microcode | stored | 133 128 | = payload | `BC4C34EFA60F1ED5` |
| `0x0CB908` | `0x08` | Interface | stored | 1 948 | = payload | `E686911C20F72EC3` |
| `0x0CC0C4` | `0x30` | Font Database | stored | 76 | = payload | `9AF582F1EEE604BB` |
| `0x0CC124` | `0xFC` | Asrock LOGO JPG | stored | 16 | = payload | `5AC6A5945F165009` |
| `0x0CC148` | `0x0C` | ROM-ID | stored | 8 | = payload | `00E0078B07C95F98` |
| `0x020840` | `0x1B` | **SLAB** | LH5 | 200 028 → 384 095 | ok | `7EEB58AE6FC01826` |
| `0x0515B0` | `0xF2` | (unnamed) | LH5 | 69 482 → 70 884 | ok | `7A2F1DF800143D02` |
| `0x062530` | `0xF5` | (unnamed) | LH5 | 34 939 → 64 200 | ok | `45ED74D2112B9468` |
| `0x06ADC0` | `0x20` | PCI AddOn ROM | LH5 | 33 778 → 65 536 | ok | `3282F0C4E59741E8` |
| `0x0B931C` | `0x20` | PCI AddOn ROM | LH5 | 26 910 → 47 104 | ok | `A6FD03FED2F8C0FD` |
| `0x0B9308` | `0x20` | PCI AddOn ROM | LH5 | 26 912 → 51 753 006 | **fail** | – (bogus header) |
| `0x0731C8` | `0x04` | **Setup Client** | LH5 | 22 150 → 35 891 | ok | `47C9AC3D49EC7D71` |
| `0x078864` | `0x21` | **Multilanguage** | LH5 | 18 125 → 39 842 | ok | `ADB70F4AB9F8BD57` |
| `0x0CC164` | `0x0E` | OEM Logo | LH5 | 10 354 → 308 216 | ok | `7625DFB0A4B0ADDC` |
| `0x07CF48` | `0x18` | ADM (Display MGR) | LH5 | 6 141 → 16 965 | ok | `72132E7190714A8A` |
| `0x0BFC50` | `0xF0` | SLIC / backup util | LH5 | 2 218 → 13 576 | ok | `BFB374B50F957D22` |
| `0x0C0510` | `0x19` | ADM Font | LH5 | 1 436 → 4 868 | ok | `2ADD726E9B0E27EC` |
| `0x0C0AC0` | `0x1A` | Small Logo | LH5 | 1 330 → 9 890 | ok | `1184E70457BEBB57` |
| `0x0CE9EC` | `0x06` | DMI Data | LH5 | 945 → 3 072 | ok | `68158A8E9B6A942F` |
| `0x0CEDB4` | `0x2B` | PXE Code | LH5 | 839 → 1 360 | ok | `093E02FF1B0AB46E` |
| `0x0CF110` | `0x80` | Image Info | stored | 144 | = payload | `013DF9D5D4BF57FC` |

`0x0B9308` is a **false chain entry**, not a decoder failure: its header claims an expanded
size of 51 753 006 bytes (49 MiB out of a 1 MiB ROM) and its payload is the *part header* of
its neighbour at `0x0B931C`. Its LH5 stream fails with `Kraft sum 0x8C00 != 0x10000`, the same
"Bad table (case b)" that `bios_extract` reported for it. The real chain has two PCI ROMs
(`0x6ADD4` and `0x0B931C`), not three.

### 14.4 The codec: LH5, and how the decode was verified

`tools/bios/lh5.py` is a from-scratch Python port of LHA's `-lh5-` decoder (8 KiB LZSS, static
Huffman, tables rebuilt per 16-bit symbol count; LHA `lha-svn894` semantics). The one detail
that cost the most time: `make_table()` walks a pointer that starts in the first-level table
and then continues into the `left[]`/`right[]` tree arrays — writing the leaf symbol into
`table[]` instead silently corrupts the first table entry and produces a stream that decodes
correctly for a few dozen literals and then diverges.

Verification: for every module, the Python decode is **byte-identical** to the independent
`bios_extract` / `lh5_extract.c` decode — 19 of 19 comparable modules, same SHA-256. The
SLAB part additionally parses as a valid SLAB container (`entries=42`, `headersize=0x3D2`,
42 named segments: `POST_CSEG`, `POST2_CSEG`, `SETSVR_CSEG`, `DMI_DSEG`, …) and the decoded
stream is exactly consumed (`0x5DC5F` bytes). Win condition, per the original task: a decoded
unit that contains recognisable x86 — the SLAB part has **259 `55 8B EC` prologues, 102
`cpuid` and 261 `rdmsr`/`wrmsr`**, and one of those `rdmsr`s is the MSR-0x3A gate below.

Algorithms: **LZH/LZSS (LH5) won**. The LZ4/LZO, ARJ and RLE-then-LZ probes were not needed —
and would all have failed on a 4 KiB "block" for the simple reason that no 4 KiB block is a
compressed unit. "Plain copy" correctly describes the seven stored parts, which are
byte-identical to their payload.

### 14.5 The gate — every `0x3A` site in the decoded image

`python tools/bios/audit_decoded.py` (full output kept as `out/audit_decoded.txt`). The
`66 B9 3A 00 00 00` encoding occurs **four times**, all in the SLAB part; the `B1 3A` in the
microcode payload (`+0x13F55`) is data and no 16-bit parse lands on it.

**A. `0x124B0`, `POST_CSEG` (load `0x40000`), intra-block `+0x1772` — "is SENTER enabled?"**

```
0124B0  66 B9 3A 00 00 00   mov  ecx,0x3A
0124B6  0F 32               rdmsr
0124B8  A8 08               test al,8            ; bit 3 = SENTER
0124BA  66 61               popal
0124BC  CB                  retf
```

**B. `0x12A9D`, `POST_CSEG`, `+0x1D5F` — the primary gate (writes the MSR)**

```
012A96  9A 63 58 00 F0      lcall F000:5863
012A9B  73 3B               jnc  0x12AD8        ; not our path -> return
012A9D  66 B9 3A 00 00 00   mov  ecx,0x3A
012AA3  0F 32               rdmsr
012AA5  A8 01               test al,1           ; LOCK already set?
012AA7  75 2F               jnz  0x12AD8        ; yes -> return (BIOS will not touch it)
012AA9  66 33 C0            xor  eax,eax
012AAC  66 33 D2            xor  edx,edx
012AAF  9A 6D 64 00 F0      lcall F000:646D     ; chipset/CPU check -> ZF
012AB4  74 02               jz   0x12AB8
012AB6  0C 08               or   al,8           ; SENTER
012AB8  24 F9               and  al,0xF9        ; **clear bits 1 and 2 (VMXON enable)**
012ABA  50                  push ax
012ABB  B8 57 15            mov  ax,0x1557      ; **setup question = VT-x item**
012ABE  9A 08 8F 00 F0      lcall F000:8F08     ; read setup variable -> ZF
012AC3  58                  pop  ax
012AC4  74 0E               jz   0x12AD4        ; item disabled -> leave VMX off
012AC6  26 F6 06 BA 51 01   test byte [es:0x51BA],1
012ACC  74 06               jz   0x12AD4
012ACE  A8 02               test al,2
012AD0  75 02               jnz  0x12AD4
012AD2  0C 04               or   al,4           ; **enable VMXON outside SMX**
012AD4  0C 01               or   al,1           ; **always lock**
012AD6  0F 30               wrmsr               ; <-- IA32_FEATURE_CONTROL is written
012AD8  C3                  ret
```

**C. `0x12DDD`, `POST_CSEG`, `+0x209F` — the SMX variant (writes the MSR)**

```
012DD3  66 60               pushal
012DD5  26 F6 06 BA 51 01   test byte [es:0x51BA],1
012DDB  74 2C               jz   0x12E09
012DDD  66 B9 3A 00 00 00   mov  ecx,0x3A
012DE3  0F 32               rdmsr
012DE5  A8 01               test al,1
012DE7  75 20               jnz  0x12E09
012DE9  24 F9               and  al,0xF9        ; clear VMXON enable bits
012DEB  50                  push ax
012DEC  B8 57 15            mov  ax,0x1557      ; same setup question
012DEF  9A 08 8F 00 F0      lcall F000:8F08
012DF4  58                  pop  ax
012DF5  74 0E               jz   0x12E05
012DF7  26 F6 06 BA 51 02   test byte [es:0x51BA],2
012DFD  74 04               jz   0x12E03
012DFF  0C 02               or   al,2           ; VMXON inside SMX
012E01  EB 02               jmp  0x12E05
012E03  0C 04               or   al,4           ; VMXON outside SMX
012E05  0C 01               or   al,1           ; lock
012E07  0F 30               wrmsr
012E09  66 61               popal
012E0B  CB                  retf
```

**D. `0x35FCF`, `SETSVR_CSEG` (load `0x4E730`), `+0x556C` — the setup server cross-check**

```
035FCF  66 B9 3A 00 00 00   mov  ecx,0x3A
035FD5  0F 32               rdmsr
035FD7  A8 01               test al,1
035FD9  0F 84 D6 00         jz   0x360B3        ; not locked -> nothing to validate
035FDD  33 C9               xor  cx,cx
035FDF  A8 06               test al,6           ; VMX enable bits as programmed
035FE1  74 01               jz   0x35FE4
035FE3  41                  inc  cx
035FE4  33 C0               xor  ax,ax
035FE6  3B CF               cmp  cx,di          ; DI = current value of question 0x1557
035FE8  74 01               jz   0x35FEB
035FEA  40                  inc  ax             ; mismatch -> "reset required"
...
035FF6  B8 57 15            mov  ax,0x1557
035FF9  9A 59 34 00 40      lcall 4000:3459
035FFE  B4 03               mov  ah,3
```

**E. `CPUID.1:ECX[5]` — `0x65B7`, SLAB `POST_CSEG`**

```
0065A1  66 60               pushal
0065A3  66 B9 FE 00 00 00   mov  ecx,0xFE        ; IA32_MTRRCAP
0065A9  0F 32               rdmsr
0065AB  0F BA E0 0B         bt   ax,0xB
0065AF  72 10               jb   0x65C1
0065B1  66 33 C0            xor  eax,eax
0065B4  40                  inc  ax              ; CPUID leaf 1
0065B5  0F A2               cpuid
0065B7  0F BA E1 05         bt   cx,5           ; **CPUID.1:ECX[5] = VMX**
0065BB  72 04               jb   0x65C1
0065BD  0F BA E1 06         bt   cx,6           ; CPUID.1:ECX[6] = SMX
0065C1  66 61               popal
0065C3  CB                  retf
```

**F. The setup item itself.** `0x1557` is loaded in three places (B, C, D) and also appears as
data at `0x319D8`. The menu text is in the decoded **Multilanguage** part:

```
0x00723F  "Max CPUID Value Limit" ... "Disabled for WindowsXP"
          "Intel(R) Virtualization Tech"
          "When enabled, a VMM can utilize the additional HW Caps. provided by
           Intel(R) Virtualization Tech. Note: A full reset is requried to change
           the setting."        (sic: "requried")
```

So the option is real, it is question `0x1557`, and POST reads it before deciding the MSR —
the item is neither decorative nor absent.

**G. Where the value is stored — the question number *is* the address**

> **The `F000:8F08` callee is in `RUN_CSEG` (load `0xF0000`), which is decoded
> and is in the part map.** The call convention is therefore read out of the callee,
> not inferred.

AMIBIOS8 does **not** keep a question→offset table: the question number is itself the
address, decoded at run time. The chain is entirely inside the decoded `RUN_CSEG` (SLAB
file `0x0D3E`, so SLAB file = `0x0D3E + ip`):

```
F000:8F08  E8 F5 FF            call F000:8F00 ; CB            far entry used by POST
F000:8F00  55 33 ED            push bp / xor bp,bp           <- bp=0 selects the CMOS branch
           E8 60 00            call F000:8F60
F000:8F60  52 66 51 53         push dx / push ecx / push bx
           E8 ..               call F000:2398                ; read
           8B C3               mov ax,bx
F000:2398  E8 46 01            call F000:24E5                ; validate (ax != 0xFF, range)
           E8 74 01            call F000:251B                ; DECODE  <- this is the map
           E8 F3 01            call F000:259D                ; MASK
F000:251B  ...                 dx = T>>12 (or 0x10 if 0); bx = T & 0x0FFF
F000:259D  ...                 div 8 -> ax = (T&0xFFF)>>3, cl = (T&0xFFF)&7;
                               mask = ((1<<dx)-1) << cl      ; dx = field width in bits
F000:2398  66 8B 00            mov eax,dword [bx+si]         ; or, with bp=0, the CMOS path
F000:25E1  ... loop            reads 4 CMOS bytes at bx..bx+3 into eax (ror eax,8 per byte)
F000:25F8  ...                 writes those 4 CMOS bytes back (read-modify-write)
```

so, for any question number `T`:

```
byte  = (T & 0x0FFF) >> 3                 bit  = (T & 0x0FFF) & 7
width = (T >> 12) == 0 ? 16 : (T >> 12)   mask = ((1 << width) - 1) << bit
```

Two worked examples, one per width class:

| question | width | bit offset | byte | bit | mask | cross-check |
|---|---|---|---|---|---|---|
| `0x8300` | 8 | `0x300` | `0x60` | 0 | `0x00FF` | the code compares it byte-wise: `cmp al,bl` at `4000:347E` **[proved]** |
| **`0x1557`** | **1** | **`0x557`** | **`0xAA`** | **7** | **`0x0080`** | **a single bit; `and al,0xF9` / `or al,1` treat it as one** **[proved]** |

**Answer: the "Intel(R) Virtualization Tech" setting is bit 7 of logical CMOS byte
`0xAA`.** Because `0xAA >= 0x80`, the plain primitive at `F000:8EC4` (`out 0x70,al` /
`in al,0x71`) and `F000:8ED4` (`out 0x71,al`) is bypassed by the wrapper at `F000:A530`,
which subtracts `0x80` and uses **extended CMOS index `0x2A` via ports `0x72`/`0x73`**
(`F000:6C08` = `out 0x72,al` / `in al,0x73`; `F000:6C15` = `out 0x72,al` / `out 0x73,al`).
The write granule is a 4-byte read-modify-write of logical `0xAA`–`0xAD` with mask `0x80` on
the first byte, so a single-byte poke is only safe if the other three bytes are read back
and rewritten unchanged. **[proved]**

Neighbourhood, for orientation: questions `0x1550`–`0x1557` are bits 0–7 of byte `0xAA`,
`0x1558`–`0x155F` are byte `0xAB`, and `0x1553` (read at `4000:207B`) is byte `0xAA` bit 3.
The block is **battery-backed CMOS** — not flash, not a flash NVRAM block, not an SRAM
structure.

The value POST actually reads comes from a **1:1 RAM mirror** of that CMOS area at
`RUN_CSEG:0x1E74` (linear `0xF1E74`, SLAB file `0x2BB2`): the alternate reader at
`F000:256A` does `mov si,0x1E84` / `movzx ax, byte cs:[bx+si-0x10]`, i.e.
`cs:[0x1E74+bx]`, and deliberately returns 0 for `bx < 0x10` — the RTC clock registers
`0x00`–`0x0F` are not mirrored. That the mirror is index-for-index CMOS is **proved** by
`F000:2231`, which walks index `bx` upward with `di` starting at `0x1E84` and does
`mov al,es:[di-0x10]` then `lcall F000:A564` → `0xA54A` → `0x8ED4`, i.e. *writes shadow byte
`bx` to CMOS byte `bx`*; both counters advance together, so shadow index = CMOS index.
**[proved]**

**This also resolves the third bullet of §14.7** (`ES:[0x51BA]`): the byte lives at
`RUN_CSEG:0x51BA` (SLAB file `0x5EF8`), its template value in the image is `FF`, and POST
clears bits from it at `4000:0A4F`:

```
4000:0A4F  66 0F BA E1 12      bt   ecx,0x12          ; CPUID.1:ECX[18]
4000:0A54  72 06               jb   +6
4000:0A56  26 80 26 BA 51 FB   and  es:[0x51BA],0xFB  ; clear bit 2
4000:0A5C  F7 C1 20 00         test cx,0x0020         ; CPUID.1:ECX[5] = VMX
4000:0A60  75 06               jne  +6
4000:0A62  26 80 26 BA 51 FC   and  es:[0x51BA],0xFC  ; clear bits 0 and 1
4000:0A68  F7 C1 40 00         test cx,0x0040         ; CPUID.1:ECX[6] = SMX
4000:0A6C  75 06               jne  +6
4000:0A6E  26 80 26 BA 51 FD   and  es:[0x51BA],0xFD  ; clear bit 1
```

so **bit 0 = "CPU supports VMX"**, **bit 1 = "CPU supports VMX *and* SMX"**, bit 2 =
`ECX[18]`. That is why the gate at `0x12DD5`/`0x12DDB` tests bit 0 (no VMX ⇒ nothing to
program) and the SMX variant at `0x12DF7` tests bit 1 (VMX+SMX ⇒ `or al,2`, else
`or al,4`). **[proved as a clearing rule; the labels are inferred]**

### 14.6 What it means

1. **The BIOS locks `IA32_FEATURE_CONTROL` on every boot.** With the item enabled the MSR ends
   at `0x00000005` (locked + `VMXON outside SMX`; the SMX path at `0x12DDD` produces `0x3` or
   `0x5` instead), with the item disabled it ends at `0x00000001` (locked, VT-x off). A ring-0
   driver arriving later cannot change that.
2. **The runtime `wrmsr` recipe of §6.3 only works if the gate did not run** (MSR reads
   `0x0`/`0x4`), which on this board should not happen after POST.
3. **The usable route is the setup item.** Enable "Intel(R) Virtualization Tech" (question
   `0x1557`) — via AMIBCP if the menu hides it, or by patching the ROM. On the ROM the
   single-site patch is to change `24 F9` (`and al,0xF9`) at `0x12AB8`/`0x12DE9` into an
   `or al,4`-style enable, or to force the conditional `or al,4` at `0x12AD2`; both keep the
   lock and enable VT-x. §9.4's `or imm` table is the general form; here the interesting
   addresses are `0x12A9D`–`0x12AD8` and `0x12DDD`–`0x12E09` in the *decoded* SLAB, which
   map back into the packed ROM at `0x20854 + offset`. **The minimal byte patches, and why
   that ROM mapping cannot be poked in place, are in §15 (option 2).**
4. **Nothing in the warm-boot story changes** (§7): the gate runs on every reset regardless of
   `0040:0072`, which the ROM never reads.

### 14.7 What is still open

* ~~The `F000:8F08` callee.~~ **RESOLVED (§14.5.G).** The callee is in `RUN_CSEG`
  (load `0xF0000`), which is decoded; the question→address decode, the CMOS backend and
  the `0x1E74` mirror are all read out of code, not inferred. It does not live in the
  boot block's compressed body: `RUN_CSEG` *is* the `F0000` segment, and it
  is part 0x1B of the SLAB, not the boot-block blob.
* ~~Which bit of `ES:[0x51BA]` gates the two variants.~~ **RESOLVED (§14.5.G).** It is not a
  BDA/CMOS location at all: it is a `RUN_CSEG` byte at `0xF51BA` (SLAB `0x5EF8`), template
  `0xFF`, cleared per `CPUID.1:ECX[5]`/`[6]` at `4000:0A4F`. Bit 0 = VMX capable, bit 1 =
  VMX **and** SMX.
* ~~**The high-bank CMOS checksum.**~~ **RESOLVED.** The BIOS
  keeps only two sums and both are in `RUN_CSEG`:
  `0x2E/0x2F` is a plain 16-bit sum of logical `0x10`–`0x2D`, and `0x3E/0x3F` is a plain
  16-bit sum of logical `0x37`–`0xF5` minus a 76-entry exclusion table at `F000:1DD8`
  (effective range `0x37`–`0xF3`; `0xF4`/`0xF5` are themselves excluded). Both are
  stored big-endian (high byte at the even address) and are written by `F000:24AE`.
  The byte reader at `F000:A530` switches to ports `0x72`/`0x73` for logical `>= 0x80`,
  so the second sum really reads `0xAA` as extended index `0x2A`; `0xAA` is in the range
  and is **not** in the exclusion table. **`0xAA` is therefore covered by `0x3E/0x3F`**,
  and an edit to it must rewrite those two bytes. There is **no separate high-bank
  checksum**, and the `0xB5`/`0xB6` "candidates" are ordinary summed bytes, not checksum
  storage. The POST verifier is `F000:21C8` (far entry `F000:2214`), called from
  `4000:34C4`; a mismatch takes the defaults/rewrite path, which is why the bare
  "write bit 7" recipe of §15 was unsafe. Full derivation, the ten-version table and the
  safe procedure: [`CMOS_TOGGLE_DESIGN.md`](CMOS_TOGGLE_DESIGN.md) §2 and §4.
* **The mirror's upper bound.** The flush loop's count is `gs:[0x1F77]`, a runtime variable
  that is 0 in the static image, so the mirrored range's end cannot be read statically.
* The exact bit semantics the gate expects in `AL` at `0x12ACE` (`test al,2`) — `AL` comes
  from the `F000:646D` call and is 0 or 8 on this path, so the test is effectively dead code
  in this ROM (`F000:646D` is literally `cmp ax,ax; retf`, i.e. always "equal"). Not
  load-bearing.
* Whether a stock 1101 menu *shows* the item (AMIBCP answer) — §10.4.
* The boot-block codec (same item as §10.1).

---

## 15. Doing it on this board: ranked options, exact bytes, and the reflash warning

> ### REFLASH WARNING
> The SPI flash on this board is **soldered**, and there is **no dual-BIOS, no recovery
> jumper and no in-system recovery**. A bad flash does not POST and cannot be undone without
> an external SPI programmer (clip or desolder) and a **verified 1 MiB dump taken before the
> first write**. Do not write to the ROM unless you already hold such a dump and its SHA-256
> is `371F4F4917EB40B3D761F2CABB306F8F7C570934596967A6EB4C93AE8DE97403`. Option 1 below
> changes only battery-backed CMOS and is recoverable by clearing CMOS; options 2 and 3 are
> not.

**Option 1 — flip the setup bit in CMOS, with its checksum (lowest risk, reversible, no
flash write).** The target is bit 7 of logical CMOS `0xAA`, i.e. **extended-CMOS index
`0x2A` bit 7**. `0xAA` is inside the **`0x3E/0x3F`** sum (§14.7), so the write is **two
parts**: the data bit and the recomputed checksum. Writing the bit alone is detected by
the POST verifier (`F000:21C8`) and takes the defaults path.

> **Hard precondition (do not skip):** before writing, read the whole 256-byte logical
> CMOS, compute the *unmodified* checksums and compare them with the stored bytes:
> `0x2E/0x2F` = sum of `0x10`–`0x2D` and `0x3E/0x3F` = sum of `0x37`–`0xF5` minus the
> `F000:1DD8` exclusion list. If **both** match, the algorithm is proved on this machine
> and the write may proceed. If either fails, **refuse** — do not guess a range.
> Full procedure, refusal table and tool: [`CMOS_TOGGLE_DESIGN.md`](CMOS_TOGGLE_DESIGN.md) §4.

Minimal shape (the design document is the specification; this is only the byte-level
sketch):

```
; 1. read + verify both sums on the unmodified image (P0)
; 2. flip the bit
out 0x72, 0x2A      ; select ext-CMOS 0x2A
in  al, 0x73
or  al, 0x80        ; bit 7 = "Intel(R) Virtualization Tech"
out 0x72, 0x2A
out 0x73, al
; 3. rewrite 0x3E/0x3F with the new sum (big-endian), 0x2E/0x2F unchanged
;    sum2 = sum(0x37..0xF3 with the exclusion list) + ((new_AA - old_AA) & 0xFFFF)
; 4. read back 0xAA, 0x3E, 0x3F; re-verify P0; then full power cycle
```

Then do a **full power cycle** — the setup help text itself says *"A full reset is requried
to change the setting"* (sic), which is what a value latched into a locked MSR implies.
Verify with `rdmsr(0x3A)`: expect `0x5` on a non-SMX CPU (or `0x3` on an SMX CPU) instead
of `0x1`. **[proved that this is the bit the gate reads and that `0x3E/0x3F` covers it;
proved that the BIOS verifies both sums at POST; the hardware write itself is the one
remaining observation]** *Risk:* low but not zero — a wrong or missing checksum update
makes the BIOS reload defaults and discard the user's other settings, so the P0 check is
mandatory. Reversible from the dump, or by clearing CMOS, either way.

**Option 2 — patch the ROM (high risk; needs a programmer and a full-image rebuild).**
The edits are one instruction each, at the two token tests. Offsets are given in the
**decoded** SLAB (`amibody_1b.rom`) and, for reference, mapped back to the flash image with
`ROM = 0x20854 + SLAB`:

| site | SLAB offset | ROM mapping | original | patched | effect |
|---|---|---|---|---|---|
| A, token test | `0x12AC4` | `0x33318` | `74 0E` (`jz 0x12AD4`) | `90 90` | always take the enabled path |
| B, token test | `0x12DF5` | `0x33649` | `74 0E` (`jz 0x12E05`) | `90 90` | always take the enabled path |
| B, SMX choice (optional) | `0x12DFD` | `0x33651` | `74 04` (`jz 0x12E03`) | `EB 04` | force `or al,4` → VMX **outside** SMX even on an SMX-capable CPU |

With A and B patched the MSR ends at `0x5` (non-SMX CPU) or `0x3` (SMX CPU); adding the
optional B edit forces `0x5` in both cases — which is what a normal VMM needs.

> **The ROM mapping is for verification only, not for poking.** The bytes at
> `0x20854+offset` in the flash image are the **LH5-compressed** SLAB payload; the code above
> exists only after POST decompresses it. A real patch means rebuilding AMI95 part `0x1B`
> with the corrected payload — re-compress it with LH5 (or store it with `IsComprs = 0` if it
> fits) and recompute `CSize`/`ExpSize`/`RealCS` — then flashing the whole 1 MiB image.
> Editing the compressed bytes in place cannot work. **[proved that these are the right
> sites; the repack is engineering, not analysis]**

**Option 3 — unhide the item with AMIBCP and flash the result.** Same reflash risk as
option 2, plus you must still find and flip the item's default, and AMIBCP needs the Setup
module. No advantage over option 2 here.

**Ranking: option 1 ≪ option 2 < option 3.** Option 1 is the only one reversible without
hardware, and the only one that touches no flash.

---

## 16. Tool caution — a false-positive AMI95 part in `bios_extract` (for whoever runs it next)

`amipci_1969_1083.rom` is **not a part**. It is the product of a false-positive part header,
and it demonstrates a defect worth fixing in the fork (the tool is not vendored in this
repository, so the fix belongs there, not here):

```
bios_extract_run.log:
  0xB931C ( 26912 bytes) -> amipci_1969_1083.rom (51753006 bytes)   <-- bogus
  0xB9330 ( 26910 bytes) -> amipci_1969_1063.rom (  47104 bytes)    <-- the real part
  Error: make_table(): Bad table (case b)
```

Measured headers (`u16 PreLo, u16 PreHi, u16 CSize, u8 PartID, u8 IsComprs, u32 RealCS,
u32 ROMSize, u32 ExpSize`):

| header at | payload at | CSize | PartID | ExpSize | verdict |
|---|---|---|---|---|---|
| `0xB9308` | `0xB931C` | 26 912 | `0x20` | **51 753 006** | **false positive** — sits 20 bytes (`0x14`, the compressed-part header size) before the real header; its `ExpSize` is compressed bytes reinterpreted as a length |
| `0xB931C` | `0xB9330` | 26 910 | `0x20` | 47 104 | real: `55 AA`, size byte `0x5C × 512 = 47 104`, `PCIR` at `+0x18` |

Consequences, from `src/ami.c`:

* **`BufferSize = le32toh(part->ExpSize)` is trusted with no bound** (`ami.c:256`), and
  `Buffer = MMapOutputFile(filename, BufferSize)` (`ami.c:289`) creates a file of that size.
  A 26 912-byte part produced a **51 753 006-byte file — 1 923×** — versus 1.75× for its true
  twin, and the output begins with zeros and has no `55 AA`.
* **The uncompressed branch is an unbounded `memcpy` from the 1 MiB mapping**
  (`ami.c:297`: `memcpy(Buffer, BIOSImage + off + 0x0C, BufferSize)`). A false-positive
  header claiming *uncompressed* with a large `BufferSize` reads past the mapping — a
  **SIGSEGV on Linux**, where the image is `mmap`ed read-only at exactly its size. This case
  escaped that only because it claimed to be compressed and went through `LH5Decode`, which
  then wrote ~49 MiB of uninitialised data that looks like a decoded module.

**Rule for the next runner:** blacklist `amipci_1969_1083.rom`; reject any extracted file
whose expanded size exceeds a few times its `CSize`; validate every PCI part with the
`55 AA` / size-byte / `PCIR` triple before parsing it; and do not run this tool on Linux
without bounding `ExpSize` or guarding the `mmap`.

---

## 17. All ten BIOS versions: one token, one CMOS bit

This section is the ten-version follow-up to §14.  It asks the same question of every
public ASUS P5G41T-M LX BIOS image from 0304 to 1001, using the method and tooling of
§14, and it adds the machine-readable table the future "detect and flip" feature needs.
Nothing above is rewritten: §14.5.G remains the worked 1101 example, and §17 extends it.

### 17.1 Inputs, decode and method

The ten ASUS packages were extracted, read-only, under
`tmp\bios\versions\<version>\`:

| version | package |
|---|---|
| 0304 | `P5G41T-M-LX-0304.zip` |
| 0305 | `P5G41T-M-LX-0305.zip` |
| 0403 | `P5G41T-M-LX-0403.zip` |
| 0503 | `P5G41T-M-LX-0503.zip` |
| 0602 | `P5G41T-M-LX-0602.zip` |
| 0604 | `P5G41T-M-LX-ASUS-0604.zip` |
| 0802 | `P5G41T-M-LX-ASUS-0802.zip` |
| 0803 | `P5G41T-M-LX-ASUS-0803.zip` |
| 0902 | `P5G41T-M-LX-ASUS-0902.zip` |
| 1001 | `P5G41T-M-LX-ASUS-1001.zip` |

Every image is exactly **1,048,576 bytes**.  Each SHA-256 was taken before the
analysis and re-taken after it; all twenty values are identical, and the JSON stores
both (`rom.sha256`, `rom.sha256_after`).  No ROM was modified.

**All ten decode with the same pipeline.**  Each image has the `AMIBIOSC` ABC header at
`0x0CFFEA` (`version "0800"`) and the backwards AMI95 part chain of §14.3.  There is no
"older core, not AMI95" case in this set:

* **0304–0604**: 21 part-chain entries; 14 LH5 parts and 7 stored parts; **21/21 valid**.
  The SLAB payload moves with the build (`0x18040` for 0304/0305/0403/0503, `0x19040` for
  0602, `0x1C040` for 0604; `0x1F840`/`0x21840`/`0x20840` for 0802/0803 and 0902/1001)
  but the container and codec are the same.
* **0802–1001**: 22 chain entries — the same 21 valid parts plus the **known false entry
  at `0xB9308`** first documented in §14.3/§16.  It claims `ExpSize = 51,753,006` and its
  LH5 stream fails the Kraft-sum check (`0x8C00 != 0x10000`).  It is skipped, exactly as
  `decode_parts.py` and the bounded `bios_extract` fork do; the 21 real parts decode.

Thus **no version failed to decode**.  The only difference worth naming is the 0802+
false chain entry, which is a container artefact, not a decoder failure.  The other
differences are ordinary code-layout shifts: the POST gate and the `RUN_CSEG` decoder
move by a few dozen bytes between build generations (§17.3).

The derivation is automated in `tools/bios/derive_vtx_bit.py`; the table below is its
output on these ten ROMs.  The script finds the `mov ecx,0x3A` sites in the decoded
SLAB, extracts the `mov ax,<token>` each writer loads, decodes the token with the
`RUN_CSEG` arithmetic, and checks the language string, the second token and the LOCK
path.  It has no per-version token or offset table.

### 17.2 The per-version table

Every ROM is exactly **1,048,576 bytes** (1 MiB); the SHA-256 below is the exact image
whose size is also stored as `rom.size` in the JSON.

| BIOS | ROM SHA-256 | Decoded | Token | CMOS bank / index / bit / mask | "Intel(R) Virtualization Tech" | Writer sites (decoded SLAB -> `wrmsr`) | LOCK on disabled path |
|---|---|---|---|---|---|---|---|
| 0304 | `C89914C3317DBA9F8859BE8F03B34B1C118673B9324222DC0F8CE96D111CD212` | yes, 21/21 | `0x1557` | extended / `0x2A` / 7 / `0x0080` | present @ `0x722C` | `0x12A7D -> 0x12AB6` (primary)<br>`0x12DBD -> 0x12DE7` (SMX) | yes, `0x1` |
| 0305 | `913EF4EB56648572595B65E4D2FD52C0F15D510F0E6BD47C502F2F837DBE988E` | yes, 21/21 | `0x1557` | extended / `0x2A` / 7 / `0x0080` | present @ `0x722C` | `0x12A7D -> 0x12AB6` (primary)<br>`0x12DBD -> 0x12DE7` (SMX) | yes, `0x1` |
| 0403 | `FD9F6E14C3876190CE81FDB9A0606ED6CDBBC9813C0BB849F19CA47179E54DAA` | yes, 21/21 | `0x1557` | extended / `0x2A` / 7 / `0x0080` | present @ `0x722C` | `0x12A7D -> 0x12AB6` (primary)<br>`0x12DBD -> 0x12DE7` (SMX) | yes, `0x1` |
| 0503 | `64B1B3CF634640E274E833B69BD068A1B2028FD9D094064E0350E2D4215F9EF2` | yes, 21/21 | `0x1557` | extended / `0x2A` / 7 / `0x0080` | present @ `0x7234` | `0x12A8D -> 0x12AC6` (primary)<br>`0x12DCD -> 0x12DF7` (SMX) | yes, `0x1` |
| 0602 | `58FA2857A47352A551DD518814E5DE5D9AF5668CB92CD40D6390674058ED0D6E` | yes, 21/21 | `0x1557` | extended / `0x2A` / 7 / `0x0080` | present @ `0x7236` | `0x12A8D -> 0x12AC6` (primary)<br>`0x12DCD -> 0x12DF7` (SMX) | yes, `0x1` |
| 0604 | `2337676A08337864E21A965987C30EC990FC79A910F5CC031DBA126F5E9245BC` | yes, 21/21 | `0x1557` | extended / `0x2A` / 7 / `0x0080` | present @ `0x7236` | `0x12A9D -> 0x12AD6` (primary)<br>`0x12DDD -> 0x12E07` (SMX) | yes, `0x1` |
| 0802 | `5638E50766ACE26D6CA21286AE98CEA02DB037EC7570C3A3A93A7763196D1932` | yes, 21 valid + 1 false entry | `0x1557` | extended / `0x2A` / 7 / `0x0080` | present @ `0x7236` | `0x12A9D -> 0x12AD6` (primary)<br>`0x12DDD -> 0x12E07` (SMX) | yes, `0x1` |
| 0803 | `6F4F44B4AB15043E5EF996CCFA5486D17B08193FCEC0F5E187986A1C0F753EEC` | yes, 21 valid + 1 false entry | `0x1557` | extended / `0x2A` / 7 / `0x0080` | present @ `0x7236` | `0x12A9D -> 0x12AD6` (primary)<br>`0x12DDD -> 0x12E07` (SMX) | yes, `0x1` |
| 0902 | `A31A9A0702163669C1EB7F4683EBCE54C67BD5AA62C5B758CBE183F3A168FBAB` | yes, 21 valid + 1 false entry | `0x1557` | extended / `0x2A` / 7 / `0x0080` | present @ `0x7236` | `0x12A9D -> 0x12AD6` (primary)<br>`0x12DDD -> 0x12E07` (SMX) | yes, `0x1` |
| 1001 | `18CCF312CA4E4A5CE7645A53E5F882331B7F10E3D262E8019E302EBCFDC3BB26` | yes, 21 valid + 1 false entry | `0x1557` | extended / `0x2A` / 7 / `0x0080` | present @ `0x7236` | `0x12A9D -> 0x12AD6` (primary)<br>`0x12DDD -> 0x12E07` (SMX) | yes, `0x1` |

Columns are decoded-SLAB offsets.  The corresponding real-mode addresses are
`4000:1D4F` / `4000:208F` for 0304–0403 and `4000:1D5F` / `4000:209F` for 0503–1001.
The JSON also stores `segment_offset` and `rom_mapping_reference` (the byte in the
compressed flash image, for verification only; it is not patchable code).

**The token is the same in all ten versions: `0x1557`.**  It is `0x1557` in *both*
writers (20 writer sites total), and it is also the setup question re-read by the
setup-server cross-check.  Decoding it:

```
byte  = (0x1557 & 0xFFF) >> 3 = 0x557 >> 3 = 0xAA
bit   = (0x1557 & 0xFFF) & 7  = 0x557 & 7  = 7
width =  0x1557 >> 12         = 1
mask  = ((1 << 1) - 1) << 7   = 0x80
```

Because `0xAA >= 0x80`, the storage is **extended CMOS index `0x2A`** (logical byte
`0xAA` minus `0x80`), bit 7, mask `0x80`, through ports `0x72`/`0x73`.  This is the same
field §14.5.G derived for 1101; the ten-version run reproduces it for every release.

### 17.3 What is identical and what shifts

* **Identical across all ten:** the setup token `0x1557`; the decoded field
  (extended CMOS `0x2A`, bit 7, width 1, mask `0x80`); the two-writer shape (primary
  POST gate + SMX variant); the unconditional `LOCK` (`or al,1` immediately before
  `wrmsr`); and the exact language title and help text.
* **Code layout shifts, the bit does not.**  The writers occupy three address families:
  `0x12A7D/0x12AB6` and `0x12DBD/0x12DE7` (0304, 0305, 0403); `0x12A8D/0x12AC6` and
  `0x12DCD/0x12DF7` (0503, 0602); `0x12A9D/0x12AD6` and `0x12DDD/0x12E07`
  (0604, 0802, 0803, 0902, 1001).  The `RUN_CSEG` decoder shifts too (§17.4), but its
  arithmetic is unchanged.
* **Read-only 0x3A sites, per family:** SENTER read at `0x12490` (0304–0403),
  `0x124A0` (0503, 0602) or `0x124B0` (0604–1001); setup-server cross-check at
  `0x35B0F` (0304–0403), `0x35F0F`/`0x35F2F` (0503/0602), `0x35F9F` (0604) or
  `0x35FCF` (0802–1001).
* **1101, already analysed in §14, matches this table:** the script run on
  `P5G41T-M-LX-ASUS-1101.ROM` returns the same token, the same
  `0x12A9D/0x12AD6` + `0x12DDD/0x12E07` writers, and the same extended-CMOS field.
  The ten rows above are the new evidence; 1101 is a consistency check, not an
  eleventh row.

**The caution in the assignment is not triggered: no two versions disagree on the token
or the bank.**  A single hard-coded `0x2A`/bit-7 flip would serve all ten images *if* the
board and version are matched reliably.  The table is still keyed by board + BIOS
version because the guard has to reject a different board, and because a future BIOS
revision can move the token even when the code shape looks familiar.  The script fails
the run if the tokens or CMOS fields disagree.

### 17.4 Cross-check evidence: the second token in every ROM

The token formula is not accepted on a single example.  Every image also reads setup
question **`0x8300`** through the same setup primitive, and immediately after the read
executes `cmp al,bl` — a byte-wide comparison, not a bit test.  Decoding `0x8300`
gives `byte 0x60`, `bit 0`, `width 8`, `mask 0x00FF`: a different width class from
`0x1557`, and exactly the class the code treats byte-wise.

The decoder itself is in `RUN_CSEG` in every image.  For 0304 it is:

```
F000:2885  81 E3 FF 0F   and  bx,0x0FFF      ; T & 0xFFF
F000:288A  C1 EB 03      shr  bx,3           ; byte
F000:28A8  C1 EA 0C      shr  dx,0x0C        ; width = T >> 12
F000:28AB  0B D2         or   dx,dx
F000:28AD  75 03         jne  +3
F000:28AF  BA 10 00      mov  dx,0x10        ; width 0 means 16
F000:28FC  BB 08 00      mov  bx,8
F000:28FF  F7 F3         div  bx             ; byte and bit; mask follows
```

The same `and`/`shr`/`div` pattern occurs in every ROM, at the offsets below.  The
field-width branch (`dx=0 -> 0x10`) is the one that matters for a non-1-bit token;
`0x8300` with width 8 and a byte compare is the independent confirmation.

| BIOS | `and bx,0FFFh` | `shr bx,3` | `shr dx,0Ch` | `mov bx,8; div bx` | `0x8300` site | `cmp al,bl` | `0x8300` decode | language help @ | bank wrapper | ext ports |
|---|---|---|---|---|---|---|---|---|---|---|
| 0304 | `F000:2885` | `F000:288A` | `F000:28A8` | `F000:28FC` | `0x140C4` | `0x140CC` | byte `0x60`, bit 0, w8, mask `0x00FF` | `0x7249` | `F000:A514`, `F000:A531` | `F000:6F58`, `F000:6F65` |
| 0305 | `F000:2885` | `F000:288A` | `F000:28A8` | `F000:28FC` | `0x140C4` | `0x140CC` | byte `0x60`, bit 0, w8, mask `0x00FF` | `0x7249` | `F000:A514`, `F000:A531` | `F000:6F58`, `F000:6F65` |
| 0403 | `F000:2875` | `F000:287A` | `F000:2898` | `F000:28EC` | `0x140C4` | `0x140CC` | byte `0x60`, bit 0, w8, mask `0x00FF` | `0x7249` | `F000:A514`, `F000:A531` | `F000:6F48`, `F000:6F55` |
| 0503 | `F000:2645` | `F000:264A` | `F000:2668` | `F000:26BC` | `0x141A4` | `0x141AC` | byte `0x60`, bit 0, w8, mask `0x00FF` | `0x7251` | `F000:A514`, `F000:A531` | `F000:6D18`, `F000:6D25` |
| 0602 | `F000:2645` | `F000:264A` | `F000:2668` | `F000:26BC` | `0x141A4` | `0x141AC` | byte `0x60`, bit 0, w8, mask `0x00FF` | `0x7253` | `F000:A514`, `F000:A531` | `F000:6D18`, `F000:6D25` |
| 0604 | `F000:2515` | `F000:251A` | `F000:2538` | `F000:258C` | `0x141B4` | `0x141BC` | byte `0x60`, bit 0, w8, mask `0x00FF` | `0x7253` | `F000:A514`, `F000:A531` | `F000:6BE8`, `F000:6BF5` |
| 0802 | `F000:2505` | `F000:250A` | `F000:2528` | `F000:257C` | `0x141B4` | `0x141BC` | byte `0x60`, bit 0, w8, mask `0x00FF` | `0x7253` | `F000:A504`, `F000:A521` | `F000:6BD8`, `F000:6BE5` |
| 0803 | `F000:2505` | `F000:250A` | `F000:2528` | `F000:257C` | `0x141B4` | `0x141BC` | byte `0x60`, bit 0, w8, mask `0x00FF` | `0x7253` | `F000:A504`, `F000:A521` | `F000:6BD8`, `F000:6BE5` |
| 0902 | `F000:2505` | `F000:250A` | `F000:2528` | `F000:257C` | `0x141B4` | `0x141BC` | byte `0x60`, bit 0, w8, mask `0x00FF` | `0x7253` | `F000:A504`, `F000:A521` | `F000:6BD8`, `F000:6BE5` |
| 1001 | `F000:2505` | `F000:250A` | `F000:2528` | `F000:257C` | `0x141B4` | `0x141BC` | byte `0x60`, bit 0, w8, mask `0x00FF` | `0x7253` | `F000:A504`, `F000:A521` | `F000:6BD8`, `F000:6BE5` |

**Bank evidence.**  For 0304 the read wrapper is:

```
F000:A512  8A C3         mov  al,bl
F000:A514  3C 80         cmp  al,0x80
F000:A516  73 05         jae  0xA51D
F000:A518  E8 29 EC      call 0x9144        ; out 0x70 / in 0x71 (standard)
F000:A51B  EB 07         jmp  0xA524
F000:A51D  2C 80         sub  al,0x80       ; 0xAA -> 0x2A
F000:A521  E8 34 CA      call 0x6F58        ; out 0x72 / in 0x73 (extended)
```

`F000:6F58` is literally `out 0x72,al` / `in al,0x73`; the write twin at `F000:6F65`
is `out 0x72,al` / `out 0x73,al`.  The wrapper and primitive offsets for all versions
are in the table; every image has the same `cmp al,0x80` / `sub al,0x80` pair.  So
`0xAA` genuinely becomes extended index `0x2A`, not standard index `0xAA`.

**LOCK evidence.**  In every writer, the instruction immediately before `wrmsr` is
`or al,1`; the item-disabled `jz` branches land on that instruction, and `and al,0xF9`
clears the two VMXON bits earlier.  The `wrmsr` is therefore reached with bit 0 set on
both the enabled and disabled paths, and the disabled value is `0x00000001`.  There is
one early-out at the top (`test al,1; jnz`): if POST already sees `LOCK`, it does not
write at all.  That is not a different lock policy; it is the "someone else locked it
first" path.  The complete per-writer evidence is in the JSON
(`vtx.writers[].lock`).  No version differs.

**The setup item is the MSR control, by the ROM's own code.**  The read-only
`SETSVR_CSEG` site reads MSR `0x3A`, counts how many of bits 1/2 are set, compares that
count to the current value of question `0x1557`, and reports "reset required" on a
mismatch.  That is the ROM tying the question to this MSR, independent of the menu
string.  The exact title and help text are present in every image:

```
"Intel(R) Virtualization Tech"
"When enabled, a VMM can utilize the additional HW Caps. provided by
 Intel(R) Virtualization Tech. Note: A full reset is requried to change
 the setting."                                    (sic: "requried")
```

Offsets: title at `0x722C` (0304–0403), `0x7234` (0503), `0x7236` (0602–1001); help
text starts at the offsets in the table.  The string is ASCII in the decoded
Multilanguage part; there is no UTF-16 duplicate.

### 17.5 What this proves, and what it does not

**Proved by decode, for all ten images:**

1. Each image is an AMIBIOS8/AMI95 part chain and decodes; 21 valid parts per image
   (14 LH5 + 7 stored).  The 0802+ false entry at `0xB9308` is skipped, not decoded.
2. The MSR-0x3A gate exists in every image with **two writers** (primary and SMX
   variant) plus the SENTER read and the setup-server cross-check.
3. Both writers load **token `0x1557`**; the token decodes to **extended CMOS index
   `0x2A`, bit 7, width 1, mask `0x80`**; the `RUN_CSEG` decoder implements
   `(T&0xFFF)>>3`, `(T&0xFFF)&7`, `T>>12` and the `0`-means-16 rule.
4. `0x1557` is a different width class from `0x8300`; the same ROM consumes `0x8300`
   byte-wise (`cmp al,bl`), so the width rule is checked on two tokens per image.
5. Every writer puts `or al,1` immediately before `wrmsr` and every disabled branch
   reaches it: a disabled item yields **`0x00000001`**, not an unlocked MSR.
6. The exact title and help text are present in the decoded Multilanguage part of
   every image.
7. The token and the CMOS field are **identical in all ten versions**; no version
   disagrees on token or bank.

**Inferred, or not proved here:**

* **The title is the question's title.**  The 1101 analysis (§14.5.G) established the
  question-`0x1557` ↔ "Intel(R) Virtualization Tech" link from the setup code.  For
  the other nine the ROM proves the gate reads `0x1557` and the setup server compares
  the MSR to `0x1557`, and the exact title/help string is present, but a per-version
  setup-record-to-string table was not recovered.  The association is strong
  inference, not a separate proof per version.
* **What this particular machine's CMOS contains.**  The analysis proves what the ROM
  would read and write.  One `rdmsr(0x3A)` (and, before that, a read of extended CMOS
  `0x2A`) on the real board settles the current state.
* **A CMOS edit survives POST when the checksum is recomputed.** §14.7's open item is
  answered for all ten images: `0xAA` is inside the `0x3E/0x3F` sum (the
  exclusion table is identical in all ten and never lists `0xAA`). A bare flip is
  therefore detected and takes the defaults path; a flip that also updates `0x3E/0x3F`
  with the recomputed sum is accepted by the same algorithm the BIOS itself uses. The
  algorithm is proved from the ROM, not inferred; the remaining unknown is one hardware
  observation (`rdmsr(0x3A)` before/after), and the verify-before-write gate in
  [`CMOS_TOGGLE_DESIGN.md`](CMOS_TOGGLE_DESIGN.md) §4 makes that observation safe.
* **The `0x00000001` disabled value under arbitrary prior state.**  The writer masks
  bits 1/2, may set bit 3, and sets bit 0; it does not clear bits 4–31.  The
  value `0x1` is what a reset-value MSR (`0x0`) becomes.  If another agent left other
  bits set, the result differs.
* **The 0802+ false entry is not a part.**  That is proved by its LH5 failure and its
  `ExpSize`, but the exact provenance of the stray 20 bytes is still a tool artefact
  (§16), not a BIOS feature.

### 17.6 Artefacts

* `tools/bios/derive_vtx_bit.py` — reproduces this whole table from a ROM directory:
  `python tools/bios/derive_vtx_bit.py <dir> --json hw/bios/known-boards.json`.
  It verifies SHA-256 before/after, refuses to call a run consistent if tokens or CMOS
  fields disagree, and has no per-version table.
* `hw/bios/known-boards.json` — the machine-readable table, schema
  `sse42hv.bios.known-boards/1`, keyed by board + BIOS version.  The companion
  `hw/bios/README.md` documents the schema, the offset spaces and the limitations.
* This section — the human-readable table and the evidence.  The ROMs and decoded
  modules are **not** committed; only hashes, offsets and the derived table are.

## History notes

### Provenance moved out of the body

The dated facts, revision notes and retracted models below are the record behind
the current-state body; they were moved here by the strict current-state sweep.

* **First-pass entropy work (moved from §4 / §4 intro).**  The first-pass entropy
  measurements were kept for the record; the negative `zlib`/`lzma`/`bz2` results
  at `0x000C0`, `0x20000`, `0xB8000` and `0xF7000` (wbits 15/−15/31/47;
  ALONE/XZ/RAW-LZMA1) are what sent the first pass looking for a proprietary
  codec.  The old "why this matters" argument ("the compressed container can
  only hold late code") was retracted: the gate is in the compressed SLAB part,
  and decoding it refutes the first-pass negative (§5.5, §14.5).
* **Re-run date (moved from §5.5).**  The third, independent implementation of
  all three methods over the whole 1 MiB was a re-run dated 2026-12-08 (§13.6).
* **§5.6 was originally headed "Correction (2026-12-08, later pass): the gate is
  in the compressed SLAB".**  Its old wording: "§5.5 was scoped correctly — it
  only ever claimed the *uncompressed* code — but the inference drawn from it
  ('therefore the BIOS never programs 0x3A') was **wrong**"; "And the
  corroborating negative of §5.5 is refuted as well".  The container was
  decoded and the SLAB (POST) part contains the four `mov ecx,0x3A` sites.
* **First-pass predictions (moved from §6.1–§6.3).**  The first pass predicted
  `0x0` for this board; the current prediction is `0x1`/`0x5`.  §6.1's old
  sentence said the disabled path is "the opposite of what §6.1 said in the
  first pass"; §6.2 said "unlike the first-pass claim".
* **§7.3 was originally headed "The warm-boot question, answered under the real
  gate (rewritten 2026-12-08)".**  Its old opening: "The general architectural
  argument below is unchanged and remains correct. On top of it, the
  ROM-specific reason is now stronger, because the real gate is known (§14.5)."
* **Retracted from the first pass (moved from §8).**  "MSR `0x3A` is absent from
  the compressed container" (§14.5 shows two writes), "the ROM never tests
  `CPUID.1:ECX[5]`" (§14.5), "there is no gate on this board" (§6.1), "the
  container is a 4 KiB block codec / the codec is AMI-proprietary" (§14.1), and
  "the ROM resets with `IA32_FEATURE_CONTROL = 0`" — POST leaves `0x1` or `0x5`.
* **§10 (moved from item 1).**  "The consequence the first pass feared is the
  one that happened: the gate *was* in there (§14.5)"; and the boot block's
  compressed body has "no immediate reference to it exists (§4, first pass)".
* **Scripts location (moved from §11).**  They were moved to `tools/bios/` from
  `tmp/bios/` on 2026-12-08.
* **§13 heading and opening.**  Originally "The MMTool 3.26 attempt (2026-12-08)
  — a dead end, bypassed by §14" and "so the container is still unopened";
  §14 later decoded it.  §13.5's note was originally "*(Superseded 2026-12-08:
  §14 obtains ...)*".
* **§13.7 was originally "New observation: the container is segmented, not one
  monolithic stream" and carried a "Retracted 2026-12-08 (§14)" blockquote.**
  The retracted model and its observations, kept for the record: "The '4 KiB
  record' grid is the *microcode update* grid ... the modules are not 4 KiB
  records at all: they are AMIBIOS8 parts with an LH5 payload, chained from
  `0x0CFFEA` (§14)."  While re-examining the container for the MMTool attempt
  (`logs/83`, `84`, `85`): the container holds one 1 024-byte run of `0x00` at
  `0x0C430`, repeating at `0x0D430`, `0x0F430`, `0x10430`, `0x12430`, `0x14430`;
  ~57–58-byte zero runs at `0x002087`, `0x003087`, `0x004087` … `0x008087` and
  `0x015886`, `0x016886`, `0x017886`, each ending exactly on a `0x1000`
  boundary + `0xC0`; and repeated 12-byte block prefixes (`0x30C0`=`0x40C0`,
  `0x50C0`=`0x60C0`, `0x70C0`=`0x80C0`, `0x160C0`=`0x170C0`).  From those the
  blocked/segmented-codec model was inferred ("the container is a sequence of
  fixed-size records, each independently compressed and zero-padded"; "the unit
  of compression is ~4 KiB") — the observations are accurate, the model built
  on them is not.  The earlier `zlib`/`lzma`/`bz2` probes at `0x000C0` failed
  because they were looking for a stream header where the format has block
  padding.
* **§13.8 and §14 heading dates.**  The verdict row read "RESOLVED 2026-12-08
  (§14.5)"; §14 was headed "(2026-12-08, later pass)".
* **§14.5.G heading.**  Originally "Where the value is stored — the question
  number *is* the address (2026-12-08, later still)", and "was already in the
  part map".
* **§17 heading and §17.5.**  §17 was headed "(2026-12-08)"; the CMOS-edit item
  read "~~That a CMOS edit survives POST.~~ RESOLVED (2026-12-08, later pass)".

## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-08 | 2d387f4 | docs(bios): resolve the CMOS checksums that cover the VT-x toggle |
| 2026-12-08 | 6c76388 | docs(bios): correct two details in the ten-version section |
| 2026-12-08 | ced7ba3 | feat(bios): derive the VT-x CMOS bit for all ten P5G41T-M LX BIOS versions |
| 2026-12-08 | b353cf6 | docs(bios): locate setup question 0x1557 in CMOS, and settle the warm-boot question |
| 2026-12-08 | 2dc6a6e | docs(bios): two accuracy fixes in the new container section (byte count, MSR value on the SMX path) |
| 2026-12-08 | c102ce3 | docs(bios): decode the container - Intel microcode + LH5 parts, and the real 0x3A gate |
| 2026-12-08 | fec0fca | docs(bios): land the MSR-0x3A trace and the scripts that produced it |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
