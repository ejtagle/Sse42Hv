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
| Does this BIOS program MSR 0x3Ah at all? | **No.** Zero writes in every executable (uncompressed) region of the ROM — 572-function disassembly of the CPU module, plus the PE32 modules and the whole boot block. **[proved]** |
| So what gates VT-x here? | **Nothing in the BIOS.** `IA32_FEATURE_CONTROL` is left at its hardware reset value, i.e. **unlocked**, so ring-0 software can set bit 2 (`VMXON outside SMX`) at any time. The real limiter on LGA775 is the **CPU SKU** (`CPUID.1:ECX[5]`), and this ROM *never tests that bit* either. **[proved for the ROM; the CPU-SKU statement is a platform fact]** |
| Does `0040:0072 = 0x1234` skip the MSR programming? | **No — and it cannot.** The ROM contains **no reference to `0040:0072` in any of 9 instruction encodings**, no `mov ax,0x1234`, and **no read of CMOS `0x0F`**. Independently: MSRs are cleared by the reset that *causes* a warm boot, so no warm-boot path can "keep" MSR 0x3A programmed. **[proved]** |
| Is there a ROM patch point for VT-x? | **Not needed on this board** (nothing to patch — see §6). For boards that *do* lock 0x3A there is a well-defined single-site patch; recipe in §9.4. |
| Decompressor cracked? | **No.** See §4 — I identified *where* it must live and what the container looks like, but did not recover the codec. This is the main open item. A follow-up attempt with **MMTool 3.26** (§13) also failed: the tool cannot run on this machine, so the container is still unopened. |
| Did MMTool 3.26 extract the modules? | **No — it never opened the ROM.** Its CLI is real (`/e`, `/ec`, `/i`, `/r`, `/d`; §13.2) but it dies with `STATUS_ACCESS_VIOLATION` at `MMTOOL326+0x112B5` before issuing a single file-open (§13.3). Verdict on the container is unchanged: **still open**. |

**Practical consequence for the "hidden option" problem:** on this board you do not need
to unhide any setup option. A ring-0 driver can do

```c
u64 fc = rdmsr(0x3A);
if (!(fc & 1)) {                 /* not locked by the BIOS */
    if (!(fc & 4)) wrmsr(0x3A, fc | 0x5);   /* enable VMXON outside SMX + lock */
}
```

and VT-x becomes usable for that boot, with **no reflash and no risk**. See §6.3 for the
full decision table and §9.5 for why this is the only safe option on this board.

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

## 4. The decompressor — honest status: **not recovered**

This is the one part of the assignment I did not complete. What I established:

* There are **four** high-entropy regions (§2). Entropy measured precisely over the actual
  extents: `0x000C0–0x20000` **7.8180**, `0x20000–0x7F000` **7.9950**,
  `0xB8000–0xC000` **7.9483**, `0xF7000–0xFC000` **7.9910**. **[proved]**
* **No standard codec matches.** I tried `zlib` (wbits 15/−15/31/47),
  `lzma` (ALONE / XZ / RAW-LZMA1) and `bz2` at `0x000C0`, `0x20000`, `0xB8000` and
  `0xF7000`. None produced >512 output bytes. There is therefore **no LZMA/zlib/gzip/bzip2
  stream at those offsets** — the codec is AMI-proprietary. **[proved: those codecs are
  absent; [inferred]: it is a proprietary AMI LZ variant]**
* The two entropy levels (`7.818` vs `7.995`) suggest **two different sub-streams or two
  codecs** inside `0x000C0–0x7E751`, not one uniform stream. **[inferred]**
* The decompressor is **not** a small 16-bit stub in the boot block. The boot block's own
  code is 16-bit continuation-passing job code; the 32-bit work is delegated to the PE32
  module. `0xF7000–0xFBFFF` is a compressed blob sitting *inside* the boot block, and
  **no code in any executable region refers to it**: there is no dword `0x000F7000`
  anywhere in the image, and no `66 B8..BF imm32` in `0xF0000–0xF6FFF` carries a plausible
  pointer into `0x7000`–`0xFFFF`. The only dword `0x00007000` in uncompressed code is at
  `0x0B5FDA`, and inspection shows it is an *entry value* in a table of 3-byte
  `{u16 value, u8 index}` records (`0x0B5FC0`–`0x0B5FFF`:
  `0A0B 01 | 6C00 00 | 4A0B 00 | 6D00 00 | … | 7000 00 | …`), not a pointer. So the blob
  must be reached through a table or through the PE module. **[proved that there is no
  immediate reference; [inferred] that the PE module owns the loader]**
* I did get a working **recursive-descent disassembler** for the PE module
  (`tmp/bios/pe_module2.py`, capstone, seeded from `.text` start plus all 139 harvested
  `E8 rel32` targets): **74 functions / 2 526 instructions** recovered, listing in
  `tmp/bios/pe_text.asm`. That is the right starting point for finishing the job, and
  `tmp/bios/pe_funcs.pkl` caches the result.

**Why this matters for the answer, and why it does not sink it:** the compressed container
can only hold *late* POST / setup / ACPI / Option-ROM code. The early CPU MSR programming —
which is where `IA32_FEATURE_CONTROL` would have to be written, because it must happen
before the first `VMXON` and before any OS starts — lives in the **uncompressed**
`0x0B0000` module, and that module is fully disassembled (§5). So the *negative* result is
strong even though the *positive* extraction failed.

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

> **`IA32_FEATURE_CONTROL` is never written by this ROM's executable code.**
> **[proved]** for `0x0B0000`–`0x0B7FFF`, `0x0C1000`–`0x0C9900`, `0x0E002C`–`0x0E892C`,
> `0x0F0000`–`0x0FC5CC` — that is 100 % of the code in the image that is not compressed.
> **[inferred]** for the compressed container (§4).
>
> *Re-run 2026-12-08 over the whole 1 MiB with a third, independent implementation of all
> three methods (§13.6): still **0** sites. The only `3A`-bearing byte pattern anywhere in
> the image is `B1 3A` (`mov cl,0x3A`) — 8 occurrences, **all inside the compressed
> container**, i.e. not instructions. The MSR census (122 `wrmsr` / 123 `rdmsr`) and the
> three MSR tables are unchanged.*

And the corroborating negative:

> **The ROM never tests `CPUID.1:ECX[5]` (the VMX capability bit).**
> 75 `cpuid` instructions execute in the recovered code; exhaustive search for
> `0F BA E1 05`, `0F BA E9 05`, `F6 C1 20`, `83 E1 20`, `F6 C5 20`, `C1 E8 05` over all
> executable regions returns **0 hits**. **[proved]**

A BIOS that intended to gate VT-x would have to look at that bit. This one never does.
That is the strongest single piece of evidence that the "Intel Virtualization Technology"
setup option, if the 1101 setup menu even has one, is **not wired to anything in the
resident code**.

---

## 6. The gate — answer

### 6.1 There is no gate on this board

`IA32_FEATURE_CONTROL` is left at its hardware reset value. On the CPU this ROM targets
(the header at `0x00000+0x3C` names **`0x0001067A`** = 45 nm Core 2 "Penryn") the reset
value is `0x0000_0000`:

* bit 0 `LOCK` = **0** → the MSR is still writable;
* bit 2 `VMXON outside SMX` = **0** → VT-x is not yet enabled.

So the *only* thing standing between the machine and VT-x is whoever gets to `wrmsr`
first. A ring-0 driver can do it before any hypervisor starts. **No setup option, no NVRAM
variable, no CMOS byte, and no strapping is involved — those would all have to end in a
`wrmsr(0x3A, …)`, and there isn't one.**

### 6.2 The real limiter is the CPU, not the BIOS

On LGA775, VT-x is a **SKU property** surfaced as `CPUID.1:ECX[5]`. Many Core 2 SKUs
(E4xxx, E7xxx non-VT, most Pentium/Celeron of the era) have it fused off. If CPUID bit 5 is
0, no BIOS setting and no `wrmsr` will help. Since this ROM never reads that bit, its
hidden/visible setup option cannot be *the* reason VT-x is unavailable on a given
CPU+board combination. **[proved for the ROM; the CPUID/SKU statement is standard platform
behaviour, not something this ROM analysis establishes]**

### 6.3 Decision table — what to do when the setup option is hidden

Read MSR `0x3A` from ring 0 and branch on it. This is one instruction and completely safe:

| `rdmsr(0x3A)` | Meaning | What to do |
|---|---|---|
| `0x0` | unlocked, VT-x off | **`wrmsr(0x3A, 0x5)`** → VT-x usable for this boot. No reflash. |
| `0x1` | locked, VT-x off | BIOS (or an earlier boot stage) locked it *without* enabling. **This boot is dead.** Only a reflash with a patched ROM helps — see §9.4. |
| `0x4` | unlocked, VT-x on | Already usable. |
| `0x5` | locked, VT-x on | Already usable. |

On this board you will see **`0x0`** (or `0x4` if an earlier hypervisor already enabled it).
**[The `0x0` expectation is inferred from §5; it is trivially verifiable at runtime with the
above `rdmsr`, and that verification is the first thing to do on real hardware.]**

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

### 7.3 Independent architectural proof

`IA32_FEATURE_CONTROL` is a **volatile** MSR. A "warm boot" is by definition a reset (or at
least an `INIT`) that does **not** power-cycle the DRAM but **does** return the CPU's MSRs
to their reset values. Therefore:

> Any code path that requires `IA32_FEATURE_CONTROL` to be programmed **must** program it
> again after the reset — regardless of any warm-boot flag. A warm-boot flag cannot "skip"
> the programming and leave the MSR set, because the MSR is already cleared by the very
> reset that made the boot warm.

So the answer is **no**, twice over: the flag is not tested by this ROM, and even if it
were, it could not have the effect of skipping MSR 0x3A programming.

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
9. **No `0x3A` MSR reference anywhere in executable code.**
10. **No `CPUID.1:ECX[5]` test anywhere in executable code** (75 `cpuid`s inspected).
11. **No `0040:0072` reference, no `mov ax,0x1234`, no CMOS `0x0F` read.**
12. Absence of LZMA/zlib/gzip/bzip2 streams at the four high-entropy offsets.

**Inferred (labelled):**
* That the compressed container holds the AMIBIOS8 module set (setup, POST, ACPI, …).
* That MSR `0x3A` is *also* absent from the compressed container.
* That selector `0x28` is the flat/ROM code selector used to call the PE module, and that
  the PE module is relocatable and patched at load.
* That the ROM resets with `IA32_FEATURE_CONTROL = 0` on real hardware.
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
   cannot brick anything. This is the answer for this board (§6.3) and for any board whose
   BIOS leaves the MSR unlocked.
2. **Flip the setup/NVRAM variable.** Only helps if the variable actually feeds a `wrmsr`.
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
  compressed will defeat §5 unless you first crack the container (§4) or use AMIBCP.
* The `PE\0\0`-plus-validation scan finds AMI PE modules; it will not find modules in a
  different container (e.g. UEFI FFS volumes — a different generation, different tools).
* The `or imm` patch form assumes the canonical idiom. Compilers also emit
  `bts eax,2` (`0F BA E8 02`), `or al,5`, or a value precomputed in a register; always read
  the actual site rather than pattern-matching.
* Entropy thresholds are ROM-specific; recalibrate per image.
* Nothing here says whether *your* CPU has VT-x. That is `CPUID.1:ECX[5]`, full stop.

---

## 10. What remains unresolved

1. **The decompressor / container format (§4).** Not recovered. Consequence: the contents
   of `0x000C0`–`0x7E751`, `0x0B8000`–`0x0BFFFF`, `0x0C0000`–`0x0C0FFF` and
   `0x0F7000`–`0x0FBFFF` are unexamined. **This is the only reason the "no MSR 0x3A"
   conclusion is not 100 %.** Residual risk judged low because the early CPU MSR init lives
   in the uncompressed `0x0B0000` module, but it is not zero.
   → **Status 2026-12-08: still open.** MMTool 3.26, the obvious third-party route to this
   container, cannot run on this machine (§13). The byte-level audit over all uncompressed
   code was re-run and is unchanged (§13.6).
2. **Selector `0x28`'s base** when the boot block far-jumps into the PE module at
   `0x0F3273` (`jmp word 0x28:dword 0x6CD0`). The GDT the boot block installs was not
   located, so the mapping from `0x28:0x6CD0` to a physical address is unconfirmed. This
   does not affect any §5 or §7 conclusion.
3. **The `0x0B0000` header fields** (`0x60 / 0x08 / 0x10 / 0x18 / 0x47 / 0x18`) and the
   8-byte descriptor table at `0x0B0020` are not decoded. `0x60` is certainly the code
   offset; the rest is inferred to be entry-point/section metadata.
4. **Whether the 1101 setup menu contains an "Intel Virtualization Technology" item at all.**
   It would live in the compressed setup module. §5.5 shows it could not be wired to an MSR
   write, so it would be decorative — but that is an inference, not an observation.
5. **`0x0FC5CC`–`0x0FEFFF`, 10 804 zero bytes.** Presumed reserved/padding, unverified.
6. **Runtime confirmation.** Everything about the MSR's actual value on real hardware is
   predicted, not measured. The one-instruction `rdmsr(0x3A)` test in §6.3 settles it.

---

## 11. Scripts and artefacts

All under **`tools/bios/`** (moved there from `tmp/bios/` on 2026-12-08; every
`tmp/bios/…` path mentioned elsewhere in this document maps to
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

## 13. The MMTool 3.26 attempt (2026-12-08) — container **still open**

Goal: use AMI's own module tool to decompress the container of §4. Outcome: **the tool
cannot run on this machine**, so the container is still unopened. Everything in §5–§7
stands unchanged; §13.6 is an independent re-run of the §5 audit over the whole image.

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
(the earlier audit had two; the eight-entry one is new here):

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

### 13.7 New observation: the container is segmented, not one monolithic stream

While re-examining the container for this attempt (`logs/83`, `84`, `85`):

* The container holds **one 1 024-byte run of `0x00`** at `0x0C430`, and the same 1 024-byte
  zero run repeats at `0x0D430`, `0x0F430`, `0x10430`, `0x12430`, `0x14430`.
* It also holds ~57–58-byte zero runs at `0x002087`, `0x003087`, `0x004087` … `0x008087`
  and `0x015886`, `0x016886`, `0x017886` — each one **ending exactly on a `0x1000`
  boundary + `0xC0`**, i.e. on the boundary of a 4 KiB block that starts at
  `0xC0 + 0x1000·k`.
* Several 12-byte block prefixes repeat exactly between adjacent blocks
  (`0x30C0`=`0x40C0`, `0x50C0`=`0x60C0`, `0x70C0`=`0x80C0`, `0x160C0`=`0x170C0`).

A single LZ/entropy stream does not contain kilobyte runs of zeros or page-aligned
padding, so **the container is a sequence of fixed-size records, each independently
compressed and zero-padded** — a blocked/segmented codec rather than one stream.
**[proved: the runs and the 0x1000 periodicity; [inferred]: that each 4 KiB block is an
independently compressed unit]** That is a useful constraint for whoever attacks §4 next:
the unit of compression is ~4 KiB, and a candidate codec should be tested per block, not
against the whole 517 777 bytes at once. This also explains why the earlier zlib/lzma/bz2
probes at `0x000C0` failed: they were looking for a stream header where the format has
block padding.

### 13.8 Verdict

| Item | Status |
|---|---|
| MMTool 3.26 interface | **CLI exists** (`/e /ec /i /ic /r /rc /d /y /l /?`), case-sensitive, ROM first; **no list command** |
| MMTool 3.26 usable here? | **No.** CLI and GUI both `0xC0000005`; it never opens the ROM file |
| Module table | **not obtained** |
| Extracted modules | **0** |
| 0x3A over uncompressed code | **0 sites** — re-proved, three methods (§13.6) |
| 0x3A over the compressed container | **unknown — still open** |
| Original ROM integrity | **unchanged**, SHA-256 `371F4F4917EB40B3D761F2CABB306F8F7C570934596967A6EB4C93AE8DE97403` |

**The gap is not closed.** Next best routes, in order: (1) obtain a working MMTool on a
32-bit Windows XP/7 machine or VM and use §13.4's click-path with *In uncompressed form*;
(2) AMIBCP for AMIBIOS8, which ships the same decompressor; (3) implement the blocked codec
from §13.7's constraint. None of them was attempted here: (1) and (2) need a GUI or another
machine, and (3) is a reverse-engineering project, not a verification step.

