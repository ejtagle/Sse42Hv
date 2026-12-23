# The first real-hardware run: what to flash, how to capture it, and the order to test in

This is the operator runbook for the target board, **ASUS P5G41T-M LX, G41 +
ICH7, Core 2 Duo E7500, AMI legacy BIOS** (`README.md` §5, §6; `AGENTS.md` §2).
It is a document, not a change: no firmware, FV, patch or release asset is
modified by it, and nothing in it is a claim that a feature works.

Everything below is read from the code, the committed logs, or a published
release asset.  Where the answer genuinely only exists once the machine runs,
the text says **"record whatever appears"** instead of printing a plausible
value.  The distinction the project uses for evidence is used here unchanged
(`README.md` §8, `docs/FEATURE_COVERAGE.md`):

| class | meaning |
|---|---|
| **recorded board result** | a quoted screen or measurement in a committed document |
| **† board-observed** | seen in a session, **no committed capture and no log** |
| **proved in Bochs** | an emulated run with committed evidence; names the model |

**The rule this whole document exists to satisfy: without a log, a board
observation stays `†`.**  The board's two most important facts today - the
VT-x launch and the Windows-logo freeze - are `†` for exactly that reason
(`README.md` §8, "Not verified").  A photograph is a capture; a serial file is
a capture; "it hung at the logo" is not.

The release carries the release identity on the 80x25 menu and the `[S]` page,
and the shipped driver log prints the one-shot milestone lines (the backend
gate, the KAT summary, the VMX/launch boundary and the S3 arm/entry lines);
COM1 is explicitly **not** a capture target in a shipped build.  The loader and
the DUET firmware volume are unchanged (the boot manager and the driver are
separate files on the FAT32 partition, not part of the FV); section 1.4 holds
byte for byte.

Use the `latest` release page and its own `.sha256` / `bootusb_layout.json` for
the current release values; the previous release's worked example is kept in
the provenance section at the end of this document.

---

## 0. The board, and what is and is not proved on it

| | |
|---|---|
| backend the gate selects | **Intel VT-x**.  `ShouldRunHere()` reads the CPUID vendor string; `GenuineIntel` -> VT-x, `AuthenticAMD` -> SVM (`hw/platform/Sse42HvBackend.h`, `hw/platform/DxeMain.c`).  Both back-ends are in the image; the SVM entry counter stays 0 here. |
| proved on the board | driver entry, the KAT gate, a VT-x launch attempt (`†`), the `[D]`/`[U]` screens (`†`), the INT13 volume read (recorded, `docs/INT13_BOARD_PROBE.md` §1-§2), native USB `[U]` mounting a stick and listing its entries (`†`), a UEFI memtest86 payload booting from the menu (`†`) |
| never run on the board | a completed OS boot, `[A]` install, S3, a CMOS write, an `rdmsr` confirmation, a real flash read |
| the unsolved symptom | the Windows logo freezes **after the loader hands off** (`†`, no capture), also with the WinPE 25H2 stick mounted through native USB and the hypervisor active |
| **not a reproducer** | the emulator now reaches the Windows console (`README.md` §8, WinPE 25H2 at `X:\Windows\System32>`), so the board's freeze does **not** reproduce in Bochs.  The difference is in the firmware/chipset layer or above, not in the emulated model. |

A defect in `hw/svm/**` cannot explain a symptom on this board: the gate never
selects that path here (`AGENTS.md` §2).  The same is true of anything the
release notes say about AMD-V.

---

## 1. What to flash, and how to verify it before flashing

### 1.1 The published release

**Use the `latest` release.**  Its menu and `[S]` page carry the version/build id
and its COM2 log carries the milestone lines.  Read the image hash from the
release page's `Sse42Hv_BootUSB.img.sha256` asset, not from this document: the
image, driver and menu hashes change with every release commit.
The previous release's worked example of every release field is in the
provenance section at the end of this document.

**The image contains exactly four files** (`hw/release/README.md` "What the
image is"; `hw/release/verify_bootusb.py` fails on anything else):

| file on the stick | bytes | sha256 |
|---|---|---|
| `\EFILDR20` | 495,616 | `3e01a64b66acfa80da053e51569fdd211b1a9d3a68958db0482ae3637a516dd6` - **unchanged pin**, `hw/blobs/SHA256SUMS` |
| `\EFIVAR.BIN` | 16,384 | in the release's `bootusb_layout.json` |
| `\Sse42HvDxe.efi` | release-specific | in the release's `bootusb_layout.json` - changes with the driver |
| `\EFI\BOOT\BOOTX64.EFI` | release-specific | in the release's `bootusb_layout.json` - changes with the menu |

The current release's own `bootusb_layout.json` is the authoritative per-file
manifest; section 1.3's verifier checks the image against it.  `\EFILDR20` and
the DUET FV inside it are the one pair that must **not** change (1.4): the boot
manager and the driver are two separate files on the FAT32 partition, not part
of the firmware volume.

There is no Microsoft file, no `BOOT.WIM`, no BCD and no third-party loader in
it (`hw/release/README.md` "Licence").  The OS you intend to boot is **your
own**, on your own disk.

### 1.2 Verify the download

The plain image and its `.sha256`:

```powershell
# Windows
Get-FileHash .\Sse42Hv_BootUSB.img -Algorithm SHA256     # == the .sha256 asset
certutil -hashfile .\Sse42Hv_BootUSB.img SHA256
```

```sh
# Linux / macOS
sha256sum -c Sse42Hv_BootUSB.img.sha256
```

If you downloaded an archive, verify the archive **first**, then decompress and
verify the image, and require the decompressed bytes to hash to the image value
(this is the same round trip the release gate runs - `hw/release/README.md`
"Publishing"):

```sh
sha256sum -c Sse42Hv_BootUSB.img.xz.sha256      # the archive file itself
xz -dk Sse42Hv_BootUSB.img.xz
sha256sum -c Sse42Hv_BootUSB.img.sha256          # the bytes that go to the stick

# or, without a 257 MiB file on disk:
xz -dc Sse42Hv_BootUSB.img.xz | sha256sum        # == the image hash in the .sha256 asset
```

```powershell
Expand-Archive Sse42Hv_BootUSB.img.zip -DestinationPath .
Get-FileHash .\Sse42Hv_BootUSB.img -Algorithm SHA256
```

### 1.3 Verify the image structure (catches a truncated or re-packed file)

With the repository at hand, the independent verifier re-parses the image and
compares every file's sha256 with the release's own manifest:

```powershell
python hw\release\verify_bootusb.py Sse42Hv_BootUSB.img --layout bootusb_layout.json
```

`bootusb_layout.json` is published **with the release** (2,597 B).  The verifier
checks the MBR signature and its one active type-`0x0C` partition, the FAT32
BPB (65,525 clusters, 4 KiB), both FATs, the 16 KiB contiguous `\EFIVAR.BIN`,
and the four files' sizes and hashes (`hw/release/verify_bootusb.py`).  A
257 MiB file that is a *local* build will not match the published manifest even
if it boots.

### 1.4 Verify the stick's contents after writing (the pins)

Writing the image is only half the check; the point is to confirm the stick
carries the **published** firmware, not a local build.  Mount the FAT32
partition and hash the four files (section 1.1 table).  Two pins matter most,
and both are **unchanged** across releases: the boot manager and the
driver are separate files on the FAT32 partition, so changing them does not
rebuild the DUET firmware volume.  These pins are how you prove that.

* **`\EFILDR20` = 495,616 B,
  `3E01A64B66ACFA80DA053E51569FDD211B1A9D3A68958DB0482AE3637A516DD6`** -
  the pinned loader in `hw/blobs/SHA256SUMS`.  `mk_bootusb.py` refuses to build
  with any other file.
* **the firmware volume inside it =
  `7E12BCDEAEDCAFDE28C03C6742977CEF4CEBD75F45D361656B8D2B7C9D6329EF`** - the
  pinned `hw/blobs/duet/fv/DUETEFIMAINFV.Fv` (1,048,576 B).  `Efildr20` is not
  a volume in the clear: it carries one LZMA-alone stream, and decompressing it
  yields 1,050,944 bytes whose **first 1,048,576** are the FV byte-for-byte.
  This is a **recorded measurement, not an automated gate**
  (`docs/INT13_BOARD_PROBE.md` §1), so checking it once here is worthwhile:

```python
# python 3: extract the stream from EFILDR20 and hash the FV
import lzma, hashlib
d = open("EFILDR20", "rb").read()
hdr = bytes([0x5D, 0, 0, 0, 1]) + (0x100000).to_bytes(8, "little")
i = d.find(hdr)
assert i >= 0, "no LZMA stream with props 0x5D and a 16 MiB dictionary"
out = lzma.decompress(d[i:], format=lzma.FORMAT_ALONE)
print(len(out), hashlib.sha256(out[:0x100000]).hexdigest().upper())
# 1050944 7E12BCDEAEDCAFDE28C03C6742977CEF4CEBD75F45D361656B8D2B7C9D6329EF
```

### 1.5 Write mode

**Raw / DD, never a file copy.**  Rufus: *Device* = the stick, *Boot selection*
= the `.img` (or the `.zip`/`.xz`, which Rufus decompresses in DD mode), and if
it offers ISO mode choose **DD**.  Linux/macOS:

```sh
sudo dd if=Sse42Hv_BootUSB.img of=/dev/sdX bs=4M conv=fsync
```

The image has its own MBR and partition table.  A stick that was only formatted
and then had the files copied onto it will not boot.  Minimum stick 2 GiB
(`README.md` §5); the FAT32 floor is why the image is 257 MiB
(`hw/release/README.md` "Size").

### 1.6 Two things about the stick that are easy to get wrong

* **The stick is not read-only.**  DUET flushes its NV variables back into
  `\EFIVAR.BIN` during boot - measured on the release probe as 2,213 bytes
  rewritten inside the partition (`hw/release/README.md` "Publishing"), which is
  exactly why the CI boots a copy.  The `[C]` settings screen writes
  `\SSE42HV\BOOTMENU.CFG`, and `[V]` writes `\SSE42HV\CMOS_*.BIN` and
  `\SSE42HV\VTX_ATTEMPT.TXT` (`Sse42HvBootMenu.c:12963-12990`, `:13039-13068`).
  **Hash the stick before the first boot**, not after; after a boot its sha256
  will no longer be the published one, and that is normal.
* **Do not keep a second stick with the same image plugged in.**  The menu
  deduplicates *the same medium seen twice* by EDD device path; two physical
  sticks are two media and produce two entries (`Sse42HvBootMenu.c:288-323`).

---

## 2. The capture rig

### 2.1 Which UART each writer uses - read from the code, not assumed

| writer | port | programmed by | frame |
|---|---|---|---|
| **the driver** (all `DEBUG()` output, the banner mirror, `exit-summary`, the refusal lines, the S3 lines) | **COM2, I/O port `0x2F8`** | the driver itself, on first use | **115200, 8N1, no flow control** |
| **the boot manager** (`SSE42HV-BOOTMENU:` / `SSE42HV-INSTALL:` rows) | **COM1, I/O port `0x3F8`** | **not programmed in a shipped build**, and **not a capture target**: it writes a best-effort mirror at whatever frame the firmware or the add-on card left | unknown; the screen is the record |

The driver's numbers come from:

* `Sse42HvDxe.dsc:76` - `PcdSerialRegisterBase|0x2F8` (the comment says COM2, and
  that COM1 belongs to the guest);
* `PcdSerialBaudRate` is **not** set in `Sse42HvDxe.dsc`, so it takes
  `MdeModulePkg.dec`'s default **115200** (`edk2/MdeModulePkg/MdeModulePkg.dec:1410`);
  `PcdSerialClockRate` is likewise the 1,843,200 default (`:1873`), giving
  divisor `1843200/(16*115200) = 1`;
* `Sse42HvSerialLib/Sse42HvSerialLib.c:356-406` - divisor latches, then
  `LCR = 0x03` (8 data bits, no parity, one stop bit, DLAB cleared), FIFOs
  enabled and cleared, `MCR = 0x03` (DTR and RTS asserted).  There is no
  hardware or software flow control anywhere, and nothing in the driver reads
  input from the port (`SerialPortRead`/`SerialPortPoll` exist only as the
  library interface; no caller uses them);
* the build forces the switch that makes the log real:
  `.github/scripts/build-profiles.ps1:245,249` set
  `PcdSse42HvSerialLog|TRUE` and `PcdSse42HvDebugTransport|0` (the 16550, not
  the Bochs memory ring) for **every** profile, including `prod`.  Without that
  line the library returns before touching `0x2F8`
  (`Sse42HvSerialLib.c:327-331`) - the "hardware profile" of `tools/build_hw.ps1`
  does exactly that, but that is not the released image.

**What this means for the rig:** the driver does **fixed port I/O at `0x2F8`**.
A USB-to-serial dongle cannot work (it is not a UART at that I/O port), and a
PCI/PCIe card whose UARTs are not mapped to the legacy addresses cannot work
either.  You need a 16550-compatible UART decoding `0x2F8`.  A UART at `0x3F8`
is optional and is **not** relied on: the shipped boot manager does not program
it, so a COM1 capture may be unreadable depending on what the card/BIOS left in
the UART.  The menu's own results are on the screen; the driver's COM2 log is
the machine-readable capture that matters.

### 2.2 What to plug in

The board is documented as having **no serial ports** (`README.md` §5;
`docs/FEATURE_COVERAGE.md` "Hardware-only").  So the capture is an add-on, and
it must be checked before the board session:

1. **First choice: the on-board COM2 header.**  Many G41 boards have a 10-pin
   COM header on the PCB even with no bracket fitted.  Check the board manual /
   silkscreen; if it exists, the Super I/O already owns `0x3F8`/`0x2F8`.
2. **Otherwise: a "DOS-compatible" PCI/PCIe serial card with its port at
   `0x2F8` (COM2)**.  A one-port card is enough; a two-port card is fine but the
   second port is not needed.  If the card has base-address jumpers, set them;
   if the BIOS setup has a "Serial Port 1/2" item, enable the port and leave the
   address at the default.
3. **Verify the mapping on another machine before the bench**: the port you
   will capture must appear at `0x2F8` (Windows Device Manager -> the port's
   *Resources* tab; Linux `cat /proc/ioports | grep -E '02f8'`).  A card that
   only appears at, say, `0xC000` will produce **nothing** on the board, and
   that failure looks exactly like a dead driver.  A port at `0x3F8` is not
   required and is not a capture target.
4. **Cable**: a null-modem cable between the card's DB9 and the capture PC (both
   are DTE; a straight-through cable gives nothing readable).  Capture **COM2**
   and photograph the screens; do not plan a COM1 capture - in a shipped build
   its baud is whatever the firmware/card left behind.
5. A **PS/2 or USB keyboard** (the menu needs arrow keys and letters) and a
   **monitor** on the board's VGA/DVI output.

### 2.3 Terminal settings

| setting | value |
|---|---|
| speed | **115200** |
| data / parity / stop | **8 / none / 1** |
| flow control | **none** (no RTS/CTS, no XON/XOFF) |
| line endings | the driver writes the `DEBUG()` string byte for byte, so its lines end in a **bare `\n`**; the menu emits `\r\n`.  Turn on the terminal's **LF -> CR+LF translation** for a readable live screen (PuTTY and Tera Term both have it); the captured file is correct either way (bare LF is fine in an editor) |
| local echo | off |

### 2.4 Keeping the log - the part that turns `†` into evidence

1. Open the terminal program (PuTTY, Tera Term, minicom, `screen`) on the
   capture PC, select the right COM port, set 2.3, and **turn logging on to a
   file with timestamps if the program supports it**.
2. **Start the capture before you press the power button**, and do not stop it
   until the machine is off or you have decided the stage is over.  The
   interesting line is usually the last one before a hang; a capture started
   after the menu appeared has already lost it.
3. **One file per stage**, named for the stage, e.g.
   `hwrun-01-diag-com2.log`, `hwrun-04-osboot-com2.log`.  Keep them next to the
   photographs.
4. **Expect the COM2 log to start late**: the driver only initialises the UART
   when it first prints, so the first line on COM2 is the driver banner.  The
   boot manager's COM1 mirror starts earlier, but it is not a capture target
   and its frame is unknown (2.1); the screen carries the same menu rows.
5. If COM2 produces **nothing at all**, that is itself a result: check the port
   address and the BIOS enable, not the driver.  The writer gives up after 8
   consecutive timed-out bytes (`TX_TIMEOUT_LIMIT`, `Sse42HvSerialLib.c:93`) and
   never blocks the machine.

The first line you should see on COM2 is the driver banner, and it carries the
release identity (`hw/platform/Sse42HvPanic.c:476-545`, `DEBUG_ERROR`):

```
[Sse42Hv] banner: Sse42HvDxe - software-emulated SSE4.2/POPCNT/XSAVE for Intel Core 2 | Version 0.59 build <commit> | Copyright (c) 2026 Eduardo Jose Tagle | https://ko-fi.com/ejtagle
```

**Expected build id: the short commit of the release you downloaded** (the
release tag ends in it; e.g. `...-<commit>`).  The same `Version 0.59 build
<commit>` line is now on the **80x25 menu's top row** and on the **`[S]` page**,
so a boot with no COM2 capture still shows the identity on the screen.  If the
three disagree, the stick is not that release - stop and re-verify section 1.

### 2.5 What to photograph, and at which screen

Photograph the **whole screen including the footer rows**; a cropped shot has
lost the verdict before.

| # | screen | why |
|---|---|---|
| 1 | the boot menu page (80x25 text on this board, unless a VBE mode comes up) | **row 0: `Version 0.59 build <commit>`** (the board's own release identity), the status block (`hypervisor: ACTIVE ...` / `NOT ACTIVE - <cause>`), CPU count, `S3: armed/absent`, the volume table, the key rows |
| 2..N | **every `[D]` page** - the header says `page n of N`; page through with any key | the read-only record (section 3.1) |
| N+1 | the `[V]` screen if it offers something | the derived bit and the PLAN lines |
| N+2 | the `[A]` disk table and the `I` confirmation screen | the read-only table, then the exact byte ranges before the write |
| N+3 | the freeze, if it freezes | the last thing on the screen, and the last serial line, are the pair that names the stage |
| N+4 | the panic screen, if it paints | it names the POST code and the failing check |

---

## 3. The staged sequence

Ordered so the cheapest, least destructive evidence comes first and every later
stage is interpreted against it.

### Stage 0 - bench pre-flight (before the first boot)

| do | why |
|---|---|
| Set the BIOS: **Intel Virtualization Technology = Enabled**; **Legacy USB Support = Enabled**; USB boot = enabled; boot order = the USB stick first; **EHCI Hand-off = Enabled** (the `[U]` stage needs it, `docs/USB_DIAG_BOARD.md` "BIOS toggles") | without VT-x the menu refuses by name; without legacy USB the stick is not a BIOS drive at all |
| Prepare a **scratch disk**: GPT, one FAT32 ESP, protective-MBR code area all zeroes (a stock `diskpart` GPT disk with an ESP is the normal case), 512-byte logical sectors | `[A]` writes stage 1 into the MBR code area and refuses a foreign boot manager there (`hw/install/README.md`; `Sse42HvInstall.c:2543-2545`).  It cannot create a partition table |
| Put the OS boot loader you mean to boot on that disk, or on a second disk (`\EFI\BOOT\BOOTX64.EFI` or `\EFI\Microsoft\Boot\bootmgfw.efi`) | the release image has no OS in it; the menu lists loaders it finds on the machine's volumes |
| Connect the serial rig, the keyboard and the monitor; start the capture | nothing above is evidence without it |

### Stage 1 - `[D]` diagnostics first (no OS, read-only)

Why first: it needs no OS, no disk and no `[U]`; it is explicitly usable while
the hypervisor is **not** active; and on this board it is the only channel that
carries the driver's refusal sentence (`Sse42HvBootMenu.c:6185-6196`,
`:11314-11427`).  Nothing on it writes: CPUID, a guarded `rdmsr 0x3A`, the
handle database, block reads, a CMOS read - no flash, no disk write, no CMOS
write.  (The flash/ROM read happens only when the driver is *not* active and
the feature is locked off, `Sse42HvBootMenu.c:12807-12824`.)

**Do:** at the menu press `D`.  The screen header reads
`Sse42Hv DIAGNOSTICS  page n of N  -  read-only`.  Page with **any key**,
`Esc` returns.

**The content is one line list, built in this order and packed into
`N = ceil(lines/21)` pages** (`MENU_DIAG_PAGE_ROWS 21`,
`Sse42HvBootMenu.c:400`, `:11355`).  The project calls the five content blocks
"verdict, NVRAM, media, INT13, USB" (`docs/FEATURE_COVERAGE.md`, "`[D]` is
three pages"); the list below splits them where a reader needs the fields:

| block | what it shows | what to record |
|---|---|---|
| 1. verdict and refusal | `VERDICT: hypervisor ACTIVE ...` **or** `REFUSED by the driver: <stage>` + the driver's own `Detail` sentence + `check n of m, k failed` + `v0..v3` | the verdict line verbatim; if refused, the stage name and the sentence |
| 1b. cause / action | `cause: ...`, two `ACTION:` lines; for `msr-locked` it names the AMI setup item `0x1557` and CMOS bit 7 of `0xAA` | the cause word |
| 2. CPU | `CPU: family f model 0xm stepping 0xs`, `brand: ...` | **expect family 6 model 0x17** (E7500, Wolfdale - `README.md` §6); record the brand string |
| 3. CPUID | `host CPUID.1:ECX=0x........` + the bit names, `host CPUID.1:EDX=...`, `guest CPUID.1:ECX=` (published by the driver, or "not published yet"), and the `guest policy` names | **expect `0x0408e3bd`** - the board's recorded host word; a different value means a different CPU or image |
| 4. MSR | `MSR 3Ah=0x... LOCK= SMX-in= SMX-out=` + the decoded sentence | **expected `LOCK=1 ... SMX-out=1`** (0x5); record the raw value |
| 5. NVRAM | `VIRTUALIZATION NVRAM (the [V] flow)`, `decision: <name> (<code>)`, and, when there is a target, `derived: CMOS 0x.. bit n mask 0x..` | the decision name (section 3.3 predicts it) |
| 6. driver | `driver: <status> 0x.. stage=<stage>` and the reason | status and stage |
| 7. media summary | `media: EFI_BLOCK_IO=.. SimpleFileSystem=.. opened=.. entries=..`, `fallback: ...` | the four counts |
| 8. MEDIA page | the `DECISION` rules, `EFI_BLOCK_IO handles`/`SimpleFileSystem handles`, `volumes opened`/`menu entries`/`FAT32`/`FAT16`, then `VOLDIAG: BlockIo=.. DiskIo=.. SimpleFs=.. Partition=.. opened=.. rejected=..`, `VOLDIAG: blockio int13=.. usb=.. ata=.. other=..  PciIo=..`, `VOLDIAG: 1d fn0-7=........  (raw bus 0 dev 1d; P=present)`, one `sfs%d` row per file-system handle, then `BLOCKS n live of m EFI_BLOCK_IO handles`, two lines per block (`blkNN/MM <size>B last=.. id=.. mbr=.. pt=.. same=..` and `ro= rm= mp= sfs= lp= dio= s0=XXXXXXXX <producer>`), then one `volB.P FAT32 "label" <MiB> esp= efi= boot= load=` row per volume, then `verdict:` | **the production reality:** `int13>0`, `usb=0`, `ata=0`; `1d fn0-7=PPPP---P` is the board's recorded mask (4 UHCI + EHCI); `PciIo=` counts every `PciIo` handle and is **not** expected to be a small fixed number - record it; one block row per BIOS drive number and `same=none` (there is no native view on this image); `s0=` is the first four bytes of sector 0 and should be the MBR's |
| 9. BIOS INT13 | `BIOS INT13 - live per-drive probe (read-only: LBA 0 reads, no writes)`, one row per drive the INT13 driver published (`d%02x t%02x e%x.%x[ x] n=.. b=.. g../.. r=../.. 55AA55AA`), then `readable before reset: d..` and `readable after reset: ...` | the drive number (recorded for the first time if the photo lands), the EDD version, `n=`/`b=`, the sector-0 bytes |
| 10. USB | `USB CONTROLLERS - PCI config reads only, nothing bound`, one row per controller (`<n> VVVV:DDDD UHCI/OHCI/EHCI XHCI bb:dd.f bar=0x........`), `USBLEGSUP@xx=... BIOS-owned=.. OS-owned=..`, `USBLEGCTLSTS=...`, `USBLEGKEY@0xC0=...` | **expect five controllers** (the `PPPP---P` mask); the `BIOS-owned`/`OS-owned` bits are the state `[U]` will change |

**Two code facts that will otherwise surprise you:**

* `readable after reset:` reads **`not run`** in a shipped build.  The
  reset/re-enumeration half is compiled in only for the test build
  (`-DSSE42HV_BOOTMENU_INT13_PROBE=1`, `Sse42HvInt13Probe.c:95-106`,
  `:946-951`).  A `RE-ENUMERATED` line is not expected on the release image,
  whatever `docs/INT13_BOARD_PROBE.md` §7 asks you to look for.
* the probe covers **the drive numbers the INT13 driver published**, not the
  whole `0x00-0x03`/`0x80-0x8F` window (`Sse42HvInt13Probe.c:96-100`), so 1-3
  rows is normal and is not a truncated screen.

**Proves / falsifies:** whether the driver came up at all (and if not, its own
sentence); which CPU and firmware state the run is on; whether the media census
is the INT13-only world; and what the BIOS says about the stick's drive number.
**Record:** a photo of every page.  COM1 is not a capture target (2.1), so the
`diag screen begin pages=N lines=M` marker is not required evidence.

### Stage 2 - `[S]` support page

**Do:** `S` at the menu; any key pages, `Esc` returns.  The **first body line**
is `Version 0.59 build <commit>`, then the "Support the Project" text (intro,
e-waste sentence, Ko-fi URL, "Where do donations go?", two bullets), paginated
in the proportional face, or the same words in 80x25
(`Sse42HvBootText.c`, `Sse42HvBootMenu.c` `ShowSupport()`).

**What it proves:** that the menu application is alive and its text renderer
and pager work on this display - a cheap check before the stages that need the
rest of the UI - **and that this is the release it claims to be**:
the `[S]` page and the 80x25 menu's top row carry the same
`Version 0.59 build <commit>` line the graphics page and the COM2 banner carry,
from the same `Sse42HvVersion.h`/generated-build-id source.  Photographing the
`[S]` first page and the menu's top row is the text-only identity check; no
serial capture is needed for it.

### Stage 3 - `[V]` NVRAM / BIOS VT-x enable

`[V]` is the **fallback for one state only**: the feature is present but the
firmware has *locked* it off (`IA32_FEATURE_CONTROL.LOCK=1` and
`VMXON-outside-SMX=0` on Intel; `VM_CR.SVMDIS=1 LOCK=1` on AMD)
(`hw/release/bootmenu/Sse42HvVtxEnable.h:1-37`).  The decision tree is:

1. hypervisor active -> no action;
2. CPU has no hardware virtualization -> no action, say so;
3. feature present, firmware did not lock it -> no action: software can enable
   it and the driver does ("no BIOS change needed");
4. feature present, firmware locked it -> read the ROM, derive the one bit,
   verify the checksum, explain, confirm, write, **cold reset**, report after
   the reboot.

**On this board, expect case 1 or 3 - and therefore no write and no reboot.**
The driver already runs, which is only possible with VT-x usable, so the `[V]`
screen will most likely show, on its status row, one of the module's own
sentences (`VtxEnableDescribe()`, `hw/release/bootmenu/Sse42HvVtxEnable.c`):

| the `[D]` `decision:` name | the `[V]` sentence | what it means here |
|---|---|---|
| `HYPERVISOR_ACTIVE` | `The hypervisor is active - nothing to enable.` | the expected board case |
| `NOT_LOCKED` | `Virtualization is not locked off - no BIOS change is needed.` | the driver failed later, not on the lock |
| `ALREADY_ENABLED` | `The firmware already enabled virtualization - no BIOS change is needed.` | ditto; `[D]` names the driver's stage |
| `NO_CAPABILITY` | `This CPU has no hardware virtualization.` | would contradict the recorded board result - check the CPU |

That is a **result**: it proves the board does not need the NVRAM bit, and it
closes the `[V]` question for this machine without a write.

**If it does offer** (which would mean the driver refused with `msr-locked`
first), the screen reads
`Sse42Hv ENABLE VIRTUALIZATION - one NVRAM bit, verified`, then a `PLAN: byte
0x.. 0x.. -> 0x..` line, a checksum line and `dump first: \SSE42HV\CMOS_....BIN
(the recovery image)`, with `[Y] write and cold-reboot    [Esc] cancel (nothing
is written)` (`Sse42HvBootMenu.c:13332-13396`).

**A successful run then looks like:**

1. `[Y]`;
2. the log: `vtx-enable: WRITE byte 0x.. 0x..->0x.., sum ... (checksum verified)`,
   `read-back verified; writing the attempt marker and cold-resetting`,
   `COLD RESET now (a warm reset can leave the MSR as it was)`;
3. **the machine cold-resets by itself** - `gRT->ResetSystem(EfiResetCold)`
   (`:13291`).  Do not switch it off; let it come back;
4. the next boot reports one of (`VtxBootReport()`, `:13103-13127`):
   * `virtualization: the NVRAM change took effect - hypervisor ACTIVE` (the win);
   * `virtualization: the firmware reverted the change - this NVRAM does not accept it this way`;
   * `virtualization: the firmware cleared the bit and reloaded its defaults`;
   * `virtualization: written and checksummed; this boot reports <decision> - [D]`.

**Record:** a photo of the offer screen, the log lines, whether the reset
happened, and the next boot's report sentence.  **Proves:** whether the one
CMOS bit is honoured by this AMI BIOS - the first-ever board CMOS write.

**If the firmware refuses the reset** the screen says `Cold reset was refused by
the firmware - power-cycle to apply the change` (`:13293`): power-cycle, and
record that the reset service failed.

### Stage 4 - a real OS boot (the one that is actually unsolved)

**Do:** with the OS disk attached, let the menu list it, select it and press
`Enter`.  (The 10 s timeout also boots the first entry; prefer `Enter` so the
selection is the one you logged.)  Watch the COM2 log and the screen.

**Expected serial milestones on the shipped image**, in order - this is what a
good run looks like.  The shipped mask is **`0x80080000` = `DEBUG_ERROR |
DEBUG_EVENT`** (`Sse42HvDxe.dsc`, `hw/platform/Internal.h`): `ERROR` lines and
the bounded one-shot **milestone** lines print; generic `DEBUG_INFO`, `WARN`,
`VERBOSE` and the per-exit trace do **not**.  The Bochs release-image arm
asserts the milestone rows 3, 4, 6 and 9
(`.github/scripts/assert-bootmenu.ps1`).

| # | line (abbreviated) | meaning |
|---|---|---|
| 1 | `[Sse42Hv] banner: ... Version 0.59 build <commit> ...` | the driver loaded and its UART works |
| 2 | `[Sse42Hv] debug transport: serial (PcdSse42HvDebugTransport=0)` | the log is the 16550, not the ring |
| 3 | **`[Sse42Hv] backend: gate SELECTED=VMX VMX-entry-calls=... SVM-entry-calls=0 ...`** | **the runtime gate chose one backend (milestone)** - this is the attribution line `AGENTS.md` §2 tells you to use |
| 4 | **`[KAT] === Summary: N passed, 0 failed ===`** | **the whole KAT battery completed (milestone)**; a failure is `DEBUG_ERROR` and refuses the launch |
| 5 | `[Sse42Hv] KAT EFER fallback ...: PASS`, `MADT-REWRITE: ...` | the EFER KAT and the ACPI policy ran (`ERROR`) |
| 6 | **`[Sse42Hv] initialising VMX...`** | **the VMX setup begins (milestone)** |
| 7 | `[Sse42Hv] VMX: ...`, `fetch cache: ENABLED`, `TSC offsetting ARMED` | VMX root is set up (`ERROR`) |
| 8 | `[Sse42Hv] exit-summary why=ready-to-boot ...` | the pre-handoff arm (optional) |
| 9 | **`[Sse42Hv] launching BSP guest (VMLAUNCH, deferred)...`** | **the deferred launch is about to fire (milestone)** |
| 10 | **`[Sse42Hv] exit-summary why=ebs total=N ...`** | **the deferred VMLAUNCH fired inside the loader's `ExitBootServices`** |
| 11 | **`[Sse42Hv] MODE CR3w cpu0 rip=... cr3=... efer=...`** | **the guest is executing**; the first line is the loader switching page tables |
| 12 | `[Sse42Hv] IO exit #n: port=0xB004 ...` / `S3 IO: OUT 0xB004 ...` | the guest reached its ACPI PM1a accesses after the handoff |
| 13 | `[Sse42Hv] x2APIC capability: ...` | the platform profile the guest got |

**The freeze map - which last line means what:**

| last line you have | what it means | where the defect is |
|---|---|---|
| the banner, and **no** `backend:` line | the driver loaded but stopped before the CPU gate, **or** the console was taken away from it | driver bring-up, or the console/UART |
| `backend: gate SELECTED=...` but **no** `[KAT] === Summary` | the KAT battery did not complete (or the driver refused earlier) | the emulator/KAT gate; `[KAT] FAIL` is `ERROR` and names the check |
| `[KAT]` / `initialising VMX` / `VMX:` / `fetch cache` but **no** `exit-summary` | the loader never reached `ExitBootServices`, or the menu never started it | the firmware/loader chain **above** the hypervisor - the device, the loader, `LoadImage`/`StartImage` |
| `exit-summary why=ready-to-boot` but **never** `why=ebs` | the driver reached `ReadyToBoot`; the handoff call did not happen | the loader |
| `exit-summary why=ebs` but **no** `MODE CR3w` | VMLAUNCH was requested; the guest did not run far enough to switch page tables | the launch path (VM-entry/exit) |
| `MODE CR3w` lines, then silence | **the hypervisor handed off and the guest ran and stopped** - this is the Windows-logo class | guest/emulation or the platform the guest sees |
| `IO exit`/`S3 IO` on `0xB004` then silence | the guest got all the way into its ACPI sleep/PM code | later still |

**Record:** the COM2 log (this is the artefact that converts `†` into a
recorded result), a photo of the frozen screen, and the last `MODE CR3w` line's
`rip`/`cr3`/`efer` verbatim.

**Proves / falsifies:** with the `exit-summary why=ebs` line present the
deferred launch becomes board-recorded, not `†` - that alone is a new recorded
board result.
If the freeze lands after a `MODE CR3w` line, the defect is above the launch,
and the Windows-logo hypothesis can be narrowed with the last `rip`.  The
`backend: gate SELECTED=` line also settles the backend-attribution question
from the log itself, without inferring it from the CPU.

**Optional control:** `[O]` then `[Y]` boots the entry **natively** (no
hypervisor, no emulation) and logs that it is doing so
(`Sse42HvBootMenu.c:12365-12425`).  Linux would boot; Windows 11 cannot (it
needs SSE4.2/POPCNT).  Use it only to separate "the loader chain is broken" from
"the hypervisor broke it", and note in the log that the boot is not virtualized.

### Stage 5 - `[A]` install to a scratch disk (never the only disk)

**Do:** `A`.  The first thing on the screen is a **read-only** scan
(`InstallScan()`); its table is
`  #  disk                    table   ESP    stage1   files  verdict`
with `Up/Down` to select, and the keys
`[V] verify only   [I] install/repair   [U] uninstall   [R] re-walk   [Esc] back`
(`Sse42HvBootMenu.c:9034-9168`).

1. Select the **scratch disk** only.  A disk with no ESP, a FAT16 ESP, a
   non-512-byte block size, a BitLocker volume, a hybrid/dynamic/foreign table,
   or another boot manager in the MBR code area is refused with the reason on
   the row (`hw/install/README.md`; `Sse42HvInstall.c`).
2. Press `V` first: verify only, **no write**.  Record the verdict - `healthy`
   before you have installed would mean the disk already carries this chain.
3. Press `I`: the confirmation screen names the disk, the table, the ESP and
   **every byte range it will write**; type the word `INSTALL` and press Enter.
   `Esc` cancels; a wrong word is refused and you retype it
   (`InstallAskWord(L"INSTALL")`; the typed letters are upper-cased before the
   compare, so case does not matter).
4. It writes, in order, with a read-back of each step: the backup
   `\SSE42HV\backup\` (`sector0-33.bin` 17,408 B, `esp-vbr.bin` 512 B, the files
   it replaces), **446 B at LBA 0 bytes 0..445**, the ESP boot sector (512 B,
   `bs32` + this ESP's BPB with `BPB_HiddSec`), and four files (`\EFILDR20`,
   `\EFIVAR.BIN` created once, `\Sse42HvDxe.efi`, `\EFI\BOOT\BOOTX64.EFI`).  It
   never writes the partition table; bytes 446..511 are preserved and compared.
5. Success: the result screen reports `verified`, with `stage1`, `ESP boot
   sector`, the files written/unchanged and the backup; a re-scan then says
   `healthy`.
6. **Power off, remove the stick, boot the scratch disk alone.**  Expected
   chain: stage 1 -> ESP VBR -> `\EFILDR20` -> DUET -> this menu -> `driver
   ACTIVE - KAT passed` -> the OS entry.

**Caution on the letter `V`:** on the **menu** `[V]` is the NVRAM flow, but on
this **install screen** `V` is "verify only, no write".  Same letter, different
screen, different meaning.

**Record:** photos of the table and the confirmation screen, and the first boot
of the disk alone.  The menu also emits `SSE42HV-INSTALL:` rows on COM1, but
COM1 is not a capture target in a shipped build (2.1); the screen is the record.
**Proves:** the install path and this board's BIOS booting a GPT/ESP disk with
no stick.  **Does not prove:** a Windows-created ESP (the ESP here was prepared
by you, not by Windows setup) and any OS boot.

### Stage 6 - `[U]` native USB (the one-way door)

Do this **last but one**, and read the warning screen before pressing `Y`.

**Do:** record `[D]`'s media page first (the "before" photo).  Press `U`; the
confirmation screen says
`NATIVE USB - one-way door for this boot`, that it takes the USB controllers
from the BIOS and that **INT 13h USB reads stop at that moment**, and that
`Recovery is a REBOOT: POST restores the BIOS emulation. There is no runtime
undo.`  Press `Y` within 30 s (`Sse42HvBootMenu.c:11135-11169`).

**The menu emits these five `SSE42HV-BOOTMENU:` markers on its COM1 mirror**
(`Sse42HvBootMenu.c` `UsbNativeClaimAndRescan()`), but a shipped build does not
program COM1 and **COM1 is not a capture target** (2.1): treat them as
nice-to-have if a capture happens to be readable, not as required evidence.
The required record is on the screen:

```
SSE42HV-BOOTMENU: USB native begin - claiming the controllers; the BIOS USB emulation (and INT13 USB) stops now
SSE42HV-BOOTMENU: USB native claim status=<status> controllers=<n>
SSE42HV-BOOTMENU: USB connect-until-stable ok passes=<n> usbio=<n> blockio=<n>
SSE42HV-BOOTMENU: USB native result blocks <a>-><b> new_blocks=<n> volumes <c>-><d> entries=<e>
SSE42HV-BOOTMENU: USB native OK - native mass storage published <n> block(s), <n> volume(s)
```

```
SSE42HV-BOOTMENU: USB native begin - claiming the controllers; the BIOS USB emulation (and INT13 USB) stops now
SSE42HV-BOOTMENU: USB native claim status=<status> controllers=<n>
SSE42HV-BOOTMENU: USB connect-until-stable ok passes=<n> usbio=<n> blockio=<n>
SSE42HV-BOOTMENU: USB native result blocks <a>-><b> new_blocks=<n> volumes <c>-><d> entries=<e>
SSE42HV-BOOTMENU: USB native OK - native mass storage published <n> block(s), <n> volume(s)
```

or, on failure, `USB native FAILED - ...` followed by `Native USB found no
volume. REBOOT to restore the BIOS USB emulation.`

**The claim being tested:** the native stack publishes `BlockIo` -> `DiskIo` ->
`Partition` -> `SimpleFileSystem` and the menu lists a volume the BIOS did not
give it.  The board result: `[U]` mounts the stick - the volume is listed after
the claim, and a WinPE 25H2 stick swapped in is enumerated and its two bootable
entries appear (`†`, no capture).  The `BlockSize = 0` defect that had stopped
DiskIo from binding is fixed in the driver (`hw/duet/README.md` "The zero
`BlockSize` that stopped DiskIo from binding"); **this stage's board re-test of
that fix is done**.

**Then `[D]` again** (the "after" photo): the media page shows the new blocks,
the two-line rows per block, each `sfs%d` row, and the pre-`[U]` INT13 rows
marked `cached before [U]` because their handles are gone
(`Sse42HvBootMenu.c:10880-11058`).

**Then REBOOT - mandatory.**  Prove the BIOS path came back: the menu must
enumerate the stick again through INT13, the block count must be back to the
pre-`[U]` value, and `[D]` must show the INT13 rows **live**, not
`cached before [U]`.  Without that reboot the machine has no storage path to
the stick (`[U]` is one-way for the boot).

**Record:** both `[D]` photos, the message row (`Native USB active: N
volume(s)` or `Native USB found no volume`), the volume count before and after,
and the post-reboot census.  The five COM1 lines are a bonus if the port
happened to be readable; they are not required (2.1).

### Stage 7 - S3

**How it is triggered:** **only by the guest.**  The driver intercepts the S3
entry through the `SLP_TYP | SLP_EN` write to the FADT's `PM1a_CNT` port and
owns the FACS wake chain (`hw/s3/S3Resume.c`; `docs/S3_VTX_AP_RESUME.md`).  There
is **no key and no operator trigger** in the shipped image: the test-only
`PcdSse42HvTestTriggerS3` is `FALSE` in every shipped profile
(`.github/scripts/build-profiles.ps1:238`; `hw/s3/S3Resume.c:4537-4545`).  So S3
is exercised by **suspending from a running OS** - which is blocked behind
Stage 4.

The release built from this runbook's commit includes the S3-PI firmware-AP
park fix (`VmxArmS3FirmwareApHalt`, `hw/vmx/VmxExit.c`); that path is the PI
boot-script resume, not the legacy FACS wake chain this board's firmware takes
(`S3Resume.c` "legacy firmware, no PI S3 stack"), so it does not change what the
board will do.  It also carries the S3 milestone lines below at the shipped
milestone level, so they are on COM2 with no diagnostic build.

**What the machine must already show:** the menu's `S3: armed (ACPI rev N,
\_S3 present in the DSDT)` (or `refused or absent`), and the driver's
`[Sse42Hv] ReadyToBoot: S3 ARMED - suspend is offered and the hypervisor
re-arms during the firmware's resume` (a `DEBUG_ERROR` line, so it is on the
wire: `hw/platform/DxeMain.c:4419-4421`).  When the arm path runs, one of the
milestone lines is also on COM2:

```
[Sse42Hv] S3 ARMED (wake chain): no PI S3 stack, so the driver owns the FACS wake vector; ...
[Sse42Hv] S3 ARMED: dispatch hook at 0x... , park page 0x..., N AP slot(s), M CPU(s)
```

Expect also the `[Sse42Hv] S3 WARNING: ... no WAIT_FOR_SIPI activity state ...
multi-vCPU S3 resume is UNVALIDATED ...` line if `IA32_VMX_MISC` bit 8 is clear
(`hw/s3/S3Resume.c:3909-3915`) - record whether it appears.

**What must appear after the sleep request:** the guest's sleep write is
classified (`S3 IO: OUT 0x....` at `DEBUG_ERROR`), **`[Sse42Hv] S3 ENTRY:
parking N AP(s) before BSP teardown`** (milestone level, so it is on the wire),
the APs are parked, the BSP leaves VMX, the platform resets, and the wake path
re-enters the guest at its own stashed vector.  The visible proof is **the
machine resuming into the OS** and the driver's `S3 WAKE:` lines.  If it does
not resume, the last serial line is the evidence - and the screen state
(blank? reset? logo?) is the second.

**What this proves:** the first real-hardware S3 cycle on either backend.  Until
Stage 4 completes there is nothing to suspend, and the honest outcome of this
stage is "armed, not triggered".

---

## 4. Known failure signatures, and what each means

### 4.1 The frozen Windows logo

The loader hands off, the logo appears, and the machine stops.  This is the
current high-water mark and it is `†` - seen, never captured (`README.md` §8;
`docs/FEATURE_COVERAGE.md` D8/B3).

* **It is not an emulator reproducer.**  The emulator reaches the Windows
  console (`X:\Windows\System32>` on the OVMF rig, `README.md` §8), so nothing
  reproduces the freeze in Bochs.  A Bochs-green run does not say the board is
  fine, and a new Bochs fix cannot be claimed to address this.
* **A non-Windows payload boots from the same menu.**  A UEFI memtest86 stick
  launched through the menu (after `[U]`, the menu reporting the hypervisor
  active) booted normally.  Whether that exercises the deferred `VMLAUNCH`
  depends on the payload: the launch fires inside the selected loader's
  `ExitBootServices` (the driver wraps it).  Memtest86+ calls
  `ExitBootServices` unconditionally; PassMark's Memtest86 may stay in the
  UEFI environment (BSP native, APs parked) and never trigger it.  Confirm
  which image was used before reading this as a guest boot; with one that
  calls `ExitBootServices` it would show that a real payload runs on the board
  as a VMX guest.
* **What to do:** get the last COM2 milestone (stage 4's table).  A freeze
  **after** `exit-summary why=ebs` + `MODE CR3w` is a guest/emulation/platform
  symptom; a freeze **before** `exit-summary why=ebs` is above the hypervisor.
  That single distinction is worth more than any further Bochs arm.
* Do not treat the driver's on-screen banner and milestone block as a substitute
  for the log.  They exist *because* the board has no serial port
  (`hw/platform/Sse42HvPanic.c:455-466`), but the menu repaints the screen and
  the next boot stage overwrites it, so what survives as evidence is the
  capture, not the screen.

#### 4.1.1 The old "S3 disabled" image, tested: it is not the reproducer

A frozen logo **after** `exit-summary why=ebs` is not explained by `\_S3`
being absent.  Do not flash an "all features on" build expecting this to
change: S3 is unconditional in the current tree, the `PcdSse42HvS3Enable` /
`PcdSse42HvS3TestArm` PCDs are not in the tree or in the current tagged
images, and `S3ResumePrepare` does not gate on them.  An A/B run of two
firmwares that differed only in S3 arming - one disarmed with `\_S3` removed,
one armed with `\_S3` kept - reached byte-identical WinPE consoles; the run
details and the removed-tree provenance are in the provenance section at the
end of this document.

**What this means at the bench:**

* If the menu's status says `S3: armed (ACPI rev N, \_S3 present)`, the old
  condition is not present.  If it says `S3: refused or absent`, that is a
  different image, or ACPI tables the driver could not trust - record it, but
  this experiment says it is not by itself a reason Windows cannot boot.
* The guest's *sleep* support is a separate question: WinPE reports S3 is not
  available in its own power policy (`docs/WINPE_S3.md`), so no
  `SetSuspendState` reaches PM1a even with `\_S3` kept.  The freeze is not
  WinPE sleep.

**Instrument note.**  On this host the patched Bochs' `BX_TRACE` 1 Hz RIP
sampler crashes `bochs.exe` (`0xc0000005`, RVA `0x115f63`) under this guest at
25-250 s; the A/B runs used the VGA framebuffer capture with the RIP trace off,
and were stable to the console.  A Bochs crash is an instrument failure, never
a guest observation.

### 4.2 `[U]` mounts the stick

The board's recorded result: `[U]` mounts the USB stick - the volume is listed
after the claim, and a WinPE 25H2 stick swapped in is enumerated and lists its
two bootable entries.  That is the board re-test of the `BlockSize = 0` fix,
which the earlier board run (`blk 11 -> 13`, `part` unchanged, no
`SimpleFileSystem`) had exposed.

The chain, all stock EDK II (`hw/duet/README.md` "The zero `BlockSize`"): a
no-media LUN was published with `BlockSize = 0`; `DiskIoDxe` sizes its buffer
as `64 * BlockSize` (`DiskIo.c:185`), so `AllocateAlignedPages(0)` returns NULL
and `DiskIo.Start()` fails with `EFI_OUT_OF_RESOURCES`; `PartitionDxe` requires
`EFI_DISK_IO_PROTOCOL` on the same handle (`Partition.c:105`), so Partition
cannot bind; FAT cannot bind either.  The fix publishes the class default
(512 for direct access) while no capacity has been read.

**On the release image, look at the `[D]` row for the new block.**  Its two
lines are `blkNN/MM <n>B last=.. id=.. mbr=.. pt=.. same=..` and
`ro=.. rm=.. mp=.. sfs=.. lp=.. dio=.. s0=........ <producer>`; the
`BlockSize` is the `<n>B` on the first line.  A no-media LUN after the fix is
`512B`, `mp=0`, `dio=1`, `read: No Media`, `part=0` and no `SimpleFileSystem`.
A `0B` there means the image predates the fix - re-check section 1.  If the
size is sane and `dio=1` but no volume appears, the failure is further up the
stack (the mass-storage protocol/class, the partition table or FAT), not the
zero block size.

### 4.3 The AMD `VM_CR` refusal (not this board, but it is in the image)

On an `AuthenticAMD` part with **`VM_CR.SVMDIS=1` and `LOCK=1`**, the gate
refuses by name: only firmware can clear `SVMDIS`.  With `LOCK=0` the driver
clears it itself and reads both fields back (`README.md` §5; `Sse42HvVtxEnable.h`
"VM_CR = SVMDIS=1, LOCK=1").  This is **code-enforced but not measurable in
Bochs** (its SVM model never presents a locked `VM_CR`), which is why it is
listed here: on an AMD board it is a refusal, not a hang - `[D]` page 1 names
the stage and the two bits.  On the P5G41T-M LX the gate never reaches it.

### 4.4 x2APIC `HAL_INITIALIZATION_FAILED` (`0x5C`, component `"Iommu"`) - do not retry

Measured in ntoskrnl 25H2: native x2APIC makes the HAL require interrupt
remapping, `HalpIommuInitializeAll()` finds no IOMMU and
`HalpInitSystemHelper` bugchecks `0x5C` with component `"Iommu"`
(`Sse42HvDxe.dec:387-397`).  **The G41 has no VT-d/IOMMU**, so this is not
fixable on this board, and a retry only costs a boot.  The shipped image does
**not** force the x2APIC profile (`PcdSse42HvForceX2ApicPlatform` defaults
FALSE; only the opt-in `x2` build profile sets it TRUE).  If you see `0x5C` with
`"Iommu"`, the image you flashed is the `x2` profile, not the release - swap it.

### 4.5 `[U]` is a one-way door until reboot

After the claim the BIOS's SMM USB emulation is off and the INT13 path to the
stick is dead for that boot; the driver cannot undo it and the menu says so
(`Sse42HvBootMenu.c:11145-11157`, `11220-11222`).  Recovery is a **reboot**
(POST restores the SMM ownership); there is no runtime undo and no
`[U]`-then-`[R]` recovery.  After the reboot, prove the INT13 path is back
(stage 6).

### 4.6 A refused driver, in general

If `StartHypervisor()` fails, the menu keeps the page up and refuses to boot
anything: `DRIVER FAILED - ...` on the message row and `HYPERVISOR NOT ACTIVE -
press [D] for the facts` (`Sse42HvBootMenu.c:5980-6039`, `:13804-13813`).
`[D]` page 1 then carries the driver's own `REFUSED by the driver: <stage>` and
its sentence.  Only a deliberate `[O]` then `[Y]` boots natively.  Record the
stage name from `[D]` - it is the only place the sentence survives on this
board.

---

### 4.7 The menu's enumeration blocks the board

Board-observed: the graphical menu can take tens of seconds to appear (a long
wait after the firmware banner; about 30 s after a stick swap), and key presses
are ignored until the enumeration finishes.  The `scanning media` page is what
the menu paints while it runs.  The code times each stage (`time int13probe`,
`time hypervisor`, `time vtx-prepare`, `time acpi-scan`, `time splash`,
`time enumerate`, `time bypass-scan`, `time total-to-menu`), but those lines go
to COM1, which the board does not have; no stage number is recorded yet, so
the stage that owns the wait is not diagnosed.

## 5. Recovery and safety

### 5.1 What is destructive and what is not

| action | writes | recovery |
|---|---|---|
| `[D]`, `[S]`, `[R]`, `[Enter]`, `[O]`+`[Y]` | **nothing** (reads: CPUID, `rdmsr 0x3A`, handles, block reads, CMOS) | n/a |
| `[A]` -> scan, `V` (verify only) | **nothing** | n/a |
| `[A]` -> `I` + typed `INSTALL` | the selected disk's boot area: 446 B at LBA 0, the ESP boot sector, four files, after a backup into `\SSE42HV\backup\` | `[A]` -> `U` + typed `UNINSTALL` restores the code area, the VBR and the backed-up files |
| `[V]` -> `Y` | one CMOS bit + the checksum byte(s), plus `\SSE42HV\CMOS_*.BIN` and `\SSE42HV\VTX_ATTEMPT.TXT` on the stick | the firmware may revert it (the next boot says so); the dump is the record; the attempt marker suppresses a second offer |
| `[U]` -> `Y` | no storage write; it changes who owns the USB controllers **for this boot** | **reboot**; POST restores the BIOS emulation |
| `[C]` -> save | `\SSE42HV\BOOTMENU.CFG` on the stick | edit or delete the file; defaults fail open |
| DUET's NV flush | `\EFIVAR.BIN` on the stick | the next boot rewrites it |

### 5.2 The hard rules

1. **No install goes to the only disk.**  `[A]` rewrites LBA 0 and the ESP boot
   sector of the disk you select; its backup lives **on that same disk**, so a
   wrong selection on the only disk is not recoverable from the machine.  Use a
   scratch disk, and read the confirmation screen before typing `INSTALL`.
2. **`[U]` is one-way until reboot.**  Do not press `U` on a boot where the
   stick is the only way to boot something you still need.
3. **The stick is writable** by the firmware (1.6).  Hash it before the first
   boot; keep the `.img` you flashed.
4. **Never power off during `[V]`'s write.**  The flow writes the data byte
   first and the checksum bytes after, so an interrupted write leaves a
   detectable bad checksum (not a silent wrong setting) - but the machine will
   then boot with its defaults.  Let the cold reset happen.
5. **Keep it simple while capturing:** one stick (two sticks give two entries),
   no hubs, the same USB port across the run (the BIOS builds its drive map at
   POST; `[R]` cannot create a drive the BIOS never exposed,
   `docs/INT13_BOARD_PROBE.md` §4).  Keep the serial cable, the keyboard and the
   target disk attached; remove anything you do not need enumerated.

### 5.3 If a stage goes wrong

| symptom | first move |
|---|---|
| nothing on COM2 at all | check the port address and BIOS enable (2.2); the driver gives up silently after 8 timeouts |
| the menu never appears | the board did not reach DUET: check the boot device and the stick (1.4).  The pre-driver chain's last known good state was `WELCOME TO EFI WORLD!` (`README.md` §8) |
| `DRIVER FAILED` / `HYPERVISOR NOT ACTIVE` | `[D]` page 1; the stage name is the answer |
| the menu is up but lists nothing | `[D]` media page: `BlockIo=0` (no producer) vs `SimpleFs=0` (no binding) vs `opened=0` (our `OpenVolume` rejected it) - `docs/INT13_BOARD_PROBE.md` §2.1 |
| `[U]` left you with no boot medium | reboot; do not fight it |
| the machine freezes | note the last serial line **and** the screen; do not reset until the photo is taken |

---

## 6. The bench checklist, and the log template

### 6.1 Checklist (tick at the bench)

```
[ ] stick: sha256 == the latest release's .sha256 (1.1), written in DD mode (1.5)
[ ] stick: EFILDR20 == 3E01A64B... 495616 B; FV == 7E12BCDE... (1.4, unchanged)
[ ] BIOS: VT-x Enabled; Legacy USB Enabled; USB boot on; EHCI Hand-off Enabled
[ ] serial: UART at 0x2F8 present, 115200 8N1, null-modem, capture logging ON
[ ] COM1: no capture planned; the menu's mirror is not evidence (2.1)
[ ] scratch disk: GPT + FAT32 ESP + zeroed MBR code area; no data on it
[ ] OS disk attached; keyboard; monitor
[ ] capture started BEFORE power-on; one log file per stage
[ ] boot the stick -> menu top row: "Version 0.59 build <commit>"
[ ] menu: "hypervisor: ACTIVE - KAT passed, VMXON done, S3 policy applied"
[ ] [D] every page photographed; page 1 shows host CPUID.1:ECX=0x0408e3bd
[ ] [S] first page photographed: "Version 0.59 build <commit>" (now present)
[ ] [V] outcome recorded (expected: no offer / no write)
[ ] Enter on the OS entry; COM2 log kept; backend + KAT + VMX/launch + ebs
[ ] [A]: scratch disk only; V; I + INSTALL typed; reboot from the disk ALONE
[ ] [U]: [D] before/after; then REBOOT and prove INT13 is back
[ ] S3: menu says armed; COM2 has S3 ARMED / S3 ENTRY when it runs
[ ] photos + logs named and filed with the evidence
```

### 6.2 Log template

One line per observation.  `stage` is the section number above; `screen/serial`
is `S:<what the screen shows>` or `C2:<the line>` (COM1 is not a capture target
in a shipped build; if a COM1 capture happens to be readable, mark it `C1?` and
do not rely on it); `pass/fail` is about the *check*, not about the machine.

```
date       stage time     source  observation                                  pass/fail
<date> 1     14:02:11 C2      banner ... Version 0.59 build <commit> ...    PASS  (identity)
<date> 1     14:02:40 S:menu  row 0: Version 0.59 build <commit>            PASS  (identity)
<date> 1     14:02:45 S:menu  hypervisor: ACTIVE - KAT passed, VMXON done   PASS
<date> 1     14:03:02 S:D p1  VERDICT: hypervisor ACTIVE                    PASS
<date> 1     14:03:02 S:D p1  host CPUID.1:ECX=0x0408e3bd                   PASS  (recorded)
<date> 1     14:03:02 S:D p1  MSR 3Ah=0x...5 LOCK=1 SMX-out=1                PASS
<date> 1     14:03:30 S:D med VOLDIAG: blockio int13=2 usb=0 ata=0 PciIo=..  REC
<date> 1     14:03:30 S:D med 1d fn0-7=PPPP---P                             PASS  (recorded)
<date> 1     14:03:55 S:D i13 readable before reset: d80                    REC
<date> 1     14:04:10 S:D i13 readable after reset: not run                  PASS  (shipped)
<date> 2     14:05:00 S:S p1  Version 0.59 build <commit>                    PASS  (identity)
<date> 3     14:06:00 S:V     no offer: decision=...                         PASS
<date> 4     14:10:00 C2      backend: gate SELECTED=VMX ...                 PASS  (attribution)
<date> 4     14:10:00 C2      [KAT] === Summary: N passed, 0 failed ===       PASS  (KAT)
<date> 4     14:10:00 C2      initialising VMX...                            PASS  (milestone)
<date> 4     14:10:01 C2      launching BSP guest (VMLAUNCH, deferred)...    PASS  (milestone)
<date> 4     14:10:02 C2      exit-summary why=ebs total=...                 PASS  (handoff)
<date> 4     14:10:03 C2      MODE CR3w ... rip=... cr3=... efer=...         PASS  (guest ran)
<date> 4     14:11:30 S:freeze Windows logo                                     †->REC
<date> 5     14:20:00 S:A     # disk ... verdict=not installable (no ESP)    FAIL  (disk not prepared)
<date> 6     14:40:00 S:D     USB native result blocks 11->13 new=2 ...      REC
<date> 6     14:41:00 S:menu  Native USB found no volume ...                FAIL
<date> 6     14:50:00 S:menu  after reboot: blk back to 11, INT13 live        PASS
<date> 7     ...      -       S3: armed, not triggered                       SKIP
```

Rules for the file: one line per observation; never overwrite a `FAIL` with a
later `PASS` - add a line; keep the raw COM2 log (and a COM1 capture only if it
happened to be readable) beside it; a `†` in the pass column means "seen, not
captured" and must not be counted as a result.

---

## 7. Gaps: where this run is still blind

These are recorded as gaps, not described as working.  None of them blocks the
stages above; each one narrows what a stage can prove.

The runbook's former gaps are closed in the current release:

* **identity on the board** - the `Version 0.59 build <commit>` line is
  painted on the 80x25 menu's row 0 and is the first body line of `[S]`, from
  the same `Sse42HvVersion.h`/generated build-id source as the graphics page
  and the COM2 banner.  A text-only boot with no serial capture can confirm
  the release from the machine itself.
* **COM1** - the shipped boot manager does not program COM1 (deliberately:
  the firmware may own that UART), so COM1 is **not a capture target** and
  every instruction that used it as evidence uses the screen / COM2 instead.
  The test-build `SerialInit()` remains for rigs that put the log on an unused
  16550.
* **the shipped log** - the mask is `0x80080000` (`DEBUG_ERROR | DEBUG_EVENT`);
  the backend gate, the KAT summary, `initialising VMX`, `launching BSP guest`
  and the S3 ARMED/ENTRY lines are on the wire, and generic INFO / per-exit
  tracing is off.  The release-image Bochs arm asserts these lines
  (`.github/scripts/assert-bootmenu.ps1`).

What is **still** open:

## History notes

### Provenance moved out of the body

The following dated facts, commit hashes and run details are the record behind
the current-state statements above; they belong here and not in the body.

* **Opening framing.**  The introduction described this revision as
  accompanying the release built from the commit that closed the first three
  gaps: identity on the 80x25 menu and `[S]`, the milestone lines on the wire,
  and COM1 not being a capture target.  §7 records those gaps as closed.
* **Previous release worked example (`9bede89`).**  Tag
  `usb-2026.12.13-9bede89`, image `Sse42Hv_BootUSB.img` 269,980,672 B
  (257.5 MiB), sha256
  `27aae082e8288f19252ec8a79657aff02a7c7df9df072301bdf3d4166fc657d3`,
  `.xz` 940,076 B, `.zip` 1,248,815 B.  Files: `\EFILDR20` 495,616 B
  `3e01a64b66acfa80da053e51569fdd211b1a9d3a68958db0482ae3637a516dd6`
  (unchanged pin); `\EFIVAR.BIN` 16,384 B
  `71801b7219caceab7dfe0cd419181a92602dfcc492425ed9829b5eeddca2243b`;
  `\Sse42HvDxe.efi` 1,400,480 B
  `56dba350c9237c3259623b947d53374ea172a2e9eacd66a6acc639f9d63c8c1d`;
  `\EFI\BOOT\BOOTX64.EFI` 386,944 B
  `bdb12ebc09e416a429fe28fa3c6df527fdf6a599b65161688135fb7f97c822aa`.
  That release predates the identity/milestone fixes and its image, driver and
  menu hashes are not the current values.  Its `xz -dc ... | sha256sum` check
  read `27aae082...`.
* **Release identity on the text menu and `[S]`** was added on 2026-12-13
  (revision `4645055`); the old "from 2026-12-13" qualification in the
  `[S]` section pointed at that change.  The earlier `a4c4cae` corrected the
  release-vs-master delta in this runbook.
* **Old prod logs vs. the shipped milestone mask.**  The committed prod logs
  `docs/logs/bootmenu-linux-run-47883925461-com2.txt` and
  `docs/logs/bootmenu-winpe-run-47867737029-com2.txt` predate the mask and are
  missing the milestone rows (3, 4 and 6); they are valid for the ordering
  proof, not as the expected set.  The Bochs release-image arm was extended to
  assert the milestone rows 3, 4, 6 and 9.
* **`BlockSize = 0` defect**: commit `2a56b09` fixed the defect that caused the
  recorded board result (`blk 11 -> 13`, no `SimpleFileSystem`); the recorded
  `[U]` observation predates that fix, and the board re-test after it mounts
  the WinPE 25H2 stick and lists its two bootable entries.
* **The S3-disabled A/B experiment (removed from §4.1.1).**  One candidate for
  the frozen logo was that the test image had a boot-critical feature
  disabled.  The documented case was the old `PcdSse42HvS3Enable=FALSE`
  behaviour: S3 stays disarmed and the driver renames `\_S3` out of the ACPI
  namespace (`hw/s3/AcpiSleep.c`, "Unarmed: `\_S3` is removed").  Two
  firmwares were built from the same `3a757f0` tree with the same OVMF recipe,
  PCD set, WinPE media and Bochs, differing only in S3 arming:

  | arm | source | S3 | firmware |
  |---|---|---|---|
  | A | `3a757f0` + one local statement: `S3ResumePrepare()` returns `EFI_UNSUPPORTED` (the old documented behaviour) | disarmed, `\_S3` removed | `84B133FC2B138FFF28916A6D6877557260EE9BFD28F5D57C8AC216A4CAA33BC0` |
  | B | `3a757f0`, S3 unconditional | armed, `\_S3` kept | `2597E72E7B958AC9CD1FB00555DEB4DFBCA99F70C1D6A452D000DD5F8C2EEE68` |

  Both ran on 2 vCPU, 3 GiB, `core2_penryn_t9600` and the same pristine WinPE
  10.0.26100.1 disk.  **Both reached the WinPE console.**  A reached it at
  933 s with `\_S3` removed and its own `SLP_TYP=S3` write (`0x2400`) to
  PM1a_CNT refused by the driver; B at 760 s.  The console frames are
  **byte-identical**, not merely similar, and the milestones before them were
  the same: driver entry/KAT, `BdsDxe: starting Boot0002`, the loader's
  `ExitBootServices` under VMX, and Windows' own `CPU1: SIPI vec=0x87` /
  `vec=0x01 -> launch`.  S3 became unconditional at `2326133`
  (2026-12-11); the `PcdSse42HvS3Enable` / `PcdSse42HvS3TestArm` PCDs are not
  in the tree or in the `usb-2026.12.12-*` images at all.  Each of those tags
  descends from `2326133`; at the newest pre-deletion tag (`c1899dc`)
  `S3ResumePrepare` reads both PCDs only inside one `DEBUG()` line and says
  the gates are gone.  The "PCD FALSE removes `\_S3`" behaviour is
  pre-2026-12-11 history, not a property of a tagged release.
* **Log-template timestamps.**  The example rows in §6.2 used a fixed sample
  date; the date column now carries the `<date>` placeholder.

## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-23 | docs/board-memtest-note | Memtest86 booted through the menu with the hypervisor active; the `ExitBootServices` caveat added to 4.1. |
| 2026-12-23 | docs/board-native-usb-result | Board re-test: `[U]` mounts the stick and lists its entries; the selected entry reaches the Windows logo and hangs; the enumeration blocks the board (4.7). |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| <date> | 8b65229 | docs(hardware): the old S3-disarmed image is not the frozen-logo reproducer |
| <date> | 4645055 | hardware-run: release identity on the text menu and [S]; ship the milestone log |
| <date> | a4c4cae | docs: correct the release-vs-master delta in the hardware runbook |
| <date> | af2b66c | docs: add the first real-hardware runbook |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
