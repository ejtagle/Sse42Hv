# AMD-V (SVM) in the BIOS ROM analyser — VMware's other gate

**Status:** implemented, host-tested and run on real K8/K10 images.  The
analyser now has a second target beside Intel VT-x: the writer of **`VM_CR`,
MSR `0xC0010114`**, its setup-item gate, and that item's CMOS byte/bit.  The
Intel answers are unchanged; the full round-9 corpus was re-run and compared
field by field (§9).

**Why `VM_CR` and not `EFER.SVME`.**  `EFER.SVME` (bit 12) is the actual SVM
enable, and software sets it.  What the BIOS can do is make that impossible:

```
VM_CR, MSR 0xC0010114
  bit 4  SVMDIS   1 = SVM disabled
  bit 3  LOCK     1 = SVMDIS cannot be changed until the next reset
```

A BIOS that "disables AMD-V" sets **SVMDIS=1 and LOCK=1** (`0x18`).  A BIOS that
leaves `VM_CR` alone lets software clear SVMDIS and set SVME.  So the BIOS's only
job in this mechanism is *not to lock SVMDIS*; the analyser's job is to find the
writer, the value it writes, and the setup item that selects it.

**Labels:** **[proved]** — the committed analyser run on the named, hashed image.
**[inferred]** — the most likely reading of vendor/forum documentation.
**[unverified]** — claimed but not measured here.

---

## 0. Answers first

| question | answer |
|---|---|
| Does the analyser find `VM_CR` writers? | **Yes.** Four real images answer: M2A-VM 5001 and 2302, M3A32-MVP Deluxe 2301, Crosshair 1207.  One more (Crosshair 1103) carries the AMD item but no writer in the clear, and is refused with a named AMD reason. |
| What shapes are accepted? | The AMI token shape (same arithmetic and same four gates as Intel), a direct call gate (`mov ax,(mask<<8)\|index; call <CMOS helper>`), and an inline read (`mov al,index; out 0x70; in 0x71; bt ax,bit`).  The bit operations may be `bts`/`btr` or `or`/`and` immediates; the lock/SVMDIS bits are the rule, not one encoding. |
| What is the per-board answer? | M2A-VM 5001/2302: **extended CMOS `0x18`, bit 0** (`0x0001`), expected `VM_CR=0x18`.  Crosshair 1207: **standard CMOS `0x43`, bit 0**, expected `0x18`.  M3A32-MVP Deluxe: **standard CMOS `0x4D`, bit 1** (`0x0002`), expected `0x18` on the disabled path and `0x08` on the enabled path. |
| Is there a `NO_GATE` answer? | **Yes, and it is positive**: an image that tests `CPUID.80000001H:ECX[2]` and never writes `VM_CR`.  It is `Target = AMD_SVM`, `Refused = FALSE`, no CMOS bit, and the wording says software can enable SVM with no CMOS change.  The fixtures exercise it on both cores; the K8/K10 batch proves it on seven real ALiveNF6G-DVI revisions, whose identity is the decoded `0x21` title because they do not carry `AuthenticAMD`. |
| Are the Intel answers unchanged? | **Yes, byte for byte.** 1229 answers in the round-9 corpus, all 1229 still answer, and every compared field (including evidence offsets and wording) is identical; only `version` moved 3 → 4 (and → 5 with the TrustedCore core, whose `tc_*` fields are zero on every Intel core).  Fixture matrix: **928 checks, 0 failures** (was 647 before the AMD work, 791 after it, 885 before TrustedCore); LH5 differential **123 parts** (75 before the AMD work, 111 after it). |
| Is the collision check less blind on AMD? | **No.** It inherits the same blindness and is blinder on Award AMD: M3A32's map is built (119 claims, 165 call sites, free), but the two Award AMD images have no item-table map, so their collision verdict is `UNKNOWN`.  A correct-looking wrong bit would still be free. |

**Batch follow-up.**  A 33-package K8/K10 batch (34 ROMs: ASRock
880GM-LE, ASRock ALiveNF6G-DVI, Gigabyte GA-MA790XT-UD4P, Gigabyte
GA-MA78GM-S2H, Biostar P965) is reported in
[`AMD_SVM_K8K10_BATCH_2026.md`](AMD_SVM_K8K10_BATCH_2026.md).  The seven
880GM-LE revisions answer standard `0x4D`/1 (`0x18`/`0x08`) like M3A32.  The 17
Gigabyte images keep their `VM_CR` writer in the decoded Award `0x5000` member
(no raw site); the analyser now scans that member, so the writer is proved and
the refusal is `REFUSED_AMD_GATE_SHAPE` (the `mov si,<setup operand>` gate is
not decoded), not a coverage refusal.  The eight ALive images now get the
positive `NO_GATE` answer from the decoded `0x21` title `Secure Virtual
Machine` plus their CPUID test; 1.40 (no title, no test) stays absent.

---

## 1. The mechanism, and where it differs from Intel

| | Intel VT-x | AMD SVM |
|---|---|---|
| gate MSR | `IA32_FEATURE_CONTROL`, `0x3A` | `VM_CR`, `0xC0010114` |
| the bit the BIOS sets | `LOCK` (bit 0) + clears `VMXON` (bit 2) | `SVMDIS` (bit 4) + `LOCK` (bit 3) |
| who actually enables | software sets `VMXON` after the gate | software sets `EFER.SVME` (bit 12) |
| CPU capability | `CPUID.1:ECX[5]` | `CPUID.80000001H:ECX[2]` |
| the "good" BIOS outcome | leaves the gate unlocked | never writes `VM_CR` at all (`NO_GATE`) |

The AMI token arithmetic, the checksum locator, the bank route, the item-title
grammar and the setup-item bit map are properties of the firmware, not of the
MSR.  They are reused unchanged.  What is new is the writer scanner and the
gate reader.

### 1.1 The three gate readers measured

```
AM3A32-MVP Deluxe (AMI, raw boot block F000:3B6x)

  mov  eax, 80000001h
  cpuid
  bt   cx, 2                 ; CPUID.80000001H:ECX[2] = SVM
  jae  done                  ; no SVM: do not touch VM_CR at all
  mov  al, 4Dh               ; CMOS 0x4D
  out  70h, al
  in   al, 71h
  bt   ax, 1                 ; bit 1 clear -> disable, set -> enable
  jae  disable
  mov  ecx, 0C0010114h       ; enable path
  rdmsr
  btr  eax, 4                ; clear SVMDIS
  jmp  lock
disable:
  mov  ecx, 0C0010114h
  rdmsr
  bts  eax, 4                ; set SVMDIS
lock:
  bts  eax, 3                ; LOCK on both paths
  wrmsr
done:
  ret
```

```
M2A-VM 5001 (Award 6.00PG, raw 0xEB7F1..0xEB82B)

  mov  eax, 80000008h
  cpuid
  shr  ch, 4
  or   ch, ch
  je   done                  ; feature test, see §6.3
  mov  ax, 0198h             ; AL = CMOS 0x98, AH = mask 0x01
  call 0x2B80                ; the CMOS read helper
  or   al, al
  je   done                  ; item clear -> do not lock
  mov  ecx, 0C0000080h       ; EFER
  rdmsr
  btr  eax, 12               ; clear SVME
  wrmsr
  mov  ecx, 0C0010114h
  rdmsr
  bts  eax, 4                ; SVMDIS
  bts  eax, 3                ; LOCK
  wrmsr
done:
  ret
```

Crosshair 1207 is the same shape with `mov ax,0143h` (CMOS 0x43, mask 0x01).

### 1.2 The bit operations are a family

The analyser does not require `or eax,0x18`.  It accepts, on AX/EAX/AL:

```
bts  eax, imm8       0F BA E8 imm8      (also bts ax,imm8)
btr  eax, imm8       0F BA F0 imm8
or   eax, imm32      66 0D imm32        (or ax,imm16: 0D imm16)
and  eax, imm32      66 25 imm32        (and ax,imm16: 25 imm16)
or   al, imm8        0C imm8 / 80 C8 imm8 / 66 83 C8 imm8
and  al, imm8        24 imm8 / 80 E0 imm8 / 66 83 E0 imm8
```

The rule is the two bit positions (3 and 4), not a constant.  `and eax,~0x10`
and `or eax,0x08`, named in the brief, are parsed by the same code as the
`bts`/`btr` forms the real ROMs use.

---

## 2. What the analyser returns

New result fields (version 4):

| field | meaning |
|---|---|
| `Target = VTX_TARGET_AMD_SVM` | the answer is the AMD gate, not MSR 0x3A |
| `SvmWriterCount`, `SvmWriterSites[]`, `SvmWrmsrSites[]` | every `mov ecx,0xC0010114` that reaches a `wrmsr`, and that `wrmsr`; sites are decoded-SLAB offsets on AMI and decoded-System-BIOS-member offsets on Award |
| `SvmReadSites` | `VM_CR` accesses that never write |
| `SvmCrValueExpected` | the value the writer produces on the path that sets SVMDIS: `0x18` locked-off, `0x08` lock-only, `0x10` SVMDIS-only, `0x00` neither |
| `SvmCrValueOther` / `SvmCrValueHasOther` | the other branch's value (`0x08` on M3A32's enable path; `0x00` when the gate skips the writer) |
| `SvmCpuidCheck` / `SvmCpuidSite` | an architectural `CPUID.80000001H:ECX[2]` test was found |
| `SvmCpuidOtherCheck` / `SvmCpuidOtherSite` | a `CPUID.80000008H` feature test precedes the gate (the Award builds use this, not the SVM bit) |
| `SvmGateSource` | `token`, `cmos-imm`, `cmos-inline`, or `none` |
| `SvmGateSite`, `SvmGateValue` | the gate instruction and the gate-bit value that selects the SVMDIS path |
| `SvmNoGate` | the positive NO_GATE answer |

New refusal codes, each with a static name:

```
REFUSED_AMD_NO_VM_CR_WRITER     VM_CR is read but never written, and no CPUID SVM proof
REFUSED_AMD_NO_SVM_CPUID        an AMD image/title with no CPUID.80000001H:ECX[2] test
REFUSED_AMD_GATE_SHAPE          a VM_CR writer sets bits 3/4 but no setup gate is in its shape
REFUSED_AMD_AMBIGUOUS_WRITER    two VM_CR writers disagree on the gate
REFUSED_AMD_NO_ITEM_STRING      the AMD item title is absent from the string tables
REFUSED_AMD_CHECKSUM_NOT_COVER  the gate byte is outside the image's checksum or excluded
REFUSED_AMD_MAP_COLLIDES        another setup item claims the AMD gate bit
```

**`NO_GATE` is not a refusal.**  It is `Refused = FALSE`, `Target = AMD_SVM`,
`SvmNoGate = TRUE`, `Presence = ABSENT`, `CmosMask = 0`, and the one-owner
wording says:

```
NO GATE: this BIOS never writes VM_CR (MSR 0xC0010114), so software can enable
SVM with no CMOS change
```

It is reported only when the image carries an architectural
`CPUID.80000001H:ECX[2]` test and an AMD identity, so an unrelated ROM is never
called "no gate".  AMD identity has two measured forms: the literal
`AuthenticAMD` string, or the image's own decoded AMD item title (the `0x21`
Multilanguage part on AMI - e.g. ALiveNF6G-DVI's `Secure Virtual Machine`;
the `_EN_CODE`/embedded pool on Award).  The title form was added for the
K8/K10 batch: those images do not carry the vendor string in the clear but do
carry the same title the AMD answer path already reads, and the rule still
requires the CPUID test and the absence of a `VM_CR` writer.

---

## 3. The real images: how they were obtained

Plain client (Chrome UA, one connection, 1.2 s between requests), files under
`tmp/amd/` only, SHA-256 before and after every analysis.  No ROM is committed.

| image | URL | bytes | SHA-256 |
|---|---|---:|---|
| M2A-VM 5001 | `https://dlcdnets.asus.com/pub/ASUS/mb/socketAM2/M2A-VM/M2A-VM-5001.zip` | 1 048 576 | `D85B3178A08484FCF80570B4A17D3BFEA05C6B7222998EDE70C180EFC80B68E2` |
| M2A-VM 2302 | `https://dlcdnets.asus.com/pub/ASUS/mb/socketAM2/M2A-VM/2302.zip` | 1 048 576 | `78BFCCE6CF34E0AF23B9FD2E5EB7A79163379ACA79C59C5DA2C18F8EA8E4BD30` |
| M3A32-MVP Deluxe 2301 | `https://dlcdnets.asus.com/pub/ASUS/mb/socketAM2/M3A32-MVP_DELUXE/2301.zip` | 1 048 576 | `27BCD6FDEF182ECC16596A058F8C92DFCEB7AABF7E23D506331F4B3ED478710E` |
| Crosshair 1207 | `https://dlcdnets.asus.com/pub/ASUS/mb/socketAM2/Crosshair/1207.zip` | 1 048 576 | `D93B80B74939554E99914508A1BD8BBB653FAE285EE439A735FE73D86E416461` |
| Crosshair 1103 | `https://dlcdnets.asus.com/pub/ASUS/mb/socketAM2/Crosshair/1103.zip` | 1 048 576 | `4DE99AF7FAB6E8D754B1CCA154B1DB8188BF468282810F6E2BE5C91400171552` |
| HP sp48125 `30B7F43.WPH` | `https://ftp.hp.com/pub/softpaq/sp48001-48500/sp48125.exe` | 1 109 666 | `2C5E82EB3A1C88A9C2C2499B6817CF1757339F8BA1003613AF9CCCE51E54E2B6` |
| HP sp48125 `SWinFlash/BIOS.WPH` | same SoftPaq | 1 109 554 | `0ACACF07ECC75CA38F95E35FA0D37B3392BF00F27BA39E78279FA1F4C0BB52A1` |
| HP first 1 MiB of `30B7F43.WPH` | carved | 1 048 576 | `2EC1D62F3E45A674B729CEE884786FE166C14BC8F442620B59838588F63BFF0F` |

Package hashes, before extraction (the archives are also under `tmp/amd/`):

| package | bytes | SHA-256 |
|---|---:|---|
| `M2A-VM-5001.zip` | 530 430 | `89278C8CBB35CDB50EB0817C3FFF0B848BD80EC5DA3BE0CC0B5AE582C91365CD` |
| `2302.zip` | 520 472 | `ED9FBBD7A08D767AA09D0468E5A3D96E8954DF7021FBB763BB5EA5429AC85106` |
| `2301.zip` | 777 369 | `CB504EEFEF177B1AFB4C3D885C79C5D9CCC085C0C2CA9D8C5CF465EEC9E337F6` |
| `1207.zip` | 650 649 | `526CD096BBEBD5EED4FD2407890383D1C51E09515B221FAE76A1AA7664D8A1C4` |
| `1103.zip` | 647 299 | `E6AF358B24EA661C01B93FA73BF7B3ACDAAAFBB6023B4D59587194AECA70DC2C` |
| `sp48125.exe` | 3 277 728 | `FBCF3AF769FF4D35C919934035E845D109B928CB552C388873B79F82B0CF035A` |

The HP SoftPaq is a self-extracting EXE whose real CAB starts at offset
`0x4A13C`; `expand -F:*` extracts 36 files, including `30B7F43.WPH` and
`SWinFlash/BIOS.WPH`.  The two WPH files are **not duplicates**: their first
1 MiB differ in 645 224 bytes, so both were kept and both were analysed.

### 3.1 The brief's premise, tested by the bytes

* **M2A-VM is not AMI.**  Both 5001 and 2302 carry `*MRB*` at EOF-11, the
  "Award BootBlock" banner and an Award LHA table at 0x30000; the analyser
  identifies them as **Phoenix-Award 6.00PG**.  The AMD gate is in the Award
  uncompressed tail, not in an AMI SLAB.
* **The M2A-VM images are 1 MiB, not 512 KiB.**  Both ZIPs carry a 1 048 576-byte
  image.
* **M3A32-MVP Deluxe is the AMI one**, as the brief expected for M2A-VM; its
  writer is in the raw boot block and not in the decoded SLAB.

These corrections do not weaken the result; they change which core's route
answers, and they are why the AMD scanner runs over the raw image as well as the
decoded SLAB.

---

## 4. Per-board verdicts

Canonical run: `python tmp/amd/run_amd.py` → `tmp/amd/results_amd.json`,
`tmp/amd/results_amd.md`.  Every hash was verified before and after; all
`rom_unchanged = True`.

| image | core | verdict | gate byte/bit | mask | `VM_CR` predicted | checksum |
|---|---|---|---|---|---|---|
| M2A-VM 5001 | Award 6.00PG | **ANSWER, AMD_SVM** | extended `0x18` / 0 | `0x0001` | `0x18` (other `0x00`) | **outside** the 0x10–0x2D loop → checksum-free flip |
| M2A-VM 2302 | Award 6.00PG | **ANSWER, AMD_SVM** | extended `0x18` / 0 | `0x0001` | `0x18` (other `0x00`) | outside, checksum-free |
| M3A32-MVP Deluxe 2301 | AMI95 | **ANSWER, AMD_SVM** | standard `0x4D` / 1 | `0x0002` | `0x18` lock path; `0x08` enable path | **covered** by `0x3E/0x3F`, coverage `0x37–0xF3`, 121 bytes |
| Crosshair 1207 | Award 6.00PG | **ANSWER, AMD_SVM** | standard `0x43` / 0 | `0x0001` | `0x18` (other `0x00`) | outside the 0x10–0x2D loop → checksum-free flip |
| Crosshair 1103 | Award 6.00PG | **REFUSED `AMD_NO_SVM_CPUID`** | — | — | not in the clear | — |
| HP `30B7F43.WPH` | Phoenix-TrustedCore | **REFUSED `TC_GATE_NOT_VM_CR`** | — | — | no `VM_CR` access; item token `0x0120` writes MSR `0xC0011000` | §8.1 |
| HP `SWinFlash/BIOS.WPH` | Phoenix-TrustedCore | **REFUSED `TC_GATE_NOT_VM_CR`** | — | — | same item, same MSR, its own offsets | §8.1 |
| HP first 1 MiB | Phoenix-TrustedCore | **REFUSED `TC_GATE_NOT_VM_CR`** | — | — | the 1 MiB image of `30B7F43.WPH` | §8.1 |

### 4.1 M3A32-MVP Deluxe 2301 (AMI)

```
writer(s)   decoded? no: raw 0xF3B81 and 0xF3B8F, both reach wrmsr 0xF3B9F
CPUID test  0xF3B68  mov eax,80000001h ; cpuid ; bt cx,2 ; jae 0xF3BA1
gate        0xF3B75  mov al,4Dh ; out 70h ; in al,71h ; bt ax,1 ; jae 0xF3B8F
value       0x18 on the SVMDIS path, 0x08 on the enable path
gate value  0 (bit clear selects the SVMDIS path)
item        "Secure Virtual Machine Mode" (decoded 0x21 part 16, +0x6424)
map         119 claims, 165 call sites, free, complete; 165 = the guessed
            setup-reader inventory (reader F000:65A8, 165 of 246 F000 calls)
```

The map's reader guess is a new, bounded rule: the most frequent
`mov ax,<token>; lcall F000:<reader>` target is the setup reader (165 vs 16 for
the runner-up), and a target with fewer than eight calls does not build a map,
so a weak guess cannot manufacture a collision.

### 4.2 M2A-VM 5001 / 2302 and Crosshair 1207 (Award 6.00PG)

```
M2A-VM 5001   gate 0xEB800  mov ax,0198h ; call 0xE2B80 ; or al,al ; je 0xEB82D
              writer 0xEB819 ; wrmsr 0xEB82B ; helper contains out 70/in 71 and 72/73
              CMOS 0x98 = extended bank index 0x18, bit 0

Crosshair     gate 0xECF0C  mov ax,0143h ; call 0xE6F40 ; or al,al ; je 0xECF39
1207          writer 0xECF25 ; wrmsr 0xECF37
              CMOS 0x43 = standard bank, bit 0
```

The Award item table corroborates both, independently of the code:

| image | AMD title selector | record | status | cmosIndex | cmosMask |
|---|---|---|---|---:|---:|
| M2A-VM 5001 | `_EN_CODE` group 8 index 29 (`+0x5ED5` = "AMD Virtualization") | decoded 0x5000 member `+0x11D70` | `0x0000` | `0x98` | `0x0001` |
| Crosshair 1207 | group 8 index 169 (`+0x9CDF`) | `+0x12F12` | `0x0000` | `0x43` | `0x0001` |
| Crosshair 1103 | group 8 index 162 (`+0x9A50`) | `+0x12E19` | `0x0000` | `0x43` | `0x0001` |

The code-derived gate and the item record agree on the byte and mask in all
three cases.  That is a second, independent witness for the bit — not the
hardware flip.

### 4.3 Crosshair 1103: the item is present, the writer is not in the clear

1103's raw image contains **no** `mov ecx,0xC0010114` in either encoding, the
same 0x80000008-style feature test is absent from the clear, and the only AMD
evidence is the title and the item record.  The analyser does **not** hand back
the item record as an answer here; it refuses:

```
REFUSED_AMD_NO_SVM_CPUID
"the image carries an AMD SVM item title but no CPUID.80000001H:ECX[2] test
 and no VM_CR writer in the clear"
presence = visible
```

That is the honest verdict: the item exists (the string and the 25-byte record
both do), but the code path that writes `VM_CR` is not in the uncompressed
image.  It may be in a compressed member the analyser does not decode; the
refusal says so rather than inventing a value.  The record's `0x43/0x0001`
matches 1207, so there is no evidence of a revision change.

---

## 5. Does the vendor documentation corroborate the item? (AMD vocabulary)

The AMD item is **not** called "Intel(R) Virtualization Technology".  Three
spellings are measured, and the title grammar accepts the whole string only:

* **`AMD Virtualization`** — the Award builds (M2A-VM, Crosshair).  The string
  is followed by the help sentence "Enabling processor virtualization allows
  hardware facilitated capabilities …", which is a separate string and is not a
  title.
* **`Secure Virtual Machine Mode`** — the AMI build (M3A32); its help string is
  "Enable/Disable\rSecure Virtual Machine\rMode (SVM)".
* **`SVM Mode` / `SVM`** — the short forms some AMI AMD builds use.

Corroboration, with the AMD-specific title:

| board | vendor/community evidence | matches |
|---|---|---|
| M3A32-MVP Deluxe | Manual §4.4.3 CPU Configuration: **"Secure Virtual Machine Mode [Enabled]"**, help **"Enable/Disable Secure Virtual Machine Mode (SVM)"** ([manualzz](https://www.manualzz.com/doc/o/1yc2ms/asus-m3a32-mvp-deluxe-wifi-ap-motherboard-user-manual-managing-and-updating-your-bios#2), [manualowl](https://www.manualowl.com/m/Asus/M3A32-MVP-DELUXE-WIFI-AP/Manual/264157#3)) | **exact title** |
| M2A-VM | Xen-users archive, Feb 2008: *"Virtualization-Feature is available under 'Advanced / CPU Configuration'. It's called 'AMD Virtualization'"* ([archive](http://old-list-archives.xen.org/xen-users/2008-02/msg00339.html)) | **exact title** |
| Crosshair | ASUS release notes for 0802: *"Enable support for AMD Virtualization Technology function for Rev.G2 CPU"*; a Computerbase BIOS thread for the same release: *"There is one visible change in CPU Configuration. AMD Virtualization [Disabled] / [Enabled]"* ([Computerbase](https://www.computerbase.de/forum/threads/bios-sammelthread-fuer-die-m2-serie-von-asus-bitte-post-1-beachten.238066/page-29)) | **exact title** |
| Crosshair | ASUS Crosshair 1103 release note, shipped in the downloaded ZIP as `1103.txt`: **"3. Hidden virtualization Technilogy option when installed CPU does not support this feature."** ([ASUS support](https://www.asus.com/us/supportonly/crosshair/helpdesk_bios/)) | **hidden/absent lead, §6** |
| HP dv6000/dv9000 | **Correction.**  The brief and our external research carried "HP locks AMD-V with `SVMDIS\|LOCK`"; the decoded `sp48125` images **falsify** it.  The `Virtualization Technology` item exists (token `0x0120`), but its consumer writes MSR **`0xC0011000`** bit 12, and `VM_CR` (`0xC0010114`) appears nowhere in the 34 decoded modules or the raw 1 MiB.  This row is kept rather than deleted: what was believed, what the bytes show, and the evidence are in [`TRUSTEDCORE_VTX_ANALYSIS.md`](TRUSTEDCORE_VTX_ANALYSIS.md) §6. | **falsified** |

The Crosshair 1103 note is the direct lead the brief asked for, and it is quoted
above verbatim (including ASUS's typo "Technilogy").

---

## 6. Hidden versus absent on AMD

`Presence` keeps its Intel meaning: **visible** when the image's own string
table carries the item title, **hidden** when the code reads a token but no
title exists, **absent** when there is no item to hide.

| image | presence | reading |
|---|---|---|
| M2A-VM 5001/2302 | **visible** | title and record present |
| M3A32-MVP Deluxe | **visible** | `Secure Virtual Machine Mode` in the 0x21 string table |
| Crosshair 1207 | **visible** | title and record present |
| Crosshair 1103 | **visible** (refused for the code shape) | title and record present; the writer is not in the clear |
| NO_GATE fixtures | **absent** | no `VM_CR` writer at all |

### 6.1 The third category: CPU-capability-hidden

The Crosshair 1103 note says the option is **hidden when the installed CPU does
not support the feature**.  That is not the Intel `hidden` case (no title) and
not `absent` (no item): the item and its record exist, and the menu code hides
it at runtime after a CPUID capability test.  The M3A32 code shows the same
idea at the gate itself:

```
cpuid 80000001h ; bt cx,2 ; jae done
```

so a CPU without SVM never reaches the `VM_CR` write at all.  The analyser
records the capability test separately (`svm_cpuid_check` / `svm_cpuid_site`,
and `svm_cpuid_other_*` for the Award 80000008 test) and leaves `Presence` at
`visible`, because the item **is** in the image.  The user-facing distinction is:

* **visible + CPUID test** — the item is in the firmware and the firmware knows
  how to hide it on a CPU that cannot use it;
* **hidden** — the item's bit is read by the code but no title exists (the Intel
  MSI P45 case);
* **absent** — there is no item (the AMD `NO_GATE` case means there is no gate
  to hide, which is better).

### 6.2 What the bit map says, and its blindness

* **M3A32-MVP Deluxe**: the map is built from the image's own token inventory
  (119 claims, 165 call sites, complete), and the AMD gate's `0x4D`/bit 1 is
  **free**.  A token that decodes to the same bit would be treated as the same
  item (agreement), not a collision; a width-8 token that claims the whole byte
  **collides** and is refused (fixtures `ami_amd_map_collides` /
  `ami_amd_map_free_wide`).
* **M2A-VM and Crosshair**: the Award item-table map is **`UNKNOWN`**.  These
  builds have no `_ITEM.BIN` and the analyser does not follow their page table,
  so there is nothing to enumerate.  The collision check therefore runs but is
  blind — **blinder than on Intel Award**, where a located item table gives a
  free/collides verdict.
* **Blindness to the bit**: the map's collision test uses the same
  bank-absolute interval arithmetic as Intel.  Section 14.3 of the corpus
  validation measured that arithmetic: a wrong bit rule produced **0/787**
  collisions, a wrong width rule **787/787**, a wrong byte index 6/787.  The AMD
  map inherits exactly that: it corroborates the width, not the bit.  It is
  **as blind as Intel, and on Award AMD blinder** because there is no map at
  all.  This is stated, not papered over.

---

## 7. Consistency

* **Revision pairs (not ORIG/771).**  The ASUS downloads are releases, not the
  archive's ORIG/771 pairs:
  * M2A-VM 5001 vs 2302: both answer extended `0x18`/0, gate `cmos-imm`,
    `VM_CR=0x18`, `Presence=visible`.  Same bit, different build.  **[proved]**
  * Crosshair 1207 vs 1103: 1207 answers `0x43`/0 with `VM_CR=0x18`; 1103 has
    the same title and the same item record (`0x43`/`0x0001`) but no writer in
    the clear, so it refuses `AMD_NO_SVM_CPUID`.  No contradiction: the record
    agrees, the code witness is missing.
  * M3A32 has one release in this set; no pair.
* **Duplicate content.**  The two HP WPH files are **not** duplicates (645 224
  differing bytes in the first 1 MiB); neither is used as a duplicate check.
  Both decode to the same 34-module TrustedCore chain and both refuse
  `TC_GATE_NOT_VM_CR` (§8.1).
* **The archive we already own.**  `tmp/bios_all/` (1287 in-scope images) was
  searched for AMD-chipset boards: the 32 hits are nForce 610/630/7050/7100/
  7150 **LGA775** boards and unrelated name matches; there is **no** AMD
  690/770/780/790, no AM2/AM3 board and no K8/K10 image in the archive.  The
  round-9 corpus re-run confirms this: none of the 1288 Intel-era cores selects
  the AMD path, and all 1229 answers stayed byte-identical (§9).
* **CPU capability of the Kit.**  This is a validation caveat, not an analyser
  result: a board shipped with a Sempron/Athlon X2 SKU without SVM proves
  nothing about the item's existence.  The vendor documentation makes the trap
  explicit:
  * the M3A32 manual's own CPU Configuration screenshot shows an **"AMD
    Sempron(tm) Processor 3000"** — a Kit that may not support SVM — while the
    same page documents the `Secure Virtual Machine Mode` item
    ([manualowl](https://www.manualowl.com/m/Asus/M3A32-MVP-DELUXE-WIFI-AP/Manual/264157#3));
  * ASUS's Crosshair 0802 release note says *"Enable support for AMD
    Virtualization Technology function for Rev.G2 CPU (excluding Sampron)"*,
    and 1103 says the option is hidden when the installed CPU does not support
    it.  So a Crosshair with an early Sempron would show no item — not because
    the BIOS lacks it, but because the CPU does.
  * the M2A-VM 5001 release note is a beta for AM3 CPUs; the board's original
    AM2 Kit may be a Sempron/Athlon X2 without SVM.

  The analyser reports the firmware's own CPUID test (`svm_cpuid_check`), but
  the installed CPU is not known from the ROM; it must be checked on the
  machine.  A board that answers here is a statement about the firmware, not
  about the Kit that happened to ship with it.

---

## 8. The HP case: decoded, and not a `VM_CR` lock

The brief says HP reportedly sets **SVMDIS + LOCK**, making it the "genuinely
locked" case.  **The decoded bytes falsify that claim for these images** (it was
published here as external research marked **[unverified]**); the images decode,
and the answer is not "the core is unsupported".  Version 5 added
`VTX_CORE_PHOENIX_TRUSTEDCORE`; the full report
is [`TRUSTEDCORE_VTX_ANALYSIS.md`](TRUSTEDCORE_VTX_ANALYSIS.md).  What the
decoded bytes show on all three images (`30B7F43.WPH`, `SWinFlash/BIOS.WPH`,
the carved 1 MiB prefix):

* the `.WPH` is **a 1 MiB PhoenixBIOS 4.0 Release 6.1 flash image followed by
  the WinPhlash flasher's PE payload**; inside the image is a **34-module BCP
  chain** (`BCPSEGMENT`/`BCPSYS`, `BCPSYS+0x77` → `0xF9BA5`, `Prev` links),
  **21 modules LZINT** (`isPacked=5`, LHA `-lh5-` with an 8 KiB dictionary
  pre-filled with spaces) and 13 raw; all 21 decode;
* the setup item is a **Phoenix TEMPLAT code chain** (20-byte `Pick Field` at
  `T.00:0xBAD`), **not** an AMI setup token and **not** an Award 25-byte
  record; its title `Virtualization Technology` resolves through the `STRINGS`
  module's `0x1C` header and 2-byte pointer table, and its token is `0x0120`;
* the token's consumer is `B.01` decoded `0x1039`: `mov ax,0x0120;
  lcall F000:6B42; ... test eax,0xE00; mov ecx,0xC0011000; rdmsr;
  bts eax,12; wrmsr`.  The MSR is **`0xC0011000`**, the K7-era "microcode
  control" MSR, not `VM_CR`;
* a search of all 34 decoded modules **and** the raw 1 MiB finds **no**
  `mov ecx,0xC0010114` (5- or 6-byte encoding), **no** `14 01 01 C0` immediate,
  and no `0xC0010118` (`SVM_KEY`).

So the HP lock is **not merely unverified; these bytes do not contain it**.  The
`Virtualization Technology` item is real and its consumer is a CPU-feature
enable gated on a model/stepping whitelist, but it is not the `VM_CR` lock the
brief describes.  The analyser returns
**`REFUSED_TC_GATE_NOT_VM_CR`** with `token 0x0120 -> MSR 0xC0011000, not
VM_CR 0xC0010114`: a named structure, not a guess.  Whether some other HP
SoftPaq or a later build locks `SVMDIS` is **[not proved]** either way; these
three do not.

### 8.1 The new refusal, in one sentence

`REFUSED_TC_GATE_NOT_VM_CR` means: the TrustedCore container, its module chain
and its `Virtualization Technology` setup item were decoded, the item's token
was followed to the code that reads it, and that code writes an MSR that is not
`VM_CR` — so no `SVMDIS`/`LOCK` bit can be derived honestly from this image.

---

## 9. Intel unchanged

The round-9 corpus (1287 images, 1288 cores) was re-run with the AMD analyser:

```
python tools/bios/corpus_vtx_analyse.py \
    --manifest tmp/fc/manifest_all.json \
    --out tmp/fc9/results_amd.json --timeout 60
```

Compared field by field against `tmp/fc9/results_r9.json`:

* **1288 cores in, 1288 cores out; 1229 answers before and after; 0 missing.**
* **Every one of the 1229 answers has the same `verdict`, `reason`, `core`,
  `target`, `bank`, `cmos_index`, `cmos_bit`, `cmos_mask`, `setup_token`,
  `checksum_kind`, `coverage_*`, `presence`, `map_*` and `award_*` fields.**
* **Every value field present in both results is identical** (evidence facts,
  offsets, checksums, wording, map claims); the only difference is
  `version = 3 → 4`.
* **0 refusals changed reason.**  No old answer moved to AMD, and no old refusal
  became an answer.

This is the "do not weaken Intel" proof for this change: the AMD scan runs only
when no MSR-0x3A writer exists (AMI) or after the Award checksum and before the
Award item route, and it found no AMD evidence in any of the 1288 Intel-era
cores.

**Re-run after the K8/K10 gap fixes.**  The same manifest was run again with
the analyser that scans the decoded Award `0x5000` member and accepts the
second identity form, and compared against the pre-fix version-4 result
(`tmp/amd_batch/fc_amd.json`): **1287 rows / 1288 cores, 1229 answers, 0
summary-field differences, 0 common-value differences, 0 new value keys, 0
input files changed.**  Against the version-3 round-9 result the only
difference is still the same 13 `svm_*` keys on all 1288 cores.  The new
decoded-member scan therefore found no `VM_CR` writer in any Intel Award image
in the corpus, and neither the identity rule nor the generic-title rule can
run on an image without AMD evidence.

---

## 10. Fixtures and CI

The fixture matrix is **856 checks, 0 failures** (791 before the K8/K10 gap
fixes, 647 before the AMD work), and the C-vs-Python LH5 differential is
**123 parts byte-identical** (111 before the gap fixes, 75 before the AMD work)
because every new AMI fixture is decoded by both implementations.  New fixtures,
each with its negative control:

| fixture | proves | control |
|---|---|---|
| `ami_amd_token.rom` | the AMI token shape on a `VM_CR` writer: same four gates, same map, `0x18` | `ami_amd_gate_shape.rom` — bits 3/4 but no gate refuses `AMD_GATE_SHAPE` |
| `ami_amd_inline.rom` | the M3A32 inline shape: `CPUID.80000001H:ECX[2]`, CMOS 0x4D/1, `0x18`/`0x08`, gate value 0 | `ami_amd_read_only.rom` — a `VM_CR` read with no write refuses `AMD_NO_VM_CR_WRITER` |
| `ami_amd_no_gate.rom` | `NO_GATE` is positive: CPUID test, no `VM_CR` write, no CMOS bit | `ami_amd_no_cpuid.rom` — same AMD identity, no CPUID test, refuses `AMD_NO_SVM_CPUID` |
| `ami_amd_checksum_not_cover.rom` | a gate byte inside the exclusion table refuses `AMD_CHECKSUM_NOT_COVER` | `ami_amd_inline.rom` — the same shape at 0x4D is covered and answers |
| `ami_amd_ambiguous.rom` | two `VM_CR` writers with different gates refuse `AMD_AMBIGUOUS_WRITER` | `ami_amd_inline.rom` — one writer answers |
| `ami_amd_map_collides.rom` | the collision check on AMD: a width-8 token claiming 0x4D overlaps bit 1 | `ami_amd_map_free_wide.rom` — the same token at 0x4E answers |
| `ami_amd_title_svm.rom` | the `SVM Mode` spelling is a title | `ami_amd_help_only.rom` — the help sentence is not a title |
| `award_amd.rom` / `award_amd_std.rom` | Award's direct call gate, extended 0x98→0x18 and standard 0x43, both `0x18` | `award_amd_no_cpuid.rom` refuses `AMD_NO_SVM_CPUID` |
| `award_amd_no_gate.rom` | NO_GATE on the Award core | `award_amd_no_cpuid.rom` |
| `award_amd_title_secure.rom` | `Secure Virtual Machine Mode` is a title on the Award core | the help-only fixture above |
| `ami_amd_no_gate_title.rom` | identity from the decoded `0x21` AMD title: CPUID test + title + no writer answers `NO_GATE` (the ALiveNF6G-DVI shape, no `AuthenticAMD`) | `ami_amd_no_cpuid_test.rom` (title, no CPUID test, refuses) and `ami_amd_no_gate_no_title.rom` (CPUID test, no title, refuses while recording `svm_cpuid_check=1`) |
| `ami_amd_no_gate_help_title.rom` | the same title inside a help sentence is not identity | refuses `AMI_NO_WRITER` |
| `award_amd_member_writer.rom` | the `VM_CR` writer inside the decoded `0x5000` member, generic `Virtualization Technology` title, answers extended `0x18`/0 | `award_amd_other_member.rom` (the same writer in `_EN_CODE.BIN` is not found) and `award_amd_generic_no_writer.rom` (generic title with no writer refuses, not `NO_GATE`) |

The title grammar update also reached the Python reference
(`tools/bios/award_item.py` `title_is_vtx`), so the real-ROM scripts and the C
analyser use the same AMD spellings.

---

## 11. What remains unproven

1. **The flip.**  No CMOS bit was written on any board.  Every AMD answer is a
   derived gate, not a confirmation.  The confirmation is still the flip plus a
   cold boot and `rdmsr(0xC0010114)` / `EFER.SVME`.
2. **The HP lock.**  Not in these three images: the TrustedCore container and
   its `Virtualization Technology` item decode, but the item writes MSR
   `0xC0011000` bit 12, not `VM_CR` (`docs/TRUSTEDCORE_VTX_ANALYSIS.md` §6).
   The item's token→CMOS map is not decoded, so even a `VM_CR`-writing
   TrustedCore image would stop at `REFUSED_TC_TOKEN_UNRESOLVED`.
3. **The Award AMD map.**  `UNKNOWN` for M2A-VM and Crosshair because the
   analyser does not follow their item-table page layout; the collision check is
   therefore blind there.
4. **The Kit CPUs.**  A board whose Kit ships with a Sempron/Athlon X2 without
   SVM proves nothing about the item; the ROM's own CPUID test is reported, but
   the installed CPU is a machine fact.
5. **The CPUID 80000008 test on the Award builds.**  It precedes the gate but is
   not the architectural SVM bit; the analyser records it as
   `svm_cpuid_other_*` and does **not** claim it proves SVM capability.
6. **The Crosshair 1103 writer.**  The item record and title exist; the writer
   is not in the clear, so the answer is a refusal, not a derived bit.
7. **The `VM_CR` reset value assumption.**  `SvmCrValueExpected` reconstructs
   the value from the manipulated bits, assuming the untoched bits reset to 0
   as the AMD APM states.  The writer's read-modify-write means the actual
   value depends on the reset state; the field is the predicted value, not a
   measured MSR value.
8. **The Gigabyte `mov si` gate, and the ALive cold boot.**  The K8/K10 Award
   batch's writer is now found in the decoded `0x5000` member and its two
   `VM_CR` paths (`0x08`/`0x18`) are reconstructed, but the gate operand is a
   `BE imm16` setup reader whose encoding is not decoded, so no bit is claimed
   for those boards.  The seven ALive answers are `NO_GATE` (no bit at all);
   both need the same silicon confirmation as item 1.

---

## 12. Reproduction

```
# the AMD corpus driver: hashes, one analyse per image, JSON + Markdown
python tmp/amd/run_amd.py

# one image, every derived field
python tools/bios/corpus_vtx_analyse.py --manifest <one-entry.json> --out r.json
work/Sse42HvDxe_amd/tools/bios/vtx_rom_analyse_cli.exe analyse <rom>

# the fixture matrix (what CI runs)
python tools/bios/test_vtx_analyser.py

# the Intel regression (round-9 corpus)
python tools/bios/corpus_vtx_analyse.py \
    --manifest tmp/fc/manifest_all.json \
    --out tmp/fc9/results_amd.json --timeout 60
```

## History notes

* Batch follow-up (2026-12-09): the 33-package K8/K10 batch results in
  [`AMD_SVM_K8K10_BATCH_2026.md`](AMD_SVM_K8K10_BATCH_2026.md) were added to §0.

## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-09 | ffa4d29 | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | 58e24b2 | feat(bios): Phoenix/TrustedCore core, LZINT and the TEMPLAT gate |
| 2026-12-09 | c8df692 | fix(bios): close the two AMD gaps the K8/K10 batch named |
| 2026-12-09 | 2487d1c | docs(bios): K8/K10 batch - 34 ROMs, 9 answers, two named AMD gaps |
| 2026-12-09 | 4f62ecc | feat(bios): AMD SVM target (VM_CR) with token, direct and inline gates |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
