# The SPI read backends: ICH7, AMD SB, nVidia MCP

**Status:** implemented, mock-tested and **executed in Bochs**; never run on
silicon.  `VtxReadRom()` has four rungs: rung 0 (the 4 GiB alias); rung 1
(Intel ICH7, matching the open-source implementation); rung 2 (an AMD
SB600/SB700/710/750/SB800/810/850 legacy-FIFO reader); and rung 3 (an nVidia
MCP55/61/65/67/68/MCP78/MCP79/MCP89 GPIO bit-bang reader).  Bochs patch `0010`
models the AMD and nVidia controllers, and the unmodified reader reads a synthetic
1 MiB flash through each one byte-identically (section 5).

**Labels used below**

* **[proved]** - read directly out of the named file and function.  This is a
  statement about *that source*, not about the board.
* **[inferred]** - the most likely reading when the source has a gap.
* **[mock]** - proved by `tools/bios/vtx_rom_read_mock_test.c` against a
  synthetic register file, i.e. the code follows the source.
* **[untested]** - needs the board; a Bochs model can run the code, not the silicon.

The task brief contained five factual assumptions that the sources do not
support.  They are corrected here, before the sequences, because a backend
written to the brief instead of to flashrom would be dangerous:

| brief said | source says |
|---|---|
| `flashrom/nforce_mcp6x.c` | the file is **`mcp6x_spi.c`**; `nforce_mcp6x.c` and `nforce_mcp54.c` have never existed in the flashrom repository (checked through the GitHub commits API for both paths). |
| nVidia SPI at **`0:0x0A.0`** | the MCP SPI interface is five **GPIO bits** in the SMBus device's 64 KiB BAR.  The SMBus is normally `00:01.1`; flashrom finds it by vendor `0x10de` and PCI class `0x0c05`, not by a fixed device number. |
| nVidia "opcode/status layout" | there is **no opcode register, no status register and no FIFO**.  The bus is clocked by writing `BAR+0x530`.  The only "protocol" is the five GPIO bits and the REQUEST/GRANT handshake. |
| `SPI_CNTRL`/`SPI_STS`/`SPI_FADDR`/`SPI_FDATA` family | AMD's legacy controller uses `SPI_Cntrl0` (`00h`), `SPI_Cntrl1` (`0Ch`), `SPI_CmdValue0..2`, `SPI_RestrictedCmd1..2`; there is no `FADDR`/`FDATA` in the SB generation.  The `SPI100` core (Yangtze/Promontory) is a different interface and is refused, not guessed. |
| `coreboot/src/southbridge/amd/sb600/spi.c` | that path has **never existed** in coreboot (commits API).  `src/southbridge/amd/sb700/spi.c` does exist (tag 4.8) and confirms the SB700 protocol. |

---

## 0. Answers first

| question | answer |
|---|---|
| Which backends run? | Rung 0 alias; then **exactly one** of rung 1 ICH7, rung 2 AMD SB, rung 3 nVidia MCP, selected from PCI IDs. |
| Unknown chipset? | `REFUSED_NO_KNOWN_SPI_CHIPSET`, with both candidate IDs in `Result.Detail`; **no MMIO write**. |
| ICH7 opcode slot? | Read from `OPMENU` (`SPIBAR+0x58`); the slot that contains `0x03` is used.  The reset table has it at slot 2, flashrom's programmed table at slot 1; neither is assumed. |
| AMD transaction size? | **8 bytes** per cycle (`FIFO_SIZE_OLD`), address included in the three Tx bytes.  1 MiB is 131 072 cycles. |
| nVidia transaction size? | No FIFO: one CS# per block, unlimited bytes.  The reader uses 4 KiB blocks. |
| Flash size? | No trusted size register on any of the three; probe the top marker at 512 KiB/1/2/4 MiB (AMD, nVidia) or 1/2/4/8 MiB (ICH7, alias). |
| Testable in Bochs? | **Yes, all three.**  Patch `0009` models ICH7; patch `0010` models AMD SB and nVidia MCP.  The unmodified reader reads 1 MiB byte-identically through each (section 5). |
| First real execution? | The board, for all three SPI rungs; a model is not a board. |

---

## 1. The register sequences, with citations

All flashrom citations are against the current `main`; the function names are
stable even if line numbers move.  The coreboot citation is tag `4.8`, the last
tree that still contains the SB700 driver.

### 1.1 Intel ICH7 (rung 1, existing - corrected)

**Registers** - `flashrom/ichspi.c`, the `ICH7_REG_*` defines and
`ich7_run_opcode()`:

| offset | name | use |
|---|---|---|
| `RCBA + 0x3020` | SPIBAR | `RCBA = pci_read_long(0:1F.0, 0xF0) & 0xFFFFC000` (`chipset_enable.c:enable_flash_ich_spi()`) |
| `+0x00` u16 | `SPIS` | `SCIP 0x0001`, `CDS 0x0004`, `FCERR 0x0008`, reserved mask `0x7FF0` |
| `+0x02` u16 | `SPIC` | `SCGO 0x0002`, `DS 0x4000`, `DBC = (count-1) << 8`, opcode slot in bits 6:4 |
| `+0x04` u32 | `SPIA` | 24-bit flash address |
| `+0x08` | `SPID0..N` | up to 64 data bytes |
| `+0x58` u64 | `OPMENU` | eight opcode bytes |
| `+0x50` | `BBAR` | BIOS base (never written) |
| `+0x54/0x56` | `PREOP`/`OPTYPE` | pre-op and opcode types (never written) |
| `+0x60/0x64/0x68` | `PBR0-2` | protected ranges (never written) |

**Sequence** - `ich7_run_opcode()` in order:

1. wait for `SPIS.SCIP` to clear;
2. `SPIA = (SPIA & 0xFF000000) | (offset & 0xFFFFFF)`;
3. `SPIS = (SPIS & 0x7FF0) | CDS | FCERR` (write-1-to-clear our own status);
4. `SPIC = DS | ((len-1) << 8) | (opcode_slot << 4) | SCGO`;
5. wait for `CDS` or `FCERR`; `FCERR` is a refusal;
6. read `SPID0..N`.

**The correction.**  The old rung 1 hard-coded `opcode slot = 2` and wrote a
`0x03 + address` pre-op header into `SPID0`.  `ich7_run_opcode()` does neither:

* it locates the requested opcode in `OPMENU` and passes **that slot** in
  `SPIC[6:4]`.  The slot depends on controller state: the ICH7 reset table
  (modelled by `hw/bochs/patches/0009-ich7-spi-flash-controller.patch`) is
  `{0x01, 0x02, 0x03, 0x05, 0x20, 0x9F, 0xD8, 0x0B}`, with `0x03` at slot 2;
  flashrom's `O_ST_M25P`, which it programs when the controller is unlocked
  (`ich_init_opcodes()`), is `{0x02, 0x03, 0x20, 0x05, 0x90, 0x01, 0x9F, 0xC7}`,
  with `0x03` at slot 1.  A hard-coded slot is only correct for one of them;
* there is no pre-op header on ICH7 programmed access: `SPIA` carries the
  address and `OPMENU`/`OPTYPE` carry the opcode and its type.  `SPID` is the
  data buffer, so the old write put data into the buffer that the read was about
  to overwrite.  The old code also left `SPIC.DS` clear; `ich7_run_opcode()`
  sets `DS` for every data cycle, read included.

The new code reads `OPMENU` and uses the slot that contains `0x03`; if `0x03`
is absent it refuses (`REFUSED_SPI_CONTROLLER_DISABLED`) rather than
reprogramming the protected table.  The mock starts from the reset table
(`0x03` at slot 2) and has a second case that moves `0x03` to slot 5 and puts
`0xAA` in slot 2; both must succeed, and the second must report `opmenu#5`.
**[proved from flashrom and patch 0009] [mock]**

### 1.2 AMD SB600/SB700/710/750/SB800/810/850 (rung 2, new)

**Detection** - `flashrom/sb600spi.c:determine_generation()`:

| LPC bridge `0:0x14.3` device ID | generation |
|---|---|
| `0x438D` | SB6xx |
| `0x439D` | SB7xx/SP5100 when the `1002:4385` SMBus revision (config `0x08`) is `0x39..0x3D`; SB8xx/SB9xx/Hudson-1 when it is `0x40..0x42` |

`0x780E`/`0x790E` are FCH parts; they are recognised only to refuse them
(`REFUSED_UNSUPPORTED_SPI_GENERATION`), because they use the SPI100 core (see
below), which is outside the K8/K10 target.

**BAR** - `sb600_probe_spi()` reads `pci_read_long(dev 0:0x14.3, 0xA0)` and
masks `0xFFFFFFE0`.  The low five bits are flags: `AltSpiCSEnable` bit 0,
`SpiRomEnable` bit 1, `AbortEnable` bit 2 (AMD SB700/710/750 RRG, SPI Base_Addr
register).  `0xFFFFFFFF` is flashrom's marker for "ROM Armor is possibly
active".  Coreboot `src/southbridge/amd/sb700/spi.c:get_spi_bar()` independently
does `pci_read_config32(PCI_DEVFN(0x14, 3), 0xA0) & ~0x1F`.

**Registers** - `flashrom/sb600spi.c:sb600_spi_send_command()` and the
`sb600_spi_controller` comment:

| offset | name | use |
|---|---|---|
| `+0x00` byte | `SPI_Cntrl0[7:0]` `SPI_OpCode` | opcode (`0x03`) |
| `+0x01` byte | `SPI_Cntrl0[15:8]` | `RxByteCount << 4 | TxByteCount` |
| `+0x02` byte | `SPI_Cntrl0[23:16]` | bit 0 `ExecuteOpCode`, bit 4 `FifoPtrClr`, bit 5 `FifoPtrInc` |
| `+0x04` u32 | `SPI_RestrictedCmd` | four restricted-opcode bytes (never written) |
| `+0x08` u32 | `SPI_RestrictedCmd2` | four more (never written) |
| `+0x0C` byte | `SPI_Cntrl1[7:0]` | the 8-byte TX/RX FIFO port |
| `+0x0D` | `SPI_Cntrl1` | bits 2:0 `FifoPtr`, bits 5:4 `NormSpeed` |
| `+0x10/0x14/0x18` | `SPI_CmdValue0..2` | bridge-mode command compares (never written) |
| `+0x1C` | `SPI_FakeID` | bridge-mode ID (never written) |

**Sequence** - `sb600_spi_send_command()`, in order:

1. `BAR+0x00 = 0x03` (opcode);
2. `BAR+0x01 = (readcnt << 4) | 3` (three address bytes to send);
3. reset the FIFO pointer: set `BAR+0x02` bit 4, wait for `BAR+0x0D & 7 == 0`;
4. write the three address bytes to `BAR+0x0C`;
5. check `BAR+0x0D & 7 == 3`;
6. reset the pointer again, then set `BAR+0x02` bit 0 (`ExecuteOpCode`);
7. wait for bit 0 to self-clear (bounded);
8. check the pointer is `(3 + readcnt) & 7`;
9. reset, skip the three address bytes, read `readcnt` bytes from `BAR+0x0C`;
10. verify the count byte at `BAR+0x01` is still what was written.

`readcnt` is capped at `FIFO_SIZE_OLD = 8` (`spi_master_sb600.max_data_read`),
and the FIFO is an 8-byte ring: an 8-byte read wraps the response over the
address bytes, which is why step 9 skips *after* the reset.  The mock models
exactly that ring.  **[proved from flashrom] [mock]**

Coreboot `spi_ctrlr_xfer()` (`src/southbridge/amd/sb700/spi.c`) is the second
source: same `0xA0 & ~0x1F` BAR, opcode at `+0x00`, count at `+0x01`,
execute/FIFO-reset at `+0x02`, FIFO at `+0x0C`, pointer at `+0x0D`, and
`AMD_SB_SPI_TX_LEN 8`.  **[proved from coreboot]**

**Generation differences this backend handles**

* SB600 (`0x438D`): config `0xA0` bits 4:0 reserved; no `SpiRomEnable` check.
* SB700/710/750 and SB800/810/850 (`0x439D`): `SpiRomEnable` (config `0xA0`
  bit 1) must be set; the reader refuses if it is clear.  flashrom only logs
  this bit; refusing is stricter and avoids driving an interface the RRG says
  is disabled.
* SB8xx adds `SpiBusy` (`SPI_Cntrl0` bit 31) and `SpiReadMode` bits; the read
  protocol and the 8-byte FIFO are unchanged, so the same sequence applies.
* Hudson-1 (`0x439D`, SMBus rev `0x40..0x42`) is the same legacy interface and
  is accepted.
* Yangtze/Promontory/SPI100 (`0x780E`/`0x790E`) is **not implemented**: the
  `SPI100` core uses command `0x45`, trigger `0x47`, Tx/Rx counts `0x48`/`0x4B`
  and a buffer at `0x80` (`spi100_spi_send_command()`), and is refused by name.
  **[proved from flashrom, refused by this code]**

### 1.3 nVidia MCP55/61/65/67/68/MCP78/MCP79/MCP89 (rung 3, new)

**There is no register FIFO.**  `flashrom/mcp6x_spi.c` is a bit-bang driver.
The five signals live in one GPIO byte in the SMBus device's 64 KiB MMIO BAR:

| bit | signal | function |
|---|---|---|
| 0 | `REQUEST` | `mcp6x_request_spibus()` |
| 1 | `CS#` | `mcp6x_bitbang_set_cs()` (active low) |
| 2 | `SCK` | `mcp6x_bitbang_set_sck()` |
| 3 | `MOSI` | `mcp6x_bitbang_set_mosi()` |
| 4 | `MISO` | `mcp6x_bitbang_get_miso()` |
| 8 | `GRANT` | the 16-bit value at `+0x530` |

**BAR** - `mcp6x_spi_init()`: find the `0x10de` device of PCI class `0x0c05`
(SMBus), read config dword `0x74`, mask `~0xffff` (the low 16 bits are not
address), map 64 KiB and use offset `0x530`.  On the K8/K10 boards this device
is normally `00:01.1`, **not** `00:0A.0`.  The ISA/LPC bridge that decides
whether the flash is on SPI is a different device: flashrom's chipset table
matches MCP55 `0x0360..0x0367`, MCP61 `0x03E0/1/3`, MCP65 `0x0440..0x0443`,
MCP67 `0x0548`, MCP78S `0x075C/D`, MCP73 `0x07D7`, MCP79 `0x0AAC..0x0AAF` and
MCP89 `0x0D80` ISA bridges; `enable_flash_mcp6x_7x()` reads ISA config `0x8A`
bits 6:5 and requires `0b10` for SPI.  **[proved from flashrom]**

**Sequence** - `mcp6x_spi.c` plus `bitbang_spi.c`:

1. request: read `BAR+0x530`, set bit 0, write; poll the 16-bit value until
   bit 8 (`GRANT`) is set;
2. CS# low (bit 1 = 0);
3. for each of opcode `0x03`, address `[23:16]`, `[15:8]`, `[7:0]`, and each
   data byte: shift MSB first, mode 0 - SCK low with the bit on MOSI, then SCK
   high; for reads, sample MISO after SCK rises
   (`bitbang_spi_write_byte()`/`bitbang_spi_read_byte()`);
4. SCK low, CS# high;
5. release: clear bit 0.

The reader does a bus-init (CS# high, SCK/MOSI low) once before the probes, and
requests/releases around each block.  It reads 4 KiB blocks.  The GPIO byte is
read-modify-written so the other output bits are preserved; only bits 0, 1, 2
and 3 are ever changed.  **[proved from flashrom] [mock]**

There is **no opcode register and no error status**.  A wrong opcode or a wrong
address cannot be reported by the controller; the only gate is the
top-of-image marker.  This is why the opcode is a literal and why the block
reader is deliberately small.

**What is not implemented**: the `?`/untested MCP7x variants that flashrom
handles heuristically, and any board where the flash is strapped to LPC.  The
SMBus ID must be one of `0x0368`, `0x03EB`, `0x0446`, `0x0542`, `0x0752`,
`0x07D8`, `0x0AA2`, `0x0D79`; anything else refuses with the ID in the message.

---

## 2. Safety constraints from those sources

### 2.1 What this reader must never write

| backend | never written | why |
|---|---|---|
| ICH7 | `BIOS_CNTL` (`0:1F.0` `0xDC`, `BIOSWE` bit 0, `BLE` bit 1) | flashrom writes `BIOSWE=1`/`BLE=0` to enable programming (`enable_flash_ich_bios_cntl_common()`); a reader has no reason |
| ICH7 | `BBAR` (`SPIBAR+0x50`), `PREOP`/`OPTYPE` (`+0x54/0x56`), `OPMENU` (`+0x58`), `PBR0-2` (`+0x60/64/68`) | base, opcode table and protected ranges: changing them changes what the controller will execute |
| AMD | `SPI_Cntrl0` bits 22/23 (`SpiAccessMacRomEn`/`SpiHostAccessRomEn`) | **clear-once protection bits** (RRG 3.1.3); once cleared, the host cannot access the BIOS half.  This reader writes the opcode as a **byte** at `+0x00` and never a 32-bit value |
| AMD | `SPI_RestrictedCmd`/`SPI_RestrictedCmd2` (`0x04`/`0x08`), `SPI_CmdValue0..2` (`0x10/14/18`), `SPI_FakeID` (`0x1C`) | protected-command and bridge configuration; read-only once an access bit is cleared |
| AMD | `SPI Base_Addr` (config `0xA0`) | the BAR itself |
| nVidia | anything except `BAR+0x530` bits 0-3 | the other bits are other GPIO functions; the RMW preserves them |

### 2.2 Opcodes that must never be issued

The three paths only ever place one value in the command position:

* ICH7: the `OPMENU` slot whose byte is `0x03` - never a write/erase slot;
* AMD: the literal byte `0x03` at `BAR+0x00`;
* nVidia: the literal first byte `0x03`.

The forbidden set, named so nobody "completes" the reader later:

```
0x02  Page Program            0x06  Write Enable          0x04  Write Disable
0xD8  Sector Erase            0x20  Sector Erase (4K)     0xC7  Chip Erase
0x01  Write Status Register   0x05  Read Status (safe)     0x31  Write Status (K8)
0x9F  Read ID (safe, unused)  0x0B  Fast Read (safe, unused)
```

`0x05` (`RDSR`) and `0x9F` (`RDID`) are read-only but are not used: the size
question is answered by the structural probe, so the reader does not need them.
The mock fails the test if the command byte is ever anything but `0x03`.

**Structural argument.**  On AMD and nVidia the command is a literal and the
only data written to the controller is the address; on ICH7 the command is
selected from `OPMENU` by matching the byte `0x03`, and the code refuses if it
is absent.  There is no variable that can carry another opcode into a write.
**[proved by inspection and by the mock's opcode counters]**

---

## 3. Detection

Rung 0 runs first because it writes nothing.  If no candidate alias validates,
`VtxReadSelect()` reads PCI config (reads only) and returns one backend:

1. `0:1F.0` vendor `0x8086` and device in `{0x27B0, 0x27B8, 0x27B9, 0x27BC,
   0x27BD, 0x5031}` -> **ICH7** (flashrom `enable_flash_ich7` table).
2. `0:14.3` vendor `0x1002` and device `0x438D` or `0x439D` -> **AMD SB**
   (or `0x780E`/`0x790E`, which rung 2 refuses as SPI100).
3. a bus-0 scan for vendor `0x10DE` and an ISA/LPC device in the flashrom
   `enable_flash_mcp6x_7x` list -> **nVidia MCP**.
4. otherwise `REFUSED_NO_KNOWN_SPI_CHIPSET` with
   `Detail = "1F.0=8086:2918 14.3=FFFF:FFFF; no known SPI controller"`.

The AMD BAR is config `0xA0` masked `0xFFFFFFE0`; the nVidia BAR is SMBus
config `0x74` masked `0xFFFF0000`; the ICH7 RCBA is `0:1F.0` config `0xF0`
masked `0xFFFFC000`.  Each backend then validates the result before the first
register write: MMIO range (>= `0x80000000`), alignment/zero, and
access-enable bits.  A wrong value is `REFUSED_SPI_BAR_INVALID` or
`REFUSED_SPI_CONTROLLER_DISABLED`, never a cycle.

The one deliberate extra step is AMD: the `1002:4385` SMBus companion at
`0:14.0` is checked for the GPIO straps flashrom checks (config `0xAB` bits
7:6, `0x83` bit 7, `0xA7` bit 6) and for `SpiAccessMacRomEn` /
`SpiHostAccessRomEn`.  If any says "not SPI", the reader refuses without
touching the controller.  **[proved from flashrom]**

---

## 4. Size probing and the mock's result

No controller exposes a flash size that this code trusts.  The rule is the one
rung 0 has always used: read the 32 bytes ending at `Size-1`, check the
`AMIBIOSC` marker at `Size-0x16` (or the Award reset vector at `Size-16` with
`*MRB*` at `Size-11`), and only then read the full candidate.

| rung | candidates | why |
|---|---|---|
| 0 / 1 | 1, 2, 4, 8 MiB | the original ladder, unchanged |
| 2 / 3 | 512 KiB, 1, 2, 4 MiB | K8/K10 boards shipped 512 KiB parts; 8 MiB is not a K8/K10 part |

`Result.SizesTried` is a bit mask (bit 0 = 512 KiB ... bit 4 = 8 MiB) and
`Result.ProbeSize` is the winner, so the caller can log exactly what was tried.

**Mock results** (`tools/bios/vtx_rom_read_mock_test.c`, 115 checks):

| backend | mock image | result |
|---|---|---|
| rung 0 | 1 MiB | accepted at `0xFFF00000`, byte-identical, **0 register writes** |
| rung 1 | 1 MiB | accepted at 1 MiB on the first probe, 16 385 cycles, 49 155 register writes all inside `RCBA+0x3020..+0x3080`, **0 forbidden writes**, opcode from `OPMENU` slot 2 (reset table); a second case moves `0x03` to slot 5 and still succeeds |
| rung 2 | 1 MiB | 512 KiB probed and rejected by its marker, then 1 MiB accepted; 131 080 bus cycles (the 512 KiB probe + the 1 MiB probe + 131 072 data cycles); byte-identical; 0 writes outside the BAR; 0 32-bit writes to `SPI_Cntrl0`; opcode `0x03` only |
| rung 3 | 2 MiB | 512 KiB and 1 MiB probed and rejected, then 2 MiB accepted; 515 transactions (three probes + 512 four-KiB blocks); byte-identical; every write is the GPIO byte at `BAR+0x530`; first byte `0x03` only |

**Refusal paths proved by the mock** (each with its own status):

| case | status |
|---|---|
| unknown chipset (`1F.0=8086:2918`, `14.3=FFFF:FFFF`) | `REFUSED_NO_KNOWN_SPI_CHIPSET`, IDs in `Detail`, 0 writes |
| ICH7 `OPMENU` has no `0x03` | `REFUSED_SPI_CONTROLLER_DISABLED`, 0 writes |
| ICH7 `FCERR` | `REFUSED_SPI_ERROR` |
| ICH7 `SCIP` stuck | `REFUSED_SPI_TIMEOUT`, before any write |
| AMD access bits 22/23 clear | `REFUSED_SPI_CONTROLLER_DISABLED`, 0 writes |
| AMD `1002:4385` SMBus missing | `REFUSED_RUNG2_AMD_NO_SMBUS`, 0 writes |
| AMD SPI pins strapped to GPIO | `REFUSED_SPI_CONTROLLER_DISABLED`, 0 writes |
| AMD `SpiRomEnable=0` | `REFUSED_SPI_CONTROLLER_DISABLED`, 0 writes |
| AMD BAR `0xFFFFFFFF`/zero | `REFUSED_SPI_BAR_INVALID`, 0 writes |
| AMD `ExecuteOpCode` never clears | `REFUSED_SPI_TIMEOUT` |
| AMD FIFO pointer corruption | `REFUSED_SPI_ERROR` |
| AMD no marker at 512K/1M/2M/4M | `REFUSED_RUNG2_NO_IMAGE`, all four sizes listed |
| AMD FCH `0x790E` (SPI100) | `REFUSED_UNSUPPORTED_SPI_GENERATION`, 0 writes |
| nVidia ISA `0x8A` says LPC | `REFUSED_RUNG3_NV_LPC_BOOT`, 0 writes |
| nVidia SMBus device missing | `REFUSED_RUNG3_NV_NO_SMBUS`, 0 writes |
| nVidia SMBus ID not in the MCP list | `REFUSED_NO_KNOWN_SPI_CHIPSET`, ID in `Detail`, 0 writes |
| nVidia `GRANT` never arrives | `REFUSED_RUNG3_NV_NO_BUS_GRANT` |
| nVidia BAR zero | `REFUSED_SPI_BAR_INVALID`, 0 writes |
| nVidia no marker at 512K/1M/2M/4M | `REFUSED_RUNG3_NO_IMAGE`, all four sizes listed |
| buffer < 64 KiB | `REFUSED_BUFFER` |

---

## 5. What the emulator proves, and what it still cannot

**All three SPI rungs now run in Bochs.**  Patch `0009` models the ICH7
controller; patch `0010` adds an SB600/SB700-style AMD controller
(`0:14.3` + its `0:14.0` SMBus straps) and an MCP61-style nVidia SMBus/GPIO
bit-bang (`0:0a.0` ISA bridge + `0:0a.1` SMBus).  Each is opt-in
(`BX_ICH7_SPI`, `BX_AMD_SPI`, `BX_MCP_SPI`) and each has its own read-only
flash file (`BX_*_SPI_FLASH`) so the CPU can boot one image while the
controller reads another.

The acceptance is not "the mock passes".  It is the **unmodified**
`VtxReadRom()` compiled behind `VTX_ROM_READ_ENABLE`, running its own rung-0
ladder inside the guest and reaching the modelled controller:

| arm | reader result | flash sha256 | dump sha256 | cycles |
|---|---|---|---|---|
| ICH7 | rung 1, 1 MiB, `bar=0xfed1c000` | `41fc069c235ce57e0a0db6b6d20a81d828adb5e25baecaf65060015541defddf` | identical | 0x4001 |
| AMD SB700 | rung 2, 1 MiB, `bar=0xfec10000` | same | identical | 0x20004 |
| nVidia MCP61 | rung 3, 1 MiB, `bar=0xfebf0000` | same | identical | 0x101 |

Each arm also issues one program opcode before the ladder and asserts the model
refused it: ICH7 `spis=0x002e` (FCERR), AMD FIFO pointer `0x5` instead of the
read pointer `0x4`, MCP data `0x000000ff`.  The dump still hashes equal to the
flash, so the refusal did not modify the backing store.

**What that proves.**  The reader's register sequence, BAR arithmetic, size
probe, FIFO/bit-bang order and validation all execute against a controller
built from the same flashrom/coreboot sources - and the bytes that come out are
the backing image, not plausible garbage.  This is the class of wrong-offset or
wrong-opcode bug that a mock cannot catch when the mock and the reader share a
misreading.

**What it still does not prove.**

* **Silicon.**  A model is not a board.  The real SB700 may ignore a reserved
  bit, have a different FIFO history, or route the pins differently; the real
  MCP may be slower than the MMIO write rate the model allows.  The first
  execution on each board is still the experiment.
* **ROM Armor / IMC on AMD.**  The model has no SMBus-side protection state;
  a real board with ROM Armor active would refuse at the BAR, which the reader
  already treats as `REFUSED_SPI_BAR_INVALID`.
* **The nVidia GPIO routing.**  The model straps the five bits to SPI.  A real
  board that leaves them as GPIO would produce noise, and the reader would
  refuse on the marker - but the emulator cannot enumerate that case.
* **The SMM path.**  The reader deliberately does not use it (section 1 of
  `docs/ROM_SELF_ANALYSIS.md`); the model does not implement SMM either.
* **The actual flash parts.**  The model is a flat read-only array.  Real
  parts differ in read latency, wrap behaviour beyond the array, and status
  register protection.  A board with a 512 KiB part, a 2 MiB part or a part
  that returns `0xFF` past its end will exercise the size probe differently;
  the model has been run at 1 MiB only.

The code is still written to the board standard: every failure is a named
refusal, no speculative write, and no register touched that the read path does
not need.  The emulator removes the excuse "we cannot run it"; it does not
remove the need for the first hardware run.

---

## 6. Remaining risk on real hardware, per backend

### ICH7 (rung 1)

* **`OPMENU` is locked or different.**  We read it and refuse if `0x03` is
  absent; we never reprogram it.  If firmware locked the table but left `0x03`
  in it, the read works; if it removed `0x03`, we refuse.
* **SPI vs LPC strap.**  flashrom notes that ICH7 does not support SPI and LPC
  at the same time; when booted from LPC, `SCIP` never clears.  Our bounded
  `SCIP` poll turns that into `REFUSED_SPI_TIMEOUT` without any write.
* **RCBA/`SPIBAR` moved or disabled.**  `RCBA=0`, misaligned or below
  `0x80000000` refuses before a write.
* **`BIOS_CNTL.BLE`** is irrelevant to a read (it blocks writes); we never touch
  it.
* **The alias may be absent even when SPI works**, which is why rung 0 failing
  is normal and rung 1 follows.

### AMD SB (rung 2)

* **ROM Armor / IMC.**  `0xFFFFFFFF` at config `0xA0` is flashrom's ROM-Armor
  marker and refuses; a cleared `SpiHostAccessRomEn` refuses before a write.
  A board whose IMC holds the bus can still make the execute bit time out; that
  is a named refusal.
* **Fixed SMBus location.**  The reader assumes the `1002:4385` companion is
  `0:14.0`; flashrom searches for it by ID.  That location is the SB600/SB700
  family's, but a board that moved it would be refused as
  `REFUSED_RUNG2_AMD_NO_SMBUS` rather than mis-driven.
* **`SpiRomEnable` and pin straps.**  Strictly checked; flashrom only logs
  `SpiRomEnable`, so a board where flashrom would proceed with it clear is
  refused here.  That is intentional: the RRG says the interface is disabled.
* **8-byte FIFO ring.**  The largest uncertainty is the ring wrap for an
  8-byte read and the pointer checks.  The sequence is flashrom's, and the mock
  models the ring, but only silicon proves the pointer semantics on a given
  SB600 vs SB700.
* **Speed.**  1 MiB is 131 072 cycles, each with several byte MMIO accesses.
  Expect seconds, not milliseconds; there is no progress callback.
* **State left behind.**  The reader leaves the controller's opcode/count/FIFO
  pointer at the end of a read.  These are cycle registers, not protection
  settings; the next user (firmware or OS) reprograms them.  No protection bit
  is touched, so nothing needs restoring.

### nVidia MCP (rung 3)

* **Timing.**  flashrom uses `half_period = 0`, i.e. the MMIO write latency is
  the clock.  On a DXE runtime path with posted writes this may be too fast for
  a slow flash part; the read would return garbage and the marker would refuse.
  A conservative delay would be the first thing to add if the board refuses.
* **Bus arbitration.**  The REQUEST/GRANT handshake is the only protection
  against the chipset/PSP using the same pins; a missing grant refuses.  If
  firmware leaves `GRANT` stuck, the request times out.
* **Bus-0 only.**  The ISA bridge and the SMBus device are scanned on PCI bus 0
  only (flashrom scans the whole PCI tree).  On the K8/K10 boards both are on
  bus 0; a device behind a bridge would be refused as `REFUSED_RUNG3_NV_NO_SMBUS`
  or `REFUSED_NO_KNOWN_SPI_CHIPSET`, not driven.
* **GPIO function.**  The five bits are only SPI if the chipset strapped them
  that way; the ISA `0x8A` check catches the LPC case but not a board that
  routes them elsewhere.  A wrong routing produces `0xFF`/noise, hence the
  marker refusal.
* **No error status.**  There is no `FCERR` equivalent: a bad transaction is
  only detected at the marker.  A wrong address inside a valid image could
  produce a plausible-looking block if the marker happens to be right; the
  full `VtxRomAnalyse` gate in the caller is the second line of defence.
* **Performance.**  A 2 MiB read is ~33.6 million GPIO writes in the mock
  (three writes per bit plus overhead).  On hardware this is seconds to tens of
  seconds; the ladder is only entered when the alias is unavailable.

### Common

* A wrong size whose top 32 bytes happen to contain `AMIBIOSC` or the Award
  reset-vector pattern is accepted by the probe and rejected later by the full
  analyser.  The reader never claims more than "this candidate has the marker";
  the caller's structural gate is what turns it into an answer.
* No ROM is committed, and the test never reads the OS credential store.

---

## 7. Artefacts

| file | what |
|---|---|
| `hw/bios/vtx_rom_read.c/.h` | the four-rung reader, read-only |
| `tools/bios/vtx_rom_read_mock_test.c` | four synthetic platforms and the refusal matrix |
| `tools/bios/test_vtx_analyser.py` | builds and runs it with the analyser's suite |
| `hw/bochs/patches/0009-ich7-spi-flash-controller.patch` | the ICH7 model |
| `hw/bochs/patches/0010-amd-sb-nvidia-mcp-spi.patch` | the AMD SB and nVidia MCP models |
| `hw/bochs/spi_probe.py` | the four Bochs arms (`raw`, `reader`, `reader-amd`, `reader-nv`) |
| `hw/bochs/vtx_probe_adapter.c` | the injected platform, including the one-shot program-opcode refusal probe |
| `docs/SPI_ROM_BACKENDS.md` | this document |

Run locally:

```
python tools/bios/test_vtx_analyser.py

# against a Bochs built from hw/bochs/patches (see hw/bochs/README.md):
python hw/bochs/spi_probe.py --mode reader     --bochs ... --bios ... --vgarom ... --out-dir rig/spi/reader
python hw/bochs/spi_probe.py --mode reader-amd --bochs ... --bios ... --vgarom ... --out-dir rig/spi/amd
python hw/bochs/spi_probe.py --mode reader-nv  --bochs ... --bios ... --vgarom ... --out-dir rig/spi/nv
```

The mock suite prints `PASS` and `794 checks, 0 failure(s)` on this branch (the
real-ROM matrix is skipped because the ROMs are not committed).  Each Bochs
reader arm prints `PASS` and leaves `RESULT_vtx_reader.json` with the flash and
dump SHA-256; the three must be equal, and the arm also asserts the
program-opcode refusal (section 5).

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-09 | f4a740d | docs: the three SPI rungs are now exercised in Bochs, not board-only |
| 2026-12-09 | d03e50b | feat(bios): AMD SB and nVidia MCP SPI read backends, and Bochs models |
