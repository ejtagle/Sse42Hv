# Runtime ROM self-analysis: reading the flash and deriving the VT-x CMOS bit without a database

**Status (updated): milestone 1 is implemented.** The analyser and the read-only
flash reader described here now exist as `hw/bios/vtx_rom_analyse.c` and
`hw/bios/vtx_rom_read.c`; they are host-tested against the eleven AMI images
(231 parts decoded byte-identically against `tools/bios/lh5.py`) and against
generated fixtures in CI, and they write nothing. See
[`VTX_ROM_ANALYSER.md`](VTX_ROM_ANALYSER.md) for what was implemented, the
per-ROM verdicts, the Award F-segment gap and what remains. The design below is
kept as written: it is what the implementation follows.

**Original status: design only, written before the implementation.** Every claim
below carries a label:

* **[proved]** — established by decoding/inspecting an artefact in this workspace, with the
  evidence named (file, offset, bytes).
* **[inferred]** — the most likely reading of the evidence; a second observation would be
  needed to call it proved.
* **[unverified]** — taken from vendor/public documentation, not from any artefact we
  control; must be confirmed read-only on the board before anyone relies on it.

Two inputs feed this design:

1. The analysis already in this repository — the AMI/ASUS image anatomy
   ([`ASUS_AMI_MSR3A_VTX_TRACE.md`](ASUS_AMI_MSR3A_VTX_TRACE.md) §14.3 part chain, §14.4
   LH5, §6.1 writer, §17 ten-version table) and the target ISA floor
   ([`ISA_BASELINE.md`](ISA_BASELINE.md) §2).
2. A fresh extraction of **AMI AFUDOS v3.05.04 with GAN support** (§1), performed for this
   document. AFUDOS is the vendor's own DOS flash reader/writer; the question was whether
   its flash-read path could be lifted. The answer is in §1.5: *it has no flash-read path of
   its own* — and that is a load-bearing result for this design, not a detour.

---

## 0. Decisions at a glance

| # | Decision | Why |
|---|---|---|
| D1 | The runtime reads the **whole flash image**, never individual bytes on demand. Validate the image before using any of it. | A wrong flash read looks exactly like a valid one until a structure fails to parse. Parsing is the only cheap proof. |
| D2 | Try the **memory alias** first (`4 GiB − flash size`), and only fall back to the **ICH7 legacy SPI port** (`RCBA + 0x3020`). | The alias needs no register writes at all. The SPI path does, and on ICH7 it is *not* the `RCBA + 0x3800` layout this project's notes assumed (§2.3). |
| D3 | **Never** use the SMI path AFUDOS uses. | It asks the platform firmware to do the read. We are the hypervisor; we cannot depend on SMM cooperation, and a read that goes through SMM is not an independent read. |
| D4 | Derive the token from the **decoded ROM**, decode it with the arithmetic of §3.4, and confirm with a **second token of a different width** plus the **writer's shape**. | One decoded example is a coincidence; two widths and the code shape are a derivation. |
| D5 | `hw/bios/known-boards.json` is a **confirmation** input only. Agreement → "derived and independently confirmed". No entry → still offer, labelled "derived from this ROM; not yet confirmed on hardware". **Disagreement → refuse and file a bug.** | A conflict means one of the two is wrong; acting on either would be acting on an unknown. |
| D6 | The only write anywhere is **one CMOS bit**. Flash is opened read-only and never written. | §5. |
| D7 | Any failure of any check is a **clean refusal**, never a guess. | §2.5. |
| D8 | State plainly, in the UI and in the log, that this path **cannot be validated in emulation** (§6). | Bochs has no ICH7 SPI controller and no RCBA; a green emulator run would prove nothing. |

---

## 1. What AFUDOS v3.05.04 actually does

### 1.1 The binary

Input (read-only; hashed before and after unpacking, unchanged):

```
C:\bios\tools\AMI AFUDOS v3.05.04 with GAN support.rar
  521 911 bytes  SHA-256 E4702F9C7C96A0A7863442696EA7278B13956487A8B409852450DAB3F811DE72
```

Unpacked to `tmp\bios\afudos\` (never executed), four members:

| file | size | SHA-256 |
|---|---|---|
| `AFUDOS.EXE` | 154 544 | `66EA90258D154BEA731294061131CED4BF5ED27E7CF1614A232AC15C3B18307E` |
| `AFUDOS.txt` | 16 100 | `904B9CC6A056102758AB2AAB62BE890E26694E7671D097B94395FD702603583E` |
| `readme.txt` | 4 652 | `19A3BC15DD24BB7CA167951518ACDDB888209677100C8537B3AA61D0409B418A` |
| `AMI_Aptio_AFU_User_Guide_NDA.pdf` | 428 544 | `C0E723913D8D751CC16510596538DDCF1AC43095B05FB87B15F3257500F08922` |

`AFUDOS.EXE` is a single DOS executable — there is no `.SYS`, no driver, no helper binary.
Its container is **not** MZ+LE/LX and not PE:

```
MZ header, e_lfanew = 0x2D00
at 0x2D00:  "PMW1"                      PMODE/W protected-mode image
            +4  maj/min = 01 21         v1.33  (minor is BCD-ish: 0x21 = 33)
            +6  flags   = 0x0001        bit 0 = objects are compressed
            +8  entry object 1, +0x29994
            +0x10 stack object 2, +0x22DE0
            +0x18 objtab @ 0x28, 2 entries; reloc table @ 0x58; data @ 0x8D58
obj 1: virtual 0x2EB23, stored 0x17A4D (96 845) -> expanded 191 267   compressed
obj 2: virtual 0x22DE0, stored 0x2699  (9 881) -> expanded  72 566   compressed
```

**[proved]** The image is PMODE/W 1.33 with a `PMW1` (not `LE`) protected-mode payload,
compressed with the PMW1 codec. The payload was decompressed with a from-scratch port of
PMODE/W's `DECODE.ASM` (`tools/bios/pmw1_unpack.py`); both objects decode to exactly the
size their headers advertise and consume exactly their stored bytes — the two independent
self-checks that make the decode trustworthy:

```
obj1  decoded 191267 bytes (consumed 96845 of 96845)  SHA-256 35905F69…FB86FC14
obj2  decoded  72566 bytes (consumed  9881 of  9881)  SHA-256 FAD7E892…0A3F6965
```

All offsets in §1.2–§1.4 are **offsets into the decompressed object 1** (plus its relocated
data), not into the file.

### 1.2 The flash read path: a software-SMI RPC, not a register sequence

The tool's only route to the flash is a trap into the platform's SMM handler. The chain, in
the order the code executes it:

**(a) Find the SMI command port** — function at `0x3BC2`:

```
0x3BD6  mov  eax,0x46225            ; gSmiPort (u16)
0x3BDB  call 0x2998                 ; already discovered?
0x3BE4  mov  ax,[0x46225]           ; yes -> return it
0x3BEE  mov  edx,0x10000
0x3BF3  mov  eax,0xF0000
0x3BF8  call 0x17E7                 ; map/scan 0xF0000..0x100000
0x3BFA  mov  [0x46297],eax
0x3C06  mov  eax,0xB2               ; NOT FOUND -> default SMI command port 0xB2
0x3C32  mov  edx,0x2EF6F            ; "$ASF"   (4-byte signature)
0x3C37  call 0xF1F                  ; memcmp over the F-segment
0x3C54  movzx eax,byte [entry+4]    ; offset to a pointer slot inside the block
0x3C5D  mov  [0x46227],entry+[entry+4]
0x3C75  mov  ax,word [entry+0xC]    ; <-- SMI command port lives at $ASF block +0xC
```

**(b) Publish the interface buffer to the firmware** — function at `0x51BA`:

```
0x51C8  mov  eax,[0x46227]          ; slot found in the $ASF block
0x51D1  mov  edx,[0x4087F]          ; the tool's SMI I/O block pointer
0x51D7  mov  [eax],edx              ; firmware will look here
```

**(c) Trigger the SMI** — function at `0x190D`, the primitive every command funnels through:

```
0x194C  mov  edi,[ebp-0x18]         ; context +0x00 -> EDI
0x1952  mov  esi,[ebp-0x14]         ; context +0x04 -> ESI
0x1958  mov  ebx,[ebp-0x10]         ; context +0x0C -> EBX   (the I/O block pointer)
0x195E  mov  ecx,[ebp-0x0C]         ; context +0x14 -> ECX
0x1964  mov  dx,word [ebp-8]        ; SMI command port
0x196B  mov  al,byte [ebp-4]        ; SMI command number
0x1971  out  dx,al                  ; <<< the trap; SMM reads the saved register state
0x1972  in   ax,dx                  ; four dummy reads = I/O delay
0x1974  in   ax,dx
0x1976  in   ax,dx
0x1978  in   ax,dx
```

The 0x1C-byte context block is zeroed and only `+0x0C` is filled, with
`*(u32*)0x4087F` (**[proved]** at `0x1981`: `memset(&ctx,0,0x1C)` then
`ctx[0x0C]=*(u32*)0x4087F` then `call 0x190D`). So the whole parameter exchange with the
firmware happens through **one pointer in EBX** — the register-passing is the calling
convention of the SMM "call gate", not a data path.

**(d) Command wrappers** — six fixed-command functions, each `movzx eax,word[0x46225]` /
`mov edx,<n>` / `call 0x1981`, plus two that take the command in AL:

| function | command | function | command |
|---|---|---|---|
| `0x4D27` | `0x20` | `0x4D93` | `0x23` |
| `0x4D4B` | `0x21` | `0x4DB7` | `0x24` |
| `0x4D6F` | `0x22` | `0x4DDB` | `0x25` |
| `0x4DFF` | generic (AL) | `0x4E18` | generic (AL) |

**(e) The block read** — function `0x4111`, the one the bulk walker calls:

```
ctx = *(u32*)0x40883            ; gpIntrBuf — the OFBD interface buffer
prev = *(u32*)0x4622B
prev->[0x10] = 0xFF             ; invalidate the previous status
*(u32*)0x4622B = ctx
ctx->[0x08] = <flash byte offset>       ; argument 1
ctx->[0x0C] = <length in bytes>         ; argument 2
if (callback) callback(offset, total, length);
call 0x4018                     ; cache/flag housekeeping
call 0x51BA                     ; re-publish the pointer (see (b))
call 0x4D6F                     ; SMI command 0x22
if (ctx->[0x10] == 0xFF) retry            ; up to 5 attempts ([ebp-4] = 5)
ctx->[0x10] == 1 -> success else failure
```

**[proved]** (offsets, arguments, command number, retry count, status sentinel).
**[inferred]** that command `0x22` is *read*: its callers (the walker at `0xC440`, sites
`0xC49B`, `0xC4AC`, `0xC4FF`, `0xC510`, `0xC6DF`, `0xC70D`, `0xC8E1`, `0xC922`, and the
second walker at `0x23D7B`, `0x23D8C`, `0x23F0A`) pass `(offset, length)` pairs taken from
the block table, while the sibling function `0x41CB` (command `0x23`) programs in fixed
`0x400`-byte (1 KiB) chunks — the read/write split that a 1 KiB page size implies. The
direction of the *copy* was not recovered: the integration buffer is a firmware-side
descriptor, and the tool's own view of it is not visible in the code that was disassembled.

**(f) Where the block list comes from** — the F-segment, not from the chipset. Function
`0x3C7D` copies `0x30` bytes from `"$FPS"`-block `+8` into a global at `0x4629B`; function
`0x3CEB` computes a table size as `count*9 + 0x19` with `count = word [desc+6]`; the walker
at `0xC440` iterates that table with a **9-byte stride** (`lea eax,[eax+eax*8]`) reading
`u32 offset` at `+0`, `u32 length` at `+4`, `u8` flags at `+8`.
**[proved]** for the layout and the stride; **[inferred]** that this is the flash region/block
map the firmware publishes (the strings `BiosRegionBase`/`BiosRegionLength` in the same
binary point the same way).

### 1.3 What is *not* in the binary — the negative evidence

Every one of these searches was run over the **decompressed** image (so compression cannot
hide anything), and each is cheap to re-run:

| searched for | result |
|---|---|
| `0x3800`, `0x3804`, `0x3808`, `0x380A`, `0x380C`, `0x3854`, `0x3874`, `0x3878`, `0x3880` as 32-bit immediates | **0 hits** |
| the same as 16-bit immediates | only byte coincidences: the three `0x3854` "hits" are the pair `74 38` (`je rel8`) followed by another byte; `0x3880` is `80 38` etc. **0 real hits** |
| `0xFED1F000`, `0xFEF00000`, fixed flash windows | 0 hits |
| PCI config read of offset `0xF0` (RCBA) | none: the PCI layer (`0x1AD4` read32, `0x1B45`, `0x1B87` read8, `0x1BF2` write32) has **no callers outside itself**; `0x1AD4` is reached only from its own wrappers. The layer is dead code from a library |
| memory-mapped flash copy (any fixed `0xFFxxxxxx` base) | 0 hits |
| `INT 15h` | **no `int 0x15` anywhere**; the only software interrupts are `int 0x1A` (1), `int 0x21` (10), `int 0x31` (1, DPMI), `int 0xBE` (1, Watcom runtime) |
| DOS driver / TSR interface | none — single EXE, no `.SYS` |

And the vendor's own readme says it in words: *"AFU only works for APTIO with SMI FLASH
support"* (`readme.txt:4`).

### 1.4 Which chipset's registers does it use?

**None.** AFUDOS v3.05.04 contains no chipset flash code of any kind, so the question
"does it match ICH7?" has no register answer. Its only platform assumptions are:

1. the SMI command port is `word[+0xC]` of a `"$ASF"` block in `0xF0000..0xFFFFF`, else
   **`0xB2`** (the APM/ACPI software-SMI port);
2. a firmware-owned interface buffer whose fields it fills (`+0x08` offset, `+0x0C` length,
   `+0x10` status) and whose pointer it publishes through the `$ASF` slot.

There is no auto-detection of ICH generations because there is no ICH code to select. On a
G41/P45 board (ICH7) this tool works **iff the board's SMM handler implements the AMI OFBD
interface** — which, for this ASUS firmware, it does: the same image carries the SMM code
that AFUDOS expects. In other words, AFUDOS's coverage of ICH7 is delegated, not
implemented.

### 1.5 Consequence for this design

AFUDOS cannot be the source of an "exact read sequence" for the hypervisor, because it
never touches the flash controller. What it *does* prove is more useful than a register
list:

* the firmware-side flash geometry on this board is a **table of 9-byte block descriptors**
  published in the F-segment — so the "AMI menu layout" idea the user proposed has an even
  stronger form: the *flash layout* is discoverable from the ROM/firmware itself, not only
  the setup-option layout;
* the vendor's own tool **trusts the firmware** for both layout and data, which is exactly
  what a hypervisor must not do. Our runtime path has to read the flash itself, and that is
  the rest of this document.

---

## 2. Reading the flash at runtime (read-only, defending downwards)

### 2.1 The ladder

```
rung 0   memory alias        4 GiB - flash_size, plain loads        no register writes
rung 1   ICH7 legacy SPI     RCBA + 0x3020, SPIS/SPIC/SPIA/SPID      register writes, read-only
rung 2   AMD SB SPI          0:14.3 config 0xA0 BAR, 8-byte FIFO     register writes, read-only
rung 3   nVidia MCP SPI      SMBus 0x0c05 config 0x74 BAR, GPIO      register writes, read-only
never    SMI                 AFUDOS's route                        requires SMM cooperation
```

We try rung 0, validate, and if no candidate alias validates we read the PCI
IDs and select **exactly one** SPI backend (rung 1, 2 or 3); an unrecognised
chipset refuses with the ID in the message instead of trying every controller
blindly. "Validate" is §2.4 — not a checksum of the transport, but **does the
image parse**.  The three register sequences, their citations in flashrom and
coreboot, and the safety constraints are in
[`SPI_ROM_BACKENDS.md`](SPI_ROM_BACKENDS.md).

### 2.2 Rung 0 — the memory alias (preferred)

The flash is decoded at the top of the 4 GiB space. This repository already proved, from the
ROM's own code, that the *firmware* reads its image that way
([`ASUS_AMI_MSR3A_VTX_TRACE.md`](ASUS_AMI_MSR3A_VTX_TRACE.md) §3.3): `mov esi,0xFFF00000`
then `or edi,0xFFF00000` to turn a file offset into a flat pointer, and an MTRR pair that
write-protects `0xFFF00000`–`0xFFFFFFFF`. **[proved for the firmware's own view]**

Runtime plan:

```
for size in (1 MiB, 2 MiB, 4 MiB, 8 MiB):          # the flash parts this board family used
    base = 0x1_0000_0000 - size
    probe = *(volatile u8*)(base + size - 0x16)    # where AMIBIOSC must be
    if memcmp(probe, "AMIBIOSC", 8) == 0: accept(size, base)
refuse if no candidate validates
```

The probe reads 8 bytes at one address before committing to a `size`-byte copy: a wrong
candidate returns `0xFF` or DRAM contents, not `AMIBIOSC`. The copy itself must be
`volatile`-qualified and unrolled/cached-bypassing — the region is MTRR-typed WP by POST,
so reads are cacheable and a plain `memcpy` is correct, but the compiler must not be allowed
to reorder or elide it.

What could make rung 0 fail, and why that is a *clean* failure: the alias is only decoded if
the chipset's BIOS-region decode and base address are enabled (ICH7: `BBAR` at
`SPIBAR+0x50` plus the LPC/BIOS decode enables **[unverified]**), and if firmware ever
reconfigured them the window reads as `0xFF` or as DRAM. Either way the probe fails and we
move to rung 1. No state is written, so a failed rung 0 costs nothing.

### 2.3 Rung 1 — the ICH7 legacy SPI port (fallback)

**Correction to this project's working assumption.** The register block at `RCBA + 0x3800`
with `BFPR`/`HSFS`/`HSFC`/`FADDR`/`FDATA0`/`FREG0-3`/`PR0-4` is the **ICH9 and later**
layout. ICH7/ICH7-M (the G41/P45 southbridge) puts its SPI registers at **`RCBA + 0x3020`**
with a different, legacy register set. Evidence, both external and specific:

* coreboot `util/inteltool/spi.c`: `#define ICH9_SPIBAR 0x3800`, `#define ICH78_SPIBAR 0x3020`,
  and for `PCI_DEVICE_ID_INTEL_ICH7`/`ICH7M`/`ICH7DH`/`ICH7MDH` it selects
  `spibaroffset = ICH78_SPIBAR` with the `ich7_spi_bar_registers[]` table.
* that table is: `0x00 SPIS` (u16), `0x02 SPIC` (u16), `0x04 SPIA` (u32), `0x08..0x47` data
  (64 bytes), `0x50 BBAR`, `0x54 PREOP`, `0x56 OPTYPE`, `0x58 OPMENU`, `0x60/0x64/0x68
  PBR0/PBR1/PBR2`. There is **no `FREG`/`PR`/`FRAP`/`HSFS`/`FDATA0` on ICH7** — those are
  descriptor-era registers.
* u-boot `drivers/spi/ich.h` gives the same struct (`spis`, `spic`, `spia`, `spid[8]`) and
  the bit names used below.

So the sequence to implement is the **legacy** one (`SPIS`/`SPIC`/`SPIA`/`SPID`), read-only:

```
rcba   = pci_read32(bus 0, dev 0x1F, fn 0, reg 0xF0) & 0xFFFFC000   ; bits 31:14
spibar = rcba + 0x3020
spis   = spibar + 0x00        ; u16   SPIS_SCIP 0x0001 busy
                              ;       SPIS_CDS  0x0004 cycle done
                              ;       SPIS_FCERR 0x0008 error
spic   = spibar + 0x02        ; u16   SPIC_SCGO 0x0002 start, SPIC_ACS 0x0004,
                              ;       SPIC_DBC 0x3F00 (byte count - 1), SPIC_DS 0x4000
spia   = spibar + 0x04        ; u32   24-bit flash address
spid   = spibar + 0x08        ; 64 bytes of data / 4-byte pre-op header

read(offset, n):
    spin until (SPIS & SCIP) == 0                  ; previous cycle finished
    write SPIS = CDS | FCERR                        ; write-1-to-clear
    write SPIA = offset & 0x00FFFFFF
    write the pre-op bytes for READ (opcode 0x03 + 3 address bytes) into SPID0
    write SPIC = SCGO | (opcode_index << 4) | ((n-1) << 8)
    spin until (SPIS & (CDS | FCERR)) != 0
    if (SPIS & FCERR) -> rung 1 failed, refuse
    copy n bytes out of SPID
```

with the reset opcode menu giving index 2 = `READ` / `READ_WITH_ADDRESS`
(`SPI_OPMENU_2 = 0x03`, `SPI_OPTYPE_2 = read with address` in u-boot's `ich.h`) and the
transfer capped at the 64-byte `SPID` window, so a 1 MiB read is 16 384 cycles.

**Label:** the *addresses* (`RCBA+0x3020`, `SPIS 0x00`, `SPIC 0x02`, `SPIA 0x04`,
`SPID 0x08`, bit values) are **[unverified]** here in the sense that matters: they come from
coreboot/u-boot, not from a measurement on this board. The *pre-op/opcode-index* micro-
protocol is the least certain part. That is precisely why this rung is second and why every
failure refuses.

Note also what rung 1 **must not** do: it must never write `BIOS_CNTL` (0:1F.0 offset
`0xDC`, `BIOSWE`), never write `BBAR`, never touch `PBR*`. Reading `SPIS`/`SPIA`/`SPID` is
side-effect free; polling `CDS` only *clears* status bits that our own (read) cycle set.
Rung 1 is read-only in the strict sense that it never changes what the flash contains and
never changes a protection setting.

### 2.4 Validate before trusting any byte

A read is only "the ROM" if it parses. The gate, in order:

1. **Classification** — `memcmp(img + size - 0x16, "AMIBIOSC", 8)` and version `"0800"` at
   `+8`. For a 1 MiB image that is offset `0xCFFEA`, exactly as §14.3 records.
   If it is absent, accept an Award/Phoenix-shaped image only for the purpose of *refusing
   with the right message*: `"Award Modular BIOS"`, `"PhoenixBIOS"`, `$Award` markers.
   No other shape is analysed.
2. **Part chain** — walk the AMIBIOS8 chain from the ABC header (`BeginLo`/`BeginHi`);
   require every part header to be inside the image and every stored part to fit; LH5 parts
   must decode to their `ExpSize`.
3. **Structural sanity** — the chain reachable from the header must cover the image without
   overlapping, and the decoded `POST_CSEG` must contain the byte pattern we later look for.

Any failure anywhere in the ladder = refusal, and the refusal says which rung failed.

### 2.5 Refusal is a feature

The path never "tries harder": no retry loops over rung 0, no partial images, no "probably
this is 2 MiB". If both rungs fail to produce an image that parses, the boot menu offers
only the database-described action *labelled as unconfirmed*, or verification-only.

---

## 3. Self-analysis: from the image to (CMOS index, bit)

### 3.1 The part chain

From `ASUS_AMI_MSR3A_VTX_TRACE.md` §14.3: `AMIBIOSC` ABC header, backwards chain of 20-byte
headers (`PrePartLo/Hi`, `CSize`, `PartID`, `IsComprs`, `RealCS`, `ROMSize`, `ExpSize`),
`IsComprs` inverted (`0x80` = stored, `0x00` = LH5). The parts we need:

| part | id | why |
|---|---|---|
| SLAB | `0x1B` | contains `POST_CSEG` (load `0x40000`), where the MSR-0x3A writer lives |
| Setup Client | `0x04` | the setup-question reader/decoder (`RUN_CSEG`) |
| Multilanguage | `0x21` | the `"Intel(R) Virtualization Tech"` string, a cross-check |

### 3.2 LH5, in C

Port `tools/bios/lh5.py` (322 lines, 10.7 KiB Python). What it is: LHA `-lh5-`, 8 KiB LZSS
dictionary, static Huffman tables rebuilt every `blocksize` (16-bit symbol count) symbols,
`DICBIT 13 / MAXMATCH 256 / THRESHOLD 3 / NP 14 / NT 19 / NC 510 / PBIT 4 / TBIT 5 / CBIT 9`.

Two pitfalls that must be carried across verbatim, because they are where the decode dies
silently:

* the bit buffer is a 16-bit **left-shifting** register fed MSB-first from the next input
  byte (`_fillbuf`), not a conventional LSB-first reader;
* `make_table()` walks a pointer that **starts in `table[]` and then continues into the
  `left[]`/`right[]` tree arrays**. Writing the leaf into `table[]` unconditionally corrupts
  the first entry and yields a stream that decodes for a few dozen literals and then
  diverges. The Kraft-sum test (`== 0x10000`) is the only reliable "not LH5" signal and must
  be kept — it is also what rejects the known false chain entry at `0xB9308` in 0802–1001.

C shape (≈340–420 lines, ≈ 5–7 KiB of compiled code): `struct lh5 { const uint8_t *src;
size_t src_len, pos; uint16_t bitbuf; uint8_t subbitbuf, bitcount; uint16_t c_len[510],
pt_len[0x80]; uint16_t c_table[4096], pt_table[256], left[1024], right[1024]; }` — about
**13 KiB of scratch** (4096+256+1024+1024 u16) that can live on the heap or in a single
static instance; no allocation inside, no recursion. Return `EFI_SUCCESS` only when exactly
`outsize` bytes were produced *and* the input was consumed to the advertised `ROMSize`.

### 3.3 Find the POST writer and its token

In decoded `POST_CSEG` (per §6.1 and §17.3, for every one of the eleven images we have):

1. find `mov ecx,0x3A` — `66 B9 3A 00 00 00`;
2. keep the sites that continue through `rdmsr`, a `LOCK` test with an early-out, and
   `and al,0xF9` (clear the two VMXON bits);
3. the writer then loads a **16-bit token** with `mov ax,<imm16>` (`66 B8 xx xx`) and calls
   the setup reader `call far F000:8F08`;
4. it then does `or al,1` and `wrmsr`. That last `or al,1` before `wrmsr` is what makes a
   disabled item yield `0x00000001` rather than an unlocked MSR.

There are **two** writers per image (a primary path and an SMX variant), and they must agree
on the token. That is check #1.

### 3.4 Decode the token

```
byte  = (T & 0xFFF) >> 3
bit   = (T & 0xFFF) & 7
width = T >> 12            ; 0 means 16
mask  = ((1 << width) - 1) << bit
bank  = byte >= 0x80 ? extended : standard
index = byte >= 0x80 ? byte - 0x80 : byte
ports = extended ? (0x72,0x73) : (0x70,0x71)
```

For this board family: `T = 0x1557` → `byte 0xAA`, `bit 7`, `width 1`, `mask 0x0080`,
`bank extended`, `index 0x2A`. Same token in all ten versions 0304–1001 plus 1101 (§17.2).

### 3.5 Confirm it the way the analysis does

Three independent confirmations, all required:

* **C1 — a second token of a different width.** Every image also reads `0x8300`
  (`mov ax,0x8300` → `call far F000:8F08`) and consumes it **byte-wise** (`cmp al,bl`).
  `0x8300` must decode to `byte 0x60, bit 0, width 8, mask 0x00FF`, standard bank. A decoder
  that gets the width rule wrong fails here, because the code's use of the value is
  byte-wide and cannot be explained by a 1-bit decode.
* **C2 — the writer's shape.** `and al,0xF9` … `mov ax,<token>` … `call far F000:8F08` …
  `or al,1` … `wrmsr`, with `ecx = 0x3A` and the `LOCK` early-out. If the shape is not
  exactly this, we are looking at different code than the analysis did.
* **C3 — the menu text.** `"Intel(R) Virtualization Tech"` (and the `requried`-typo help
  text) present in the decoded Multilanguage part.

Any of C1/C2/C3 failing = refuse (§2.5).

---

## 4. The database's role: confirmation only

Table: [`hw/bios/known-boards.json`](../hw/bios/known-boards.json), schema
`sse42hv.bios.known-boards/1`, keyed `boards."<board>".versions."<bios version>"`, each entry
carrying `rom.sha256`, `vtx.token_decode{byte,bit,width,mask,bank,cmos_index,port_index,
port_data}`, `vtx.writers[]`, `vtx.cross_check` and `vtx.language`.

Matching is by **SHA-256 of the image we read**, not by board name and not by version
string: the ROM is the identity. (A version string can be edited; the hash cannot.)

Reconciliation, exactly:

| derived | table | verdict | action |
|---|---|---|---|
| (idx, bit) | entry exists, equal | **"derived and independently confirmed"** | offer the action |
| (idx, bit) | no entry for this hash | **"derived from this ROM; not yet confirmed on hardware"** | offer the action, with that label shown before the confirmation prompt |
| (idx, bit) | entry exists, **different** | **conflict** | **refuse**, show both values, and emit a bug report block (image hash, derived fields, table fields, which check passed). Nothing is written |
| derivation failed | any | — | refuse; at most offer the table entry explicitly labelled "from the database only; this ROM did not derive" — and only if the hash matches |

A conflict is never resolved in favour of either side. One of the two is wrong, and we do
not know which; acting would be acting on an unknown. This is the rule that keeps the
database from becoming a single point of failure: it can only ever *agree* or *stop us*.

Where the database is also useful: it tells us what a *confirmation* looks like
(`disabled_value 0x00000001`, the writer addresses, the `cross_check` token), so a
disagreement is diagnosable rather than mysterious.

---

## 5. Safety

1. **Flash is read-only, always.** Rung 0 issues loads. Rung 1 issues `SPIS`/`SPIA`/`SPID`
   reads and only writes status bits it owns (`CDS|FCERR`) and its own `SPIA`/`SPIC` cycle
   registers. No `BIOS_CNTL`, no `BBAR`, no `PBR*`, no opcode that writes the array
   (`0x02`, `0xD8`, `0x06` are never emitted).
2. **Dump CMOS first.** Both banks: standard via `0x70/0x71`, extended via `0x72/0x73`,
   the full 256+256 bytes, into the log, before anything is written. If the dump fails, stop.
3. **The only write is one bit** in one CMOS byte, as a read-modify-write of the dumped
   value with the derived mask.
4. **Cold reset** afterwards — the ROM's own text says a full reset is required. Prefer a
   real power cycle; the fallback is the chipset reset control at port `0xCF9`
   (`FULL_RST|SYS_RST`), and **`0xCF9` on this board must be verified read-only in the
   chipset documentation before use [unverified]**.
5. **Verify after reboot — by observation, not by assumption.** `rdmsr(0x3A)` and compare
   with the value the ROM's path implies (`0x00000005` when the item is enabled,
   `0x00000001` when disabled). Re-read CMOS index/bit to confirm the write stuck.
6. **Never claim success unobserved.** If the machine does not come back, or the MSR/CMOS
   reads do not match, the report says exactly what was observed and what was expected —
   including "unknown, the board did not return".
7. The whole analysis runs **before** the confirmation prompt, and its refusal paths are
   exercised by construction (a wrong-size image, a corrupted part chain, a token that fails
   C1). A refusal is a normal outcome, logged as such.

---

## 6. The honest gap: this cannot be validated in emulation

**Bochs has no ICH7 SPI controller.** The tree's Bochs build is the stock 440FX/PIIX3
machine (`hw/bochs/config.h`: `BX_SUPPORT_PCI 1`, no SPI device; `tools/bochstest/
sse42hv.bochsrc` loads a ROM *image* at `0xffe00000`, it does not model a flash part). There
is no RCBA, no `SPIBAR`, no `SPIS/SPIC/SPIA`, no `BBAR`, and no firmware SMM handler that
would answer an SMI. Therefore:

* rungs 1, 2 and 3 **can now be executed in Bochs**, by harness patches
  `0009` (ICH7) and `0010` (AMD SB and nVidia MCP).  The unmodified reader
  reads a synthetic 1 MiB flash byte-identically through each; see
  [`SPI_ROM_BACKENDS.md`](SPI_ROM_BACKENDS.md) §5.  A model is not a board,
  so the silicon claims in this section still stand: the real BAR values, the
  real ROM-Armor/strap state and the real flash timing are unproven until the
  first board run;
* rung 0 **can appear to work** under Bochs only because the ROM image is mapped as memory —
  which is exactly the trap: a green emulator run would prove the *parser*, not the reader;
* the emulator now proves the *protocol* against the models built from the same
  flashrom/coreboot sources, but nothing about the real controller's silicon, the real
  `BBAR`, the real alias decode or the real SMM can be learned from it.

So this is the first part of the project that must be written defensively and is still
**first exercised on real silicon** after the emulator stage. What makes that acceptable:

* it only **reads** — the worst case of a wrong rung 1 sequence is a hang or a
  `FCERR`, not a modified flash;
* it **validates structure before trusting bytes** — a wrong read cannot masquerade as a
  ROM for long, because `AMIBIOSC` + the part chain + LH5's Kraft sum all have to agree;
* **every failure is a clean refusal** with the failing rung named, so the first board run
  produces a diagnosis rather than a mystery;
* the parts that *can* be tested off-board are tested off-board: the part-chain parser, the
  LH5 decoder and the token arithmetic are all exercised against the eleven real images this
  repository already has.

What will be proven by the first board run, if anything: whether rung 0 works. That is a
single read of 8 bytes at `size-0x16` for each candidate size, and it is the cheapest
possible experiment.  If rung 0 is unavailable, the same run tests one of rungs 1-3,
chosen by the board's own PCI IDs, and every failure names the rung and the reason.

---

## 7. Effort

### 7.1 LH5 → C

| item | estimate |
|---|---|
| direct port of `lh5.py` (bit reader, `make_table`, `read_pt_len`, `read_c_len`, `decode_c`, `decode_p`, main loop) | **4–6 h**, ≈ 340–420 lines |
| scratch memory | ≈ 13 KiB static/heap (u16 tables), no allocation in the loop |
| differential test vs the Python decoder on 11 images × 21 parts (byte-identical SHA-256 per part) | **2–3 h** |
| hardening: bounds checks, "consumed exactly", Kraft-sum rejection | **1–2 h** |
| **total** | **≈ 1.5–2 days**, and the differential test is what makes it a port rather than a rewrite |

Risk is concentrated in exactly two places (`_fillbuf`'s 16-bit left-shifting register and
`make_table`'s pointer walk); both are documented in the Python file's own comments, which is
why the estimate is days and not weeks.

### 7.2 The whole path

| work item | estimate |
|---|---|
| flash read, rung 0 + rung 1 + validation ladder | 2–3 days |
| AMIBIOS8 part chain parser + per-part bounds/CRC | 1 day |
| LH5 in C (above) | 2 days |
| locate writers/decoder, extract the token (x86 scanning of 16-bit `POST_CSEG`) | 2–3 days |
| cross-checks C1–C3 | 1 day |
| database reconciliation + the four verdicts + bug-report block | 1 day |
| CMOS dump / single-bit write / reset / post-boot verification, refusal paths, logging | 1–2 days |
| integration into the driver UI (`hw/platform/DxeMain.c`, `Sse42HvGfx*`) + an off-board test harness | 2 days |
| **first hardware-tryable milestone** (read + parse + derive, *no writes*) | **≈ 5–6 days** |
| **complete, read + write + verify** | **≈ 12–15 working days** |

Everything except the two reads (rung 0, rung 1) is host-testable against the eleven images
we already have, which is why the majority of the estimate is not at risk from the emulator
gap.

---

## 8. Artefacts

* `tools/bios/pmw1_unpack.py` — PMW1 (PMODE/W 1.3x) unpacker, written for §1.1 and usable
  on any PMODE/W-based DOS utility. Read-only: it parses and decompresses, never executes.
* This document.
* Reference material used for §2.3 (not committed; fetched from upstream):
  coreboot `util/inteltool/spi.c` (`ICH78_SPIBAR 0x3020`, `ich7_spi_bar_registers[]`),
  u-boot `drivers/spi/ich.h` (`struct ich7_spi_regs`, `SPIS_*`/`SPIC_*`, opcode menu) and
  `drivers/spi/ich.c` (cycle setup and status polling).
* The AFUDOS archive, `AFUDOS.EXE` and the decompressed objects are **not committed**; only
  their hashes and the offsets in this document are.
