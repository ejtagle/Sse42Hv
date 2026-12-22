# Windows symbol pipeline: real PDBs, resolved RIPs, decoded KD stream

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Round 5, 2026-11-30. Repo `work/Sse42HvDxe` untouched (HEAD `292429c`, tree clean);
everything here is new tooling under `tools/` plus caches under `symbols/` and
`tmp/winbin/`.  No rig was used: all of it works from `tmp/boot.wim`, the images
already on disk, and the existing `bochstest/` captures.

## TL;DR

* **The Microsoft symbol server is reachable** from this machine (`curl.exe` and
  Python `requests` both work; the earlier probe failed only because
  `Invoke-WebRequest` ran non-interactive).  All five PDBs were fetched.
* Every winload address from the task resolved, and the guess was right:
  **`0x1FE2936` = `winload!BlArchIsFiveLevelPagingActive+0x12`**, an `rdmsr` of
  `IA32_EFER`.
* The KD stream on COM1 decodes cleanly: Windows reports loading **only
  `\SystemRoot\system32\ntoskrnl.exe`**, prints `KDTARGET: Refreshing KD
  connection`, then takes its **initial debugger breakpoint**
  (`STATUS_BREAKPOINT` at **`ntoskrnl!DbgBreakPointWithStatus`**).  Every packet
  repeats unchanged (5×, 5×, 35×) because **no debugger is there to ACK it**.  The
  PC in the load-symbols packet is **`ntoskrnl!DebugService2+0x5`**, and both
  PCs' instruction bytes match the on-disk image byte for byte.
* One command re-runs the whole thing: **`tools\winsyms.cmd`** (or
  `python tools\win_syms.py all`).

## 1. Symbol server and PDB identities

`https://msdl.microsoft.com/download/symbols/` answered 200 for every PDB on the
first try (a directory URL returns 404 by design, which is not a failure).  All
five entries were served as plain MSF 7.00 PDBs — the compressed `.pd_`/MSZIP
path exists in the fetcher (`MSCF` → 7-Zip) but was not needed.

| module | image in `tmp/winbin` | PDB name | GUID+Age | PDB size |
|---|---|---|---|---|
| ntoskrnl | `Windows\System32\ntoskrnl.exe` (11 MB) | `ntkrnlmp.pdb` | `B6CDAA3A3EF13C3B2799115B0470342B1` | 10 MB |
| hal | `Windows\System32\hal.dll` (29 KB) | `hal.pdb` | `FF0F78AF43019C3E04C084DA6E04995F1` | 76 KB |
| kdcom | `Windows\System32\kdcom.dll` (73 KB) | `kdcom.pdb` | `7B56AB07F014DCF6DC2506EB7FF7B4321` | 100 KB |
| winload | `Windows\System32\winload.efi` (2 MB) | `winload_prod.pdb` | `4186EEB62C719E899740F8CF2C543F192` | 1.8 MB |
| bootmgfw | `Windows\Boot\EFI\bootmgfw.efi` (2 MB) | `bootmgfw.pdb` | `EF9B1C08A60903B353EF97A88B33DEAE2` | 1.5 MB |

The identities come from each PE's CodeView (type 2) directory and were read
with `pefile`.  The fetch URL is
`<server>/<pdbname>/<GUID><AGE>/<pdbname>`, e.g. the ntoskrnl one:
`https://msdl.microsoft.com/download/symbols/ntkrnlmp.pdb/B6CDAA3A3EF13C3B2799115B0470342B1/ntkrnlmp.pdb`

`symbols/manifest.json` records image path, size, sha256, image base,
SizeOfImage, the GUID/Age/key triple, and per-module fetch status + URL +
sha256, so a later round never has to redo any of this.

Image bases that matter: ntoskrnl `0x140000000` (`SizeOfImage 0x144E000`),
winload `0x180000000` (`0x334000`), bootmgfw `0x10000000` (`0x2E7000`),
hal/kdcom `0x1C0000000`.

## 2. The pipeline (one command, re-runnable, cached)

    tools\winsyms.cmd                  # == python tools/win_syms.py all

`all` = extract from the WIM → read RSDS → fetch/cache PDBs → resolve the fixed
address table → decode the newest COM1 KD capture and resolve its PC.  It takes
~0.6 s warm (cached) and never hits the network once `symbols/` is populated.

Subcommands (`python tools/win_syms.py <cmd>`):

| command | purpose |
|---|---|
| `extract` | pull the 5 images out of `tmp/boot.wim` with 7-Zip (17 MB total; also accepts an already-extracted tree via `--wim`) |
| `ident` | CodeView identity + sha256 per module into the manifest |
| `fetch` | download PDBs, handle MSZIP/CAB and `.pd_` names, write manifest |
| `resolve <module> <addr>... [--base 0x..] [--rva]` | `module!symbol+0xNN` for runtime, link or RVA inputs |
| `table` | the fixed winload address list below |
| `kdrip [log...]` | decode KD capture(s), resolve each reported PC against the reported base, and cross-check the packet's instruction bytes against the image |
| `all` | everything above |

Plus `python tools\kd_decode.py <log> [--verbose] [--json]` for the raw packet
stream.

Caches: `tmp/winbin/` (17.6 MB images), `symbols/*.pdb/<GUID><AGE>/` (16 MB
PDBs), `symbols/cache/<module>.publics.tsv` (public symbol table, sorted by RVA),
`symbols/cache/<module>.exports.tsv` (PE export fallback).

### Three traps found while building it (all now handled)

1. **`llvm-pdbutil dump -publics` prints the symbol offset in DECIMAL** while
   `dump -section-headers` prints hex.  Parsing both as hex silently puts every
   symbol ~10× too far into the image.  Confirmed against the PE section table
   (winload `.text` = VA `0x1000`, size `0x2736F5`) and by checking that the
   entry point resolves to `OslMain`.
2. **These are "prod" PDBs: publics only, no code sizes, no `S_GPROC32`.**  A
   nearest-preceding-public resolver therefore cannot tell a function from an
   inner label.  The resolver instead uses the image's **`.pdata` unwind table**
   (`RUNTIME_FUNCTION` records) for exact function extents and then names the
   range start; that is what settled `0x1FE324F` (see below).
3. **`hal.pdb` contains exactly one public symbol**, so publics alone cannot
   resolve hal.  The resolver falls back to the PE export table (91 exports in
   hal.dll, 5 in kdcom.dll, 466 in winload.efi, 3384 in ntoskrnl.exe, 0 in
   bootmgfw.efi) and marks results `via=exports`.

## 3. Resolution table — winload.efi loaded at `0x1FAA000`

`RVA = addr - 0x1FAA000`; the loaded image is the same one in `tmp/winbin`
(Same RSDS identity as the file).  `pdata` column = the function extent from the
image's own unwind table.

| address | resolution | how confirmed |
|---|---|---|
| `0x1FE2936` | **`winload!BlArchIsFiveLevelPagingActive+0x12`** | **belief CONFIRMED**.  `rva 0x38936`, function starts at `0x38924` (leaf, no `.pdata`).  The byte at the RIP is `0F 32` = `rdmsr` with `ecx=0xC0000080` (`IA32_EFER`), reached after `mov cr0`/`bt $31` — exactly a LA57 probe. |
| `0x1FE324F` | `winload!ArchSetPagingContext+0x37` | `pdata 0x39218-0x39277`; the instruction is `0F 22 D8` = **`mov %rax,%cr3`** — the "CR write" note is right, but the function is `ArchSetPagingContext`, not a `BlMm*` helper.  `llvm-objdump` labels this `BlArchKernelSetup+0x581` only because it uses the nearest *export*; `.pdata` + publics put `ArchSetPagingContext` exactly at `0x39218`. |
| `0x221C179` | `winload!BlArchCpuId+0x9` | `pdata 0x272170-0x27218C`; byte at RIP is `0F A2` = `cpuid` (wrapper returns eax/ebx/ecx/edx through `r9`). |
| `0x21891A7` | `winload!HviIsAnyHypervisorPresent+0x23` | `pdata 0x1DF184-0x1DF1DA`; `cpuid`, and the next instructions load `eax=0x40000001` — the Hyper-V "Hv#1" signature leaf, i.e. the hypervisor-present check. |
| `0x221C04E` | `winload!OslArchTransferToKernel+0x4E` | `pdata 0x272000-0x27207B`; `0F 32` = `rdmsr` with `ecx=0xC0000080` (`IA32_EFER`). |
| `0x221C057` | `winload!OslArchTransferToKernel+0x57` | same function, `0F 30` = `wrmsr` — the paired EFER read-modify-write that sets LME. |
| `0xBF5E4000` | **not Windows** | OVMF's AP stub region; skipped by design (the pipeline prints this explicitly). |
| `0x10254FAB`, `0x1025D6B6` (seen in the COM2 trace) | **outside every Windows module** | flagged `OUTSIDE module` by the resolver — they are firmware/OVMF addresses, not winload/kernel. |

Corrections to the working assumptions:

* `0x1FE324F` is `ArchSetPagingContext+0x37`, a **CR3 load**, not a `BlMm*`
  helper.
* `0x221C04E`/`0x221C057` are **not** RDMSR/WRMSR helper functions: they are the
  inline `rdmsr`/`wrmsr` pair **inside `OslArchTransferToKernel`**, i.e. the
  EFER.LME enable right before the kernel jump.
* `0x221C179` is `BlArchCpuId`, and `0x21891A7` is the hypervisor-vendor CPUID
  probe (`HviIsAnyHypervisorPresent`), not a generic CPUID thunk.

Extra resolutions that fell out of the same captures:
`0x1FE2BA1` = `winload!ArchInitializeProcessorFeatures+0xFD`
(`pdata 0x38AA4-0x38BBD`), and `bootmgfw`'s entry `0x10034B00` =
`bootmgfw!EfiEntry+0x0` (matches `AddressOfEntryPoint 0x34B00`) — a useful
end-to-end check of the resolver.

## 4. The KD stream on COM1

Captures (three different hypervisor builds, same Windows image — this is guest
behaviour, not hypervisor behaviour):

| capture | KD packets | ntoskrnl base reported | last packet |
|---|---|---|---|
| `symbols/kd/com1_w_v25w2b.keep.out` (fresh 2-CPU run, 14:24) | 87 | `0xFFFFF800A9800000` | `STATE_CHANGE64`/Exception ×77 |
| `symbols/kd/com1_w_v24w1.out` (copy of a `bochstest/` run) | 45 | `0xFFFFF802CA200000` | `STATE_CHANGE64`/Exception ×35 |
| `symbols/kd/com1_w_xs1.out` (copy) | 31 | `0xFFFFF8008F600000` | `STATE_CHANGE64`/Exception ×21 |
| `bochstest/com1_w_v25w2.out` (earlier 25H2 run) | 4 | `0xFFFFF801A0E00000` | `STATE_CHANGE64`/LoadSymbols ×4 |

The `bochstest/` files are **volatile**: a later rig run re-created
`com1_w_v25w2.out` and its KD bytes are gone, which is why the KD captures are
copied to `symbols/kd/` (the pipeline auto-selects the newest COM1 capture that
actually parses).  The earlier 25H2 run stopped one handshake step earlier than
the others (only the load-symbols retries were inside the capture window).

Framing was verified against windbg's `kd.h` (as republished in QEMU's
`include/exec/windbgkd.h`) and then confirmed numerically:

```
[ leader u32 | type u16 | bytecount u16 | packetid u32 | checksum u32 ] [ payload ] [ 0xAA ]
  0x30303030 "0000" data / 0x69696969 "iiii" control / 0x62626262 "bbbb" break-in
  checksum = 32-bit byte sum of the payload        (verified exactly: 0x00003250)
  packetid 0x80800800 = INITIAL_PACKET_ID|SYNC_PACKET_ID
  PACKET_TYPE_KD_STATE_CHANGE64 = 7,  NewState 0x3031 = DbgKdLoadSymbolsStateChange
                                       NewState 0x3030 = DbgKdExceptionStateChange
```

Decoded sequence (fresh 2-CPU run `com1_w_v25w2b.keep.out`; the other captures
are identical apart from the KASLR base and the number of retries):

```
00  STATE_CHANGE64 x5   LoadSymbols  cpu=0 np=1
      Thread 0xFFFFF800AA7D0600  ProgramCounter 0xFFFFF800A9C88B25
      LoadSymbols: PathNameLength=0x22 BaseOfDll=0xFFFFF800A9800000
                   ProcessId=0xFFFFFFFF CheckSum=0x00C02825 SizeOfImage=0x144E000
      ImageName "\SystemRoot\system32\ntoskrnl.exe"
      ControlReport Dr6=0xFFFF0FF0 Dr7=0x400 EFlags=0x86 InstrCount=16
                    bytes "cc c3 cc ..." CS=0x10 DS=0x2B ES=0x2B FS=0x53
01  DEBUG_IO x5         DbgKdPrintStringApi (0x3230)
      "KDTARGET: Refreshing KD connection\n"
02  STATE_CHANGE64 x77  Exception    cpu=0 np=1
      ProgramCounter 0xFFFFF800A9C88AD0
      STATUS_BREAKPOINT (0x80000003) at 0xFFFFF800A9C88AD0, FirstChance=1
```

So: **Windows reports exactly one module loaded — ntoskrnl — with
`SizeOfImage 0x144E000`**, identical to the `SizeOfImage` of the `ntoskrnl.exe`
extracted from `boot.wim`, and the image checksum `0x00C02825` is the same in all
three runs — the PDB and the running kernel are the same build.  No hal, no
kdcom, no drivers: the kernel had not started loading any of them yet.

**Does Windows wait for an ACK?  Yes.**  Every packet repeats unchanged (same
packet id `0x80800800`, same checksum) — 5, 5 and 77 copies in the fresh run,
5/5/35 and 5/5/21 in the older ones — which is KD's "sent a packet, waiting for
`PACKET_TYPE_KD_ACKNOWLEDGE`" retry loop with nobody on the other end.  The retry
count is bounded by the capture window, not by a protocol limit (it varies
5/21/35/77 across runs).  No `iiii`/control packet and no ACK exist anywhere in
any capture.

**Where it stopped:** two kernel PCs appear, both verified against the image:

* `0xFFFFF800A9C88AD0` = **`ntoskrnl!DbgBreakPointWithStatus+0x0`**
  (`rva 0x488AD0`, `pdata 0x488AD0-0x488AD2` — a two-byte function, `CC` `C3`):
  the exception packet's instruction stream
  (`cc c3 cc cc cc cc cc cc 0f 1f 84 00 00 00 00 00`) matches the image at that
  RVA byte for byte, and the exception record says `STATUS_BREAKPOINT`, first
  chance, exception address = that PC.  Use RVA **0x488AD0**, not 0x48AD0.
* `0xFFFFF800A9C88B25` = **`ntoskrnl!DebugService2+0x5`** (`rva 0x488B25`,
  `pdata 0x488B20-0x488B27`): `CC` (`int3`) after `int 2Dh`, with the public
  symbol `DebugService2AfterInt3` one byte later.  The load-symbols packet's own
  16 instruction bytes (`cc c3 cc cc ...`) match the image at that RVA exactly.
* the reported image base `0xFFFFF800A9800000` is RVA 0 — the PE header page,
  which has no symbol by definition; the first named public is RVA 0x1000.

That is the standard KD bring-up: load-symbols handshake → "Refreshing KD
connect" print → the initial breakpoint exception at `DbgBreakPointWithStatus`,
after which the kernel sits waiting for a debugger to ACK and continue.  In the
25H2 capture the stream stopped one step earlier (during the load-symbols
retries), i.e. the capture window ended before the breakpoint step.

The hypervisor's own COM2 trace agrees with the ordering: its only Windows RIPs
are winload (94× `ArchSetPagingContext+0x37` = the alternating
`CR3 0xBFC01000 ↔ 0x1AD000` writes, 1× `ArchInitializeProcessorFeatures+0xFD`),
and its tail is OVMF (`0xBF16F0D5`, `0xBF179401/08`, `0xBFB6B00B` — the AP stub).
After the kernel takes over, the KD stream is the only Windows-side evidence —
and it now decodes to symbols.

## 5. What this means for the next round

* Nothing needs to be guessed from raw addresses any more: `tools\winsyms.cmd resolve
  <module> <addr> --base <load base>` names any RIP from a log, and `kdrip` does
  it directly from a COM1 capture.
* The guest reaches the **initial KD break** (`STATUS_BREAKPOINT` at
  `ntoskrnl!DbgBreakPointWithStatus`) and every KD packet it sends goes
  unacknowledged, so each one is retried (5×, 5×, 35×) until KD gives up and
  marks the debugger absent.  Two consequences worth knowing:
  * the KD silence *after* the last packet is expected once the retries are
    exhausted — it is not evidence of a hang, and it means any later stall is
    elsewhere (on this run's evidence, the EBS/AP-park side of the rig);
  * if we *want* the kernel to talk to a debugger, something must send
    `PACKET_TYPE_KD_ACKNOWLEDGE` (control leader `iiii`) and then a continue.
* Doing that needs a host-side serial endpoint on the rig, so it is rig work and
  must be coordinated with `ebs-ap-park-fix`.  `kd_decode.py` deliberately does
  **not** emulate KD; it only decodes.  The alternative is to disable kernel
  debugging in the BCD (`bcdedit /debug off`) when the KD stream is not wanted.

## 6. Files

* `tools/win_syms.py` — extract / ident / fetch / resolve / table / kdrip / all.
* `tools/kd_decode.py` — KD framing decoder + module summary.
* `tools/winsyms.cmd` — one-command wrapper.
* `symbols/manifest.json`, `symbols/<pdb>/<GUID><AGE>/`, `symbols/cache/*.tsv`.
* `symbols/kd/` — preserved copies of the KD captures (the `bochstest/` files are
  volatile: rig runs reuse the names).
* `tmp/winbin/...` — the five extracted images (17.6 MB).
* No file under `work/Sse42HvDxe` was modified.
