# Community research: how these boards expose (or hide) the VT-x CMOS item

**Status.** Research only. No analyser change, no gate relaxed, no ROM or archive
committed. The corpus is `tmp/bios_all/` (a junction to `E:`); nothing in it was
written.

**Inputs.** `docs/VTX_ROM_CORPUS_ROUND8.csv` (1288 rows, branch
`bios/full-corpus`) and `docs/VTX_ROM_CORPUS_VALIDATION.md`
section 13 ("Round 8 - the whole archive: 1228 of 1287 answer, 59 refuse"). The
per-board lists below were produced by grouping the CSV's own
`reason`/`vendor`/`board`/`chipset` columns; no board was added from memory.

**Labelling.** *Proved* = stated by a source we opened, or read out of the image
by the analyser. *Inferred* = a reading of evidence that the source does not
itself state. *Unproved* = no evidence either way. Community reports are
menu-level: **no source found gives a CMOS byte/bit for any board here**, so no
derivation is confirmed at bit level by this research.

**Access.** Pages behind a bot check are marked *[excerpt]*: the quotation is the
search engine's excerpt of that URL, not a page we rendered. Vendor PDFs were
downloaded and grepped locally (pypdf), so those quotes are from the document
itself.

---

## 1. The board lists per refusal reason (from the CSV)

Totals reconcile exactly with section 13.3: 28 + 11 + 10 + 6 + 2 + 2 = 59
images. "Images" is CSV rows; the one two-core file (`ecs/MCP73VT-PM`) answers
twice and is not in any refusal group.

### 1.1 `REFUSED_AMI_NO_CROSS_CHECK` - 28 images, 10 boards, 3 vendors

| vendor | board (CSV label) | chipset | images | builds in the corpus | derived, unconfirmed |
|---|---|---|---:|---|---|
| asus | P5W DH Deluxe | 975X | 8 | 2801 (1); 3001 (3); 3002 (4), split over `asus/P5W-DH-Deluxe.zip` and `asus/P5W_DH_Deluxe.zip` | extended `0x37` / bit 4 / `0x0010` |
| asus | P5W_DH | 975X | 4 | 0205 (771+ORIG), 0323 (771+ORIG) | extended `0x57` / bit 5 / `0x0020` |
| asus | P5W | 975X | 2 | 0501 (771+ORIG) | extended `0x37` / bit 4 / `0x0010` |
| asus | P5B-VM (V-5G965) | G965 | 2 | A0109-00.ROM (771+ORIG) | extended `0x2F` / bit 5 / `0x0020` |
| asus | P5KC | P35 | 2 | 0903 (771+ORIG) | extended `0x4E` / bit 6 / `0x0040` |
| asus | P5N32-SLI SE Deluxe | nForce 590 SLI | 2 | 0901 (771+ORIG) | extended `0x4C` / bit 3 / `0x0008` |
| asus | P5N7A-VM | GeForce 9300 | 2 | 0519 (771+ORIG) | extended `0x34` / bit 7 / `0x0080` |
| asus | P5Q | P45 | 2 | 2209 (771+ORIG) | extended `0x2F` / bit 6 / `0x0040` |
| biostar | GF7050V-M7 SE Ver. 6.x | nForce | 2 | N73VM724.BSB (771+ORIG) | extended `0x27` / bit 1 / `0x0002` |
| zotac | GeForce 9300-ITX-WiFi | GeForce 9300 | 2 | 9300-K-E.rom (771+ORIG), archive `zotac/GF9300-K-E.zip` | extended `0x28` / bit 1 / `0x0002` |

Notes.

* The CSV distinguishes three ASUS 975X labels. `P5W DH Deluxe` (8) is the
  retail board; `P5W_DH` (4) is the archive `asus/P5W_DH.zip`, whose members sit
  under directories named `pro4000_e0205_cq7_1/` and `pro4000_e0323_cq6_1/`
  (BIOS 0205 and 0323); `P5W` (2) is BIOS 0501. Whether `pro4000_*` is an ASUS
  project name for the same board is **[inferred]**, not proved by the CSV.
* The Zotac label `GeForce 9300-ITX-WiFi` covers **two** archives and 4 images:
  `zotac/GF9300-K-E.zip` (2, both refused at the width gate) and
  `zotac/GF9300-I-E.zip` (2, both answer, standard `0x44`/4). A separate label,
  `GeForce 9300-ITX WiFi` (with a space), also answers, and `GF9300-A-E`/`-D-E`
  answer at standard `0x44`/4. So only the `K-E` build stops at the gate - it
  is also the only one whose derived bank is extended, not standard.
* The P5KC label is similar: BIOS **0903** (2 images) refuses, while 1001,
  1105, 1203 and 1303 (8 images) answer. The refusal is a property of that
  revision, not of the board.
* MSI version numbers in parentheses throughout this document are
  **[inferred]** from MSI's file naming (`A<model>IMS.<ver>` -> v`<ver>`);
  the build string itself is read from the CSV.

### 1.2 `REFUSED_AMI_NO_ITEM_STRING` - 11 images, 5 boards, 1 vendor

| vendor | board | images | builds | derived, unconfirmed |
|---|---|---:|---|---|
| msi | MSI G31M3-L V2 / G31M3-LS V2 | 3 | A7529IMS.280-45nm, A7529IMS.280-65nm (771); A7529IMS.280 (ORIG) | extended `0x3C` / bit 1 / `0x0002` |
| msi | P45 Neo2 | 2 | A7512IMS.340 (v3.4, final release) | extended `0x5D` / bit 6 / `0x0040` |
| msi | P45 Platinum | 2 | A7512IMS.160 (v1.6) | extended `0x5E` / bit 6 / `0x0040` |
| msi | P45 diamond | 2 | A7516IMS.150 (v1.5) | extended `0x65` / bit 7 / `0x0080` |
| msi | P6N SLI | 2 | A7350NMS.270 (v2.7) | extended `0x45` / bit 4 / `0x0010` |

### 1.3 `REFUSED_AMI_NO_CHECKSUM` - 10 images, 5 boards, 1 vendor

| vendor | board | images | builds | derived, unconfirmed |
|---|---|---:|---|---|
| biostar | G41-M7 V6.x | 2 | G41AM803.BSS (771+ORIG) | extended `0x34` / bit 3 / `0x0008` |
| biostar | G41-M7 V7.x | 2 | G41AM809.BSS (771+ORIG) | extended `0x36` / bit 0 / `0x0001` |
| biostar | G41D3C Ver. 7.x | 2 | G41SN824.BSS (771+ORIG) | extended `0x34` / bit 5 / `0x0020` |
| biostar | T41 HD Ver. 6.x | 2 | G41BA922.BST (771+ORIG) | extended `0x35` / bit 1 / `0x0002` |
| biostar | T41-A7 Ver. 6.x | 2 | G41AA828.BST (771+ORIG) | extended `0x34` / bit 7 / `0x0080` |

### 1.4 `REFUSED_AWARD_AMBIGUOUS_ITEM` - 6 images, 3 boards, 2 vendors

| vendor | board | chipset | images | build | derived, unconfirmed |
|---|---|---|---:|---|---|
| ecs | P965T-A(V1.x) | 965P | 2 | P65A830.BIN (771+ORIG) | standard `0x44` / bit 4 / `0x0010` |
| ecs | PX1(V1.0B) | 965P | 2 | PX1830.bin (771+ORIG) | standard `0x44` / bit 4 / `0x0010` |
| msi | MS-7525 (BOSTON) rev 1.0 | (empty) | 2 | `MS-7525 VER1.0_5.31 Rev. A.bin` (771+ORIG) | standard `0x44` / bit 4 / `0x0010` |

### 1.5 `REFUSED_AWARD_NO_ITEM` - 2 images, 1 board, 1 vendor

| vendor | board | chipset | images | build |
|---|---|---|---:|---|
| ecs | NF650iSLIT-A(V1.0) | NVIDIA | 2 | SD650B04.BIN (771+ORIG) |

### 1.6 For completeness: `REFUSED_AMI_BAD_CHAIN` - 2 images, 2 boards

`Asus P5B-MX/WiFi-AP` ORIG and `Asus P5B-VM` ORIG. Section 13.3.5: the part
chain points into data; the 771 copies of the same BIOS answer. These are image
defects, not VT-x negatives, and are not in the task's five groups.

---

## 2. Per-family: what the community says

### 2.1 ASUS P5W / P5W DH Deluxe / P5W_DH (975X, ICH7R) - 14 images

**Exposed, in `Advanced -> CPU Configuration`, named "Virtualization
Technology". [proved]** The P5W DH Deluxe user manual (ASUS E2557, 212 pages)
shows the CPU Configuration screen with
`Virtualization Technology  [Enabled]`, and no other VT spelling occurs in the
document.

**It was there but locked in the field. [proved]** Two independent first-hand
reports:

* SweClockers, 2007-01-01 12:29, thread "Stänga av Virtualization i Bios":
  "Jag har ett Asus P5W DH Deluxe och kan ej Disablea "Virtualization
  Technology" den e låst. Btw har 1707 Bios". A reply the same day:
  "Samma på mitt mobo med 1707. (Med E6600)".
* HWUpgrade thread (Italian), page 54, BIOS 1707: "ho visto che nel bios la voce
  Virtualization Technology è settata su [Disabled] ed è in grigio, non
  modificabile ... Ho la versione 1707." The reply gives the unlock method:
  "Per fare in modo che il settaggio "virtualization technology" possa essere
  modificabile devi entrare nel bios subito all'accensione del computer (cold
  boot)." *[excerpt]* - the page returns 403/CAPTCHA to a direct fetch.

**CPU check.** The second reporter in that thread ran an E6600 - his signature
reads "Asus P5W-DH Deluxe (1707 BIOS, rev 1.04G), Conroe E6600" - so the greyed
state is a firmware/UI lock, not CPU detection. [proved for E6600]

**Implication.** The item exists in the P5W DH Deluxe BIOS and is a plain CMOS
setup item; the cold-boot quirk is about when the menu lets you edit it, not
whether the record exists. This is consistent with the derived extended
`0x37`/4, but says nothing about the bit.

`P5W_DH` (0205/0323) and `P5W` (0501) have no separate community source; the
`P5W` manual (ASUS, page 100 of the P5W user manual) also shows
`Virtualization Technology [Enabled]` under `4.4.4 CPU Configuration`.
*[excerpt]* (manualowl returns 403 to a direct fetch).

### 2.2 ASUS P5B-VM (V-5G965) - 2 images (BIOS A0109-00)

**Exposed but greyed on an early BIOS. [proved, item-level]** Xen-users,
2006-11-14, relaying an ASUS VIP forum post: "I have an Intel Conroe E6700 and
my BIOS (v0405) does have a "Vanderpool" setting in the CPU menu. It is set to
"enabled", however it is greyed out." The same mail asks whether the board
supports VT at all; the answer is a user guess ("I'm guessing the latter"), not
a vendor statement - so *the item's existence* is proved, *its effect* is not.

**Manual.** The P5B-VM user manual (ASUS E2642, 101 pages) documents the CPU
Configuration page and contains **no** VT or Vanderpool entry at all. A manual
can omit a hidden item; this is a reminder that "not in the manual" is not
"not in the firmware".

**CPU check.** E6700 has VT-x; the 2006 report is therefore not a non-VT-CPU
artefact.

### 2.3 ASUS P5KC (P35) - 2 images (BIOS 0903)

**Exposed as "Vanderpool Technology", under `Advanced -> CPU Configuration`.
[proved]** The P5KC user manual (ASUS E3155, 154 pages) prints the CPU
Configuration screen with `Vanderpool Technology  [Enabled]` and
`Configuration options: [Enabled] [Disabled]`.

**First-hand field reports.** AnandTech, 2011-06-14, "Best BIOS configuration
for an ASUS P5KC?" lists `Other CPU Settings: ... Vanderpool Technology: Auto`,
and the follow-up post sets `Vanderpool Technology: Disabled`. ComputerBase
thread (BIOS dated 25/06/08) lists `CPU Settings / Vanderpool Technology
[Enabled]`. *[excerpt]*

**Implication.** The menu title is the *Vanderpool* spelling, not "Intel(R)
Virtualization Tech" - exactly the spelling our grammar already accepts, and
exactly the kind of title the corpus's `P5K`/`P5KC` family carries. Consistent
with the derived extended `0x4E`/6; the bit remains unconfirmed. The corpus's
own answering P5KC revisions put the item at `0x4E` bit 4 (1001) and bit 5
(1105/1203/1303), while 0903 derives bit 6 - see the sibling-revision warning
in section 3.

### 2.4 ASUS P5N32-SLI SE Deluxe (nForce 590 SLI) - 2 images (BIOS 0901)

**Exposed, enabled by default, and locked after a warm boot. [proved]** Tom's
Hardware Forum, 2006-10-25: "I have a P5N32-SLI SE board and was wondering how
to disable Virtualization Technology in the BIOS. It shows it being enabled and
i am unable to even select it. The option is a grayish color in the BIOS." The
reply, 2006-10-26: "To disable the virtualization you have to change it in BIOS
while you just TURN ON (Cold boot) your PC not from RESTARTING your PC. This
facilities is locked when it passed the cold boot."

An Overclockers.com build thread for the same board lists
`CPU Configuration: ... Virtualization Technology: Enabled`. *[excerpt]*

**Implication.** Same cold-boot behaviour as the P5W DH Deluxe - two ASUS boards,
two chipsets, one firmware idiom. The item exists and the field report sees it
Enabled, which is consistent with the derived extended `0x4C`/3.

### 2.5 ASUS P5N7A-VM (GeForce 9300) - 2 images (BIOS 0519)

**Exposed, in `Advanced -> CPU Configuration`, named "Intel(R) Virtualization
Tech". [proved]** The P5N7A-VM user manual (ASUS E3921, 112 pages): "Intel(R)
Virtualization Tech [Enabled] Allows you to enables or disables Intel
Virtualization Technology." (the `[Enabled]` is the value the manual's screen
shot shows, not a stated default). Consistent with the derived extended
`0x34`/7.

### 2.6 ASUS P5Q (P45) - 2 images (BIOS 2209)

**Exposed, in `Advanced -> CPU Configuration`, named "Intel(R) Virtualization
Tech". [proved]** The P5Q user manual (ASUS E3790, 184 pages): "Intel(R)
Virtualization Tech [Enabled] The Intel Virtualization Technology allows a
hardware platform to run multiple operating systems separately and
simultaneously ... Configuration options: [Disabled] [Enabled]".

A community BIOS template for the P5Q/P5Q Pro/P5Q-E (HardwareLuxx sammelthread,
part 5) reproduces the same screen: `Advanced - CPU Configuration: ... Intel (R)
Virtualization Tech [Enabled]`, and its settings guide recommends Disabled for
rootkit hardening. Consistent with the derived extended `0x2F`/6.

### 2.7 Biostar GF7050V-M7 SE Ver. 6.x (nForce) - 2 images (N73VM724.BSB)

**Exposed, `Advanced -> CPU Configuration`, named "Intel(R) Virtualization
Tech", default Enabled. [proved]** Biostar's own BIOS manual for this board
(36 pages) shows the CPU Configuration screen with
`Intel(R) Virtualization Tech  [Enabled]` and the text "Options: Enabled
(Default) / Disabled".

**Implication.** A vendor document saying the default is Enabled is the closest
thing in this corpus to a statement about the *value* a fresh CMOS would hold,
although it still does not give the byte. Consistent with the derived extended
`0x27`/1.

### 2.8 Zotac GeForce 9300-ITX-WiFi (GeForce 9300) - 2 images (9300-K-E.rom)

**Exposed, `Advanced -> CPU Configuration`, named "Intel(R) Virtualization
Tech". [proved, manual-level]** The Zotac GeForce 9300-ITX/9400-ITX manual,
Advanced Menu / CPU Configuration: "Intel(R) Virtualization Tech - When enable,
a VMM can utilize the additional HW caps, provided by Intel Virtualization
Tech." *[excerpt]* - the manual host returns 401/468 to a direct fetch.

**A field report for the WiFi variant.** Hackintosh-Forum thread "Zotac 9300-ITX
WiFi Installation" lists the BIOS settings for "ZOTAC GeForce 9300-ITX-WiFi
GF9300-G-E" as `Advanced BIOS Features: >CPU Feature: C1E Function [Enabled]
Virtualization Technology [Enabled]`. *[excerpt]* - the forum returns 403.

**Note.** The two spellings differ ("Intel(R) Virtualization Tech" in the
manual, "Virtualization Technology" in the field report). Both are accepted by
the grammar; the difference is probably BIOS revision, which we cannot pin
without the field report's version. Consistent with the derived extended
`0x28`/1.

### 2.9 MSI G31M3-L V2 / G31M3-LS V2 - 3 images (A7529IMS.280)

**Not exposed: MSI says the option cannot be found in the BIOS. [proved]** MSI
forum thread "Enable Virtualization BIOS option", page 2, G31M3-L V2 user:
"So if I used a CPU with VT support, the mainboard (G31M3-L V2) will support it
also? Can I find the VT option in BIOS also?" MSI moderator: "It should." ...
"Can I find the VT option in BIOS also?" - "No." Same moderator: "Virtualization
support should be automatically enabled in BIOS Setup on your board, if a
processor is installed that supports virtualization."

**Manual agrees.** The MSI G31M3-L V2 user manual (MS-7529 v1.1, 108 pages)
contains **zero** occurrences of "virtualiz"/"Vanderpool" - no VT entry in the
BIOS chapter.

**CPU check - this is the cautionary case.** The thread's CPU was a Core 2 Duo
E7500, and the moderator established that only the SLGTE sSpec has VT; the
SLB9Z does not, and the user's CPU turned out to be the non-VT one ("I checked
my CPU, and it doesn't support VT ... SecurAble ... says NO"). So every "VT
doesn't work" observation in that thread is worthless as board evidence; only
the menu answer ("No") stands, and it is a statement about visibility.

### 2.10 MSI P45 Platinum - 2 images (A7512IMS.160, v1.6)

**Not in v1.6; visible from v1.7b9. [proved]** MSI forum, 2009-11-20, "P45
Platinum + Q9550: HT and VT Question": the owner writes "mainboard: msi p45
platinum @ BIOS v1.6 ... The q9550 cpu has HT (Hyper-Threading) and VT
(Virtualization) but i cannot use them, because i cannot enable them from bios.
i don't have any option regarding HT and VT". MSI moderator: "This feature
should be automatically enabled. If it isn't, clear CMOS with your CPU unplugged
from A/C power and load "Optimized Defaults" in BIOS Setup." and, about the
1.7b9 beta: "The Virtualization Option is visible and accessible in that BIOS
Version."

**CPU check.** Q9550 has VT-x, so the v1.6 complaint is not a non-VT-CPU
artefact. (The same moderator corrects the owner's other claim: "No, this CPU
does not support HT".)

### 2.11 MSI P45 Diamond - 2 images (A7516IMS.150, v1.5)

**No evidence of an item, at manual level. [proved-negative, manual]** The MSI
P45 Diamond manual (MS-7516 v1.X, 146 pages) contains no "virtualiz" occurrence
outside the X-Fi audio appendix. No forum thread was found for this board.

### 2.12 MSI P45 Neo2 - 2 images (A7512IMS.340, v3.4 - the latest final)

**Not visible in v3.4; the option was added in v3.5b1 and the added title is
"Intel Virtualization Technology". [proved]** MSI forum thread "P45 NEO 2 -
Core 2 Quad Q9300 - Virtualization problem": the owner (P45 Neo2, Q9300) writes
"I am not able to select the virtualization option in the bios, this option
should be available after the latest bios update", and is told he is already on
v3.4 ("The BIOS Archive you downloaded (7512v34.zip) contains BIOS Version v3.4
which you are actually already using"). MSI moderator: "Virtualization should be
automatically enabled in BIOS Setup, even though the actual option is not
visible to you. So please unplug your PSU from A/C power and clear CMOS. Then
load "Optimized Defaults" in BIOS. The Virtualization Feature should now be
enabled." ... "The virtualization option was made accessible to users in BIOS
vA7512IMS.351 [v3.5b1]." The owner then flashes the beta: "now i flashed the
bios with the beta from the forum (this worked like a charm)".

The changelog wording is quoted on Coolaler (Chinese forum) for the same
release: "A7512IMS.351 4/2009 ... 更新Add Intel Virtualization Technology that
customer can enable or disable it." *[excerpt]*

**CPU check.** Q9300 has VT-x.

### 2.13 MSI P6N SLI - 2 images (A7350NMS.270, v2.7)

**No evidence of an item. [proved-negative, manual]** The MSI P6N SLI manual
(MS-7350 v1.X, 108 pages) contains **zero** "virtualiz" occurrences. The iXBT
Labs review of the MSI P6N SLI (2007-10-22) tabulates the BIOS CPU features it
lists as "Execute bit support, Set Limit CPUID to 3, EIST"; no VT entry appears
in the excerpt, though a feature table can be truncated. *[excerpt]* No
first-hand VT report for this board was found.

### 2.14 Biostar G41-M7 V6.x / V7.x, G41D3C, T41 HD, T41-A7 - 10 images

**G41-M7: exposed, `Advanced -> CPU Configuration`, "Intel(R) Virtualization
Tech", default Enabled. [proved]** Biostar G41-M7 BIOS manual (30 pages):
`Intel(R) Virtualization Tech  [Enabled]` in the CPU Configuration screen;
"Options: Enabled (Default) / Disabled".

**G41D3C: same item. [proved, manual-level]** Biostar G41D3C BIOS manual page 9
repeats the identical block ("Intel(R) Virtualization Tech ... Options: Enabled
(Default) / Disabled"). *[excerpt]* - manual host returns 403.

**T41 HD / T41-A7: the board manual only lists "Virtualization Technology" as a
supported CPU feature. [proved]** The T41 HD and T41-A7 setup manuals (55 and 57
pages) carry "Supports ... Virtualization Technology" in the specification
table; they are setup manuals, not BIOS manuals, and contain no BIOS item page.
No T41-specific BIOS-manual page was obtained.

**Implication.** Biostar's G41/T41 generation exposes the item in the same menu
slot and spells it "Intel(R) Virtualization Tech", which is the spelling our
grammar carries. All five boards' derived bits are in that family; none is
confirmed at bit level.

### 2.15 ECS P965T-A / PX1 (965P, Award) - 4 images

**Both expose a "Vanderpool" item. [proved, manual-level]**

* ECS P965T-A manual page 37, "Advanced BIOS Features": "Intel Vanderpool
  Technology (Enabled) When enabled, a VMM can utilize the additional hardware
  capabilities provided by Vandorpool Technology." *[excerpt]*
* ECS PX1 Extreme manual, "3.3-2 Advanced BIOS Features": "CPU Feature (Press
  Enter) ... Execute Disable Bit ... Vanderpool Technology - This item shows
  only if the CPU supports. ... Vanderpool Technology (Enabled) When enabled, a
  VMM can utilize the additional hardware ..." *[excerpt]*

The PX1 manual's "This item shows only if the CPU supports" is the vendor
statement of the rule the ASRock manual states explicitly: "This option will be
hidden if the installed CPU does not support Intel Virtualization Technology"
(ASRock IMB-170 manual). **Hidden at runtime is not absent from the image** -
the title string is still in the ROM, which is what our analyser searches. That
distinction matters for section 1.2 and for the MSI true negatives.

### 2.16 MSI MS-7525 (BOSTON) rev 1.0 (HP OEM, Award) - 2 images

**Exposed under the Power menu, titled "Intel Virtualization Technology".
[proved]** BIOS-Mods forum, 2009-12-29, thread "MSI MS-7525 (Boston)" (HP
DX2420, BIOS 5.22): the administrator who opened the BIOS for editing writes
"there werent anything wortwhile to unlock, just some extra drive information.
there were no overclocking options at all and it seems that VT is already
available under the power menu (Intel Virtualization Technology). Remember that
for VT to enable, you have to have a CPU that supports VT and an OS that
supports VT."

**Implication.** An independent, first-hand menu observation that the item
exists - on the board where our analyser finds two candidate title strings and
one record (`0x44`/bit 4). It cannot arbitrate between the two, because on this
board both candidates are spelled `Virtualization Technology` (section 13.3.4:
groups 10/9 and 16/135); it only confirms that a real VT item is present. The
bit itself is still unconfirmed.

### 2.17 ECS NF650iSLIT-A(V1.0) (nForce 650i, Award) - 2 images

**Unresolved.** No BIOS manual page, review BIOS table, or forum report showing
whether this board's setup exposes a "Vanderpool"/"Virtualization" item could be
opened. The ECS manual is hosted on manualzz, which renders only its table of
contents to a fetcher; the ECS site's own manual file was not located. **The
true negative of section 13.3.6 is therefore not externally corroborated by this
research** - it remains an image-level finding (string present in the pool, no
record), which is stronger evidence than anything found on the web anyway.

---

## 3. Cross-check against our derivation

The question each row answers: *does the community/manual evidence show the item
exists in that board's BIOS?* It cannot confirm the bit; it can only corroborate
that a real setup item exists at all, which is the premise of the derivation.

| board | our derived (unconfirmed) | external evidence | consistent? |
|---|---|---|---|
| P5W DH Deluxe | ext `0x37`/4 | manual item; 2 field reports (locked, cold-boot) | **yes** |
| P5W_DH | ext `0x57`/5 | none for 0205/0323 | unknown |
| P5W | ext `0x37`/4 | P5W manual item | **yes** |
| P5B-VM (V-5G965) | ext `0x2F`/5 | ASUS VIP forum relay (v0405, greyed "Vanderpool") | **yes** |
| P5KC | ext `0x4E`/6 | manual + 2 field reports ("Vanderpool Technology") | **yes** |
| P5N32-SLI SE Deluxe | ext `0x4C`/3 | Tom's 2006 (enabled, locked) + build thread | **yes** |
| P5N7A-VM | ext `0x34`/7 | manual item | **yes** |
| P5Q | ext `0x2F`/6 | manual + HardwareLuxx template | **yes** |
| Biostar GF7050V-M7 SE | ext `0x27`/1 | Biostar BIOS manual, default Enabled | **yes** |
| Zotac 9300-ITX-WiFi | ext `0x28`/1 | manual item + hackintosh settings list | **yes** |
| MSI G31M3-L V2 | ext `0x3C`/1 | MSI: option *not* in BIOS; manual silent | item absent (consistent with refusal) |
| MSI P45 Platinum | ext `0x5E`/6 | v1.6 no item; v1.7b9 item visible | item absent **in this build** |
| MSI P45 Diamond | ext `0x65`/7 | manual silent | no evidence |
| MSI P45 Neo2 | ext `0x5D`/6 | v3.4 hidden; v3.5b1 item added | item absent **in this build** |
| MSI P6N SLI | ext `0x45`/4 | manual silent; review table silent | no evidence |
| Biostar G41-M7 V6/V7 | ext `0x34`/3, `0x36`/0 | manual item, default Enabled | **yes** (item) |
| Biostar G41D3C | ext `0x34`/5 | manual item | **yes** (item) |
| Biostar T41 HD / T41-A7 | ext `0x35`/1, `0x34`/7 | spec sheet only | weak |
| ECS P965T-A | `0x44`/4 (ambiguous) | manual "Intel Vanderpool Technology" | **yes** (item) |
| ECS PX1 | `0x44`/4 (ambiguous) | manual "Vanderpool Technology" | **yes** (item) |
| MSI MS-7525 | `0x44`/4 (ambiguous) | bios-mods: item under Power menu | **yes** (item) |
| ECS NF650iSLIT-A | none (true negative) | none found | unknown |

**What the corroboration buys.** For the 28-image width-gate group and the
10-image checksum group, the derivation is *not* inventing an item: every board
in those groups for which a source exists has a documented VT setup entry, and
in every case the documented menu name is one the grammar already accepts. The
derivation's premise therefore survives; the specific byte/bit does not get
external support, and cannot, because no source publishes a CMOS map.

**What it does not buy.** No row above distinguishes bit 4 from bit 6, or byte
`0x37` from `0x57`. The `P5W` vs `P5W_DH` difference (`0x37`/4 vs `0x57`/5) is a
good example: both are 975X ASUS boards with the same menu item, so the menu
evidence cannot arbitrate between two derived bits. Only an image-level or
hardware-level check can.

**Sibling revisions inside the corpus - a bit-stability warning.** Two of the
refusing labels have answering revisions of the same board in the same archive,
and they show the bit moving between releases:

| board | revision | result | derived |
|---|---|---|---|
| P5KC | 0903 | refused (width gate) | ext `0x4E` / bit 6 |
| P5KC | 1001 | answers | ext `0x4E` / bit 4 |
| P5KC | 1105, 1203, 1303 | answer | ext `0x4E` / bit 5 |
| P5B-VM (V-5G965) | A0109-00 | refused (width gate) | ext `0x2F` / bit 5 |
| P5B-VM | 1004 | answers | ext `0x2F` / bit 4 |

The byte is stable; the bit is not. That cuts both ways and must be said
plainly: (a) it is a further reason the width gate's refusal is defensible -
the bit 0903 would hand back matches no answering revision of its own board -
and (b) it means a community report that "the item exists" can never confirm a
bit, because the bit is revision-specific even within one archive. It also
forbids transferring a derived bit from an answering revision to a refusing
one, which is the temptation this cross-check exists to resist.

The rest of the width-gate group has no answering sibling: every image of
`P5W DH Deluxe`, `P5W`, `P5W_DH`, `P5N32-SLI SE Deluxe`, `P5N7A-VM` and `P5Q`
refuses, and the Zotac `K-E` build is the only member of its archive that
reaches the gate (its `-A-E`/`-D-E`/`-I-E` siblings answer in the *standard*
bank, so they are a different codebase, not a sibling revision).

**Title-spelling map (what the grammar accepts, from
`hw/bios/vtx_rom_analyse.c`, `VtxTitleIsVtx`, lines 288-372):**

| spelling seen in a source | source | accepted? |
|---|---|---|
| `Virtualization Technology` | P5W DH Deluxe manual | yes (whole title) |
| `Vanderpool Technology` | P5KC manual; ECS PX1 manual | yes |
| `Intel Vanderpool Technology` | ECS P965T-A manual | yes ("Intel " prefix) |
| `Intel(R) Virtualization Tech` | P5N7A-VM, P5Q, Biostar, Zotac manuals | yes |
| `Intel Virtualization Technology` | MSI A7512IMS.351 changelog; MS-7525 field report | yes ("Intel " prefix) |
| `Vanderpool` (alone) | P5B-VM field report (menu label) | yes |
| `Virtualization` (alone) | not seen as a title in any source here | no - and correctly so |

So **no title spelling found in this research is missing from the grammar.**
The five MSI negatives are not a grammar gap.

---

## 4. The falsification test: the 5 MSI `NO_ITEM_STRING` boards

**Question.** Does any source show that one of these five boards' BIOS has a
VT-x item? If yes, the grammar misses a spelling and that is a fixable gap.

**Answer.** No source shows a VT item in the five *analysed builds*. Two of the
five families demonstrably gained one in a later BIOS release, and the title
used there is already accepted. The negatives survive **for the builds in the
corpus**, but they must not be restated as "the board never had a VT item".

| board | analysed build | source evidence for that build | item in a later build? |
|---|---|---|---|
| G31M3-L V2 / G31M3-LS V2 | A7529IMS.280 | MSI moderator: "Can I find the VT option in BIOS also?" - "No."; manual has no VT entry | none found |
| P45 Platinum | A7512IMS.160 (v1.6) | owner on v1.6: "i don't have any option regarding HT and VT" | **yes** - "visible and accessible" in v1.7b9 |
| P45 Diamond | A7516IMS.150 (v1.5) | manual has no VT entry; no forum report | unknown |
| P45 Neo2 | A7512IMS.340 (v3.4, final) | owner on v3.4: cannot select the option; MSI: "not visible to you" | **yes** - added in A7512IMS.351 (v3.5b1), titled "Intel Virtualization Technology" |
| P6N SLI | A7350NMS.270 (v2.7) | manual and review BIOS table have no VT entry | unknown |

**The important nuance.** MSI states that in the v3.4/v1.6 builds VT "should be
automatically enabled in BIOS Setup, even though the actual option is not
visible to you". So in those builds the *feature* may be on by default while the
*menu item* is absent from the string table. That is exactly the distinction
section 13.3.2 draws ("the image's own string table has no such item") - and the
community evidence supports the refusal rather than falsifying it: our analyser
found a candidate bit (`0x5D`/6, `0x5E`/6) but no title, and MSI's own story is
"the item exists/has a default, is not shown, and was given a menu entry in the
next beta".

**The CPU check on these five.** Only two threads had a VT-capable CPU, and
both are precisely the two builds where the item is demonstrably absent from the
menu: the P45 Platinum owner's Q9550 and the P45 Neo2 owner's Q9300 (both VT-x
yes, per the owners and the MSI moderator's own Q9300/Q8200 comparison). The
G31M3-L V2 thread's CPU was an E7500 in the **non-VT SLB9Z** revision, so every
"VT doesn't work" observation there was discarded; only the moderator's "No" to
"can I find the VT option in BIOS" survived. No source found reports *enabling*
VT on a CPU that lacks it.

Two consequences:

1. **No grammar change is justified by these five boards.** The exact spelling
   MSI added for the Neo2 - `Intel Virtualization Technology` - is accepted by
   the current grammar (optional `Intel ` prefix + `Virtualization Technology`).
   A spelling to add would have to come from a ROM, and none of these five
   carries one.
2. **The label "true negative" needs a build qualifier**, and the two boards
   with known remediation (P45 Neo2 -> v3.5b1; P45 Platinum -> v1.7b9) should
   carry a note saying so. The refusal is right for these images; the board
   family is not VT-item-free for all time.

---

## 5. Concrete proposals

**P1. No new title spelling; add a fixture that pins the MSI spelling.**
`Intel Virtualization Technology` is already accepted, but no fixture exercises
it as a whole title (fixtures cover `Intel(R) Virtualization Tech`, ASRock's
lower-case `tech.`, `Vanderpool Technology`, and `Intel VT`). Add
`ami_title_intel_virtualization_technology.rom` (answer) with
`ami_title_intel_virtualization_technology_d.rom` (the `Intel VT-d` control) so
the spelling MSI/ECS actually shipped cannot regress. This is a fixture, not an
analyser change.

**P2. Record "title added in later BIOS" per image, not per board.** Add an
optional CSV/doc column/note (e.g. `title_added_in`) and fill it for
`P45 Neo2 -> A7512IMS.351` and `P45 Platinum -> v1.7b9`. Keep the verdict
`REFUSED_AMI_NO_ITEM_STRING`; the note prevents the finding being read as "this
board has no VT item".

**P3. The experiment that would settle the hidden-item question.** Obtain
`A7512IMS.351` (v3.5b1) and analyse it. If the newly visible
`Intel Virtualization Technology` item's record lands on extended `0x5D` bit 6
- the bit our v3.4 image already derives - then the v3.4 image's refusal is a
*hidden, untitled item*, and a new verdict (e.g. "derived bit, title absent,
added in vX") would be honest for it. If the bit differs, our v3.4 derivation is
not the VT item and the true negative is even stronger. Either outcome is
information; neither justifies weakening the width gate.

**P4. Adopt three field methods when hardware confirmation is attempted.**
* *Cold boot, not warm reset*, for ASUS 975X/nForce (P5W DH Deluxe, P5N32-SLI
  SE Deluxe): the VT entry is greyed after a warm reset and editable only after
  a power-off boot (Tom's 2006; HWUpgrade 1707).
* *PSU unplugged + clear CMOS + Load Optimized Defaults*, for MSI boards whose
  item is hidden: MSI's own recipe, twice in the threads above. It sets the
  CMOS default, which is the only path when the menu has no entry - and our
  derived bit should then match the default, not a user change.
* *CPU sSpec first*: the E7500 SLGTE/SLB9Z split and the Q8200/Q9300 contrast
  are the documented traps. A "VT enabled" report on a Q8200, E5200/E4300 or
  SLB9Z E7500 is worthless.

**P5. For the Award ambiguity on the two ECS boards, the manuals support title
B; MS-7525 gets no such help.** Both ECS manuals print the item as a
*Vanderpool* title (`Vanderpool Technology`, `Intel Vanderpool Technology`),
which is title B in section 13.3.4 and the title that carries the record. That is
independent support for resolving the ECS ambiguity toward the record, i.e. the
selector-enumeration fix sketched in 13.3.4 is the right rule, not a tolerance.
On MS-7525 the two candidates are spelled identically (`Virtualization
Technology` in both groups), so no external source can discriminate them; that
one still needs the record-based rule alone.

**P6. Do not treat "not in the manual" as evidence of absence.** Three cases
here cut the other way: the P5B-VM manual omits the item that the ASUS VIP forum
saw on v0405; the G31M3/P6N SLI/P45 Diamond manuals are silent and we cannot
tell "omitted" from "absent". Manuals are supporting evidence, never proof of
absence; the image is the evidence.

---

## 6. What this research could not establish

* **No bit is confirmed.** Not one source gives a CMOS bank/index/bit for any of
  these boards. Everything in section 3 is item-level corroboration only.
* **The HP dv6000/dv9000 AMD-V lock (external research, falsified).**  The
  brief carried "HP locks AMD-V with `SVMDIS|LOCK`", sourced from external
  research and never corroborated by an HP document.  The decoded `sp48125`
  TrustedCore images falsify it: no `VM_CR` (`0xC0010114`) access exists, and
  their `Virtualization Technology` item (token `0x0120`) writes MSR
  `0xC0011000` bit 12 instead.  That belief is recorded here as falsified;
  what was believed, what the bytes show and the analyser's
  `REFUSED_TC_GATE_NOT_VM_CR` are in
  [`TRUSTEDCORE_VTX_ANALYSIS.md`](TRUSTEDCORE_VTX_ANALYSIS.md) §6 and
  [`AMD_SVM_ROM_ANALYSIS.md`](AMD_SVM_ROM_ANALYSIS.md) §8.  The residual is the
  undecoded TrustedCore token→CMOS map.
* **ECS NF650iSLIT-A remains externally uncorroborated.** No manual page or
  forum report was obtainable (manualzz renders only the TOC; the ECS site's
  file was not found). The image-level true negative stands on its own evidence.
* **P5W_DH (BIOS 0205/0323)** has no source at all, and the `pro4000_*` member
  directories leave the board identity **[inferred]**.
* **P45 Diamond and P6N SLI** have only manual-level silence and no first-hand
  report; their negatives are weaker than the G31M3 one, where MSI itself says
  there is no option.
* **Dates.** Two of the MSI threads do not expose their post dates to a text
  fetcher; their era above is **[inferred]** from the BIOS versions under
  discussion (v1.6/v3.4/v3.5b1 = 2009; the G31M3-L V2 thread discusses the
  E7500 = 2009). Pages where the date is printed are stated as dates
  (SweClockers 2007-01-01, Tom's 2006-10-25/26, Xen 2006-11-14, MSI P45
  Platinum 2009-11-20, AnandTech 2011-06-14, bios-mods 2009-12-29).
* **The Zotac, ECS, BIostar-G41D3C and ASUS-P5W quotes are excerpts**, not
  rendered pages: the hosts returned 401/468 (Zotac), Cloudflare
  (manualslib/manualowl), CAPTCHA (hwupgrade, manualmachine), 403
  (hackintosh-forum), or were not fetched at all (ComputerBase, Coolaler, iXBT).
  The vendor PDFs that were opened in full are the ASUS, Biostar and MSI
  manuals listed in section 7.
* **No evidence of a modded-BIOS route for any of these boards.** No source
  found shows a VT-unlocking mod for them; the BIOS-Mods MS-7525 thread's
  original poster tried modbin6 2.01.02 (menu looked off) and 2.03/2.04 (crash
  or hang), and the administrator concluded there was nothing to unlock because
  the item was already there. modbin6 is a real Award tool for hidden menu
  items, but for these boards it yielded a menu observation, not a VT unlock.

---

## 7. Sources

Vendor manuals (downloaded and text-searched in full):

* ASUS P5W DH Deluxe, E2557 (212 pp):
  https://theretroweb.com/motherboard/manual/e2557-p5w-dh-dlx-unlocked-638da82c8a9d1091138828.pdf
* ASUS P5KC, E3155 (154 pp):
  https://theretroweb.com/motherboard/manual/e3155-p5kc-unlocked-6348228edf960834814129.pdf
* ASUS P5Q, E3790 (184 pp):
  https://theretroweb.com/motherboard/manual/asus-p5q-manual-e3790-63e8b7310e306800822893.pdf
* ASUS P5N7A-VM, E3921 (112 pp):
  https://theretroweb.com/motherboard/manual/e3921-p5n7a-vm-64a088a790988007428990.pdf
* ASUS P5B-VM (101 pp, no VT entry):
  https://theretroweb.com/motherboard/manual/e2642p5b-vm-64691d79c17cb777853160.pdf
* Biostar GF7050V-M7 SE BIOS manual:
  https://www.biostar.com.tw/upload/Manual/GF7050V-M7%20SE_BIOS_080312.pdf
* Biostar G41-M7 BIOS manual:
  https://www.biostar.com.tw/upload/Manual/G41-M7_BIOS_v2_120723.pdf
* Biostar T41 HD setup manual (spec table only):
  https://theretroweb.com/motherboard/manual/t41-hd-120229-658da2b2bd387688955874.pdf
* Biostar T41-A7 setup manual (spec table only):
  https://theretroweb.com/motherboard/manual/t41-a7-081229-658da1b60fce6142712846.pdf
* MSI G31M3-L V2, MS-7529 v1.1 (108 pp, no VT entry):
  https://theretroweb.com/motherboard/manual/7529v1-1-g52-75291x2-64cd480054948150933851.pdf
* MSI P45 Diamond, MS-7516 v1.X (146 pp, no VT entry):
  https://theretroweb.com/motherboard/manual/7516v1-0-g52-75161x1-645c10b46fe5c534348109.pdf
* MSI P6N SLI, MS-7350 v1.X (108 pp, no VT entry):
  https://theretroweb.com/motherboard/manual/7350v1-1-g52-73501x7-p6n-sli-66a3ce0b749f8302568882.pdf

Pages opened directly (the MSI and HardwareLuxx pages through a text proxy,
because both hosts return 403 to a plain fetch):

* SweClockers, 2007-01-01: https://www.sweclockers.com/forum/post/7066751
* Tom's Hardware Forum, 2006-10-25: https://forums.tomshardware.com/threads/virtualization-technology.461363/
* Xen-users archive, 2006-11-14: http://old-list-archives.xenproject.org/archives/html/xen-users/2006-11/msg00527.html
* AnandTech Forums, 2011-06-14: https://forums.anandtech.com/threads/best-bios-configuration-for-an-asus-p5kc.2171896/
* HardwareLuxx P5Q thread: https://www.hardwareluxx.de/community/threads/asus-p5q-p5q-pro-p5q-e-intel-p45-5.644606/
* BIOS-Mods, 2009-12-29: https://www.bios-mods.com/forum/Thread-MSI-MS-7525-Boston
* MSI forum P45 Platinum: https://forum-en.msi.com/index.php?threads/p45-platinum-q9550-ht-and-vt-question.132720/
* MSI forum P45 Neo2: https://forum-en.msi.com/index.php?threads/p45-neo-2-core-2-quad-q9300-virtualization-problem.135026/
* MSI forum G31M3-L V2 (page 2): https://forum-en.msi.com/index.php?threads/enable-virtualization-bios-option.126924/page-2
* MSI forum P45D3 Platinum (Q8200 has no VT): https://forum-en.msi.com/index.php?threads/p45d3-platinum-and-intel-vt.126705/
* ASRock IMB-170 manual (the "hidden if CPU lacks VT" convention):
  http://download.asrock.com/Manual/IMB-170.pdf

Excerpts only (host blocked the page):

* HWUpgrade P5W DH Deluxe thread, page 54: https://www.hwupgrade.it/forum/archive/index.php/t-1232712-p-54.html
* ComputerBase P5KC thread: https://www.computerbase.de/forum/threads/probleme-mit-oc-asus-p5kc.468979/
* Coolaler MSI P45 Neo2-FR thread (A7512IMS.351 changelog):
  https://www.coolaler.com/forums/threads/qiang-ni-hao-kang-bao-zheng-hang-de-msi-p45-neo2-fr-r4850-t2d512te-bie-shi-yang-tao-zhuang-xian-liang-ban-lai-lu.183797/page-55#post-2403243
* ECS P965T-A manual p.37: https://www.manualslib.com/manual/1871481/Ecs-P965t-A.html?page=37
* ECS PX1 Extreme manual: https://manualzz.com/doc/o/2dosd/ecs-px1-extreme-motherboard-user-manual-entering-the-bios-setup-menu
* Zotac GeForce 9300-ITX/9400-ITX manual: https://manualzz.com/doc/o/s80be/zotac-geforce-9300-itx-user-manual---advanced-menu
* Hackintosh-Forum Zotac 9300-ITX WiFi: https://baustelle.hackintosh-forum.de/forum/thread/20105-zotac-9300-itx-wifi-installation/
* Biostar G41D3C BIOS manual p.9: https://www.manualslib.com/manual/391175/Biostar-G41d3c-Bios.html?page=9
* ASUS P5W manual p.100: https://www.manualowl.com/m/Asus/P5W/Manual/263900?page=100
* iXBT Labs MSI P6N SLI review, 2007-10-22:
  http://ixbtlabs.com/articles2/mainboard/msi-p6n-sli-nforce650i-sli.html

---

## 8. Reproduction

Board lists (read-only; the CSV is the input, nothing else). Save as
`tmp_boards.py` and run `python tmp_boards.py`:

```python
import csv, collections
rows = list(csv.DictReader(open("docs/VTX_ROM_CORPUS_ROUND8.csv", encoding="utf-8-sig")))
by = collections.defaultdict(list)
for r in rows:
    by[r["reason"]].append(r)
for reason, rs in sorted(by.items(), key=lambda kv: -len(kv[1])):
    print(reason, len(rs))
    counts = collections.Counter((r["vendor"], r["board"], r["chipset"]) for r in rs)
    for (v, b, c), n in sorted(counts.items()):
        print(f"  {v} | {b} | {c} | {n}")
```

Manual greps: the PDFs above were fetched with `pypdf` and searched for
`virtualiz|vanderpool` case-insensitively; a hit count of 0 is reported as such
(MS-7529, MS-7516, MS-7350, ASUS E2642).

No ROM was opened by this research beyond the CSV rows; no file under
`tmp/bios_all/` was written; no archive is committed.

---

## 9. Round 9: what the ROMs answered back

The analyser can enumerate every setup item an image declares
(`docs/VTX_ROM_CORPUS_VALIDATION.md` §14).  This section tests three claims
this document made, inside the images, and it corrects one of them.

### 9.1 The 11 MSI images are **hidden**, not absent — §4's nuance is the answer

Section 4 said the right thing carefully: "the item exists/has a default, is not
shown, and was given a menu entry in the next beta", and it warned that "true
negative" needed a build qualifier.  The bit map makes that stronger than a
nuance.  For all 11 images the MSR-0x3A writer reads a setup token, the token
decodes to a bit, and **no other item the image declares claims that bit** — so
the item is present in the firmware and simply not shown:

| board | build | derived | other items claiming the bit | label |
|---|---|---|---|---|
| G31M3-L V2 / G31M3-LS V2 | A7529IMS.280 | ext `0x3C`/1 | none | **hidden** |
| P45 Platinum | A7512IMS.160 (v1.6) | ext `0x5E`/6 | none (128 items mapped) | **hidden** |
| P45 Diamond | A7516IMS.150 (v1.5) | ext `0x65`/7 | none | **hidden** |
| P45 Neo2 | A7512IMS.340 (v3.4) | ext `0x5D`/6 | none (126 items mapped) | **hidden** |
| P6N SLI | A7350NMS.270 (v2.7) | ext `0x45`/4 | none | **hidden** |

The refusal (`REFUSED_AMI_NO_ITEM_STRING`) stands — there is still no title to
point a user at — but the item is hidden, not absent: §4's build-qualified
"true negative" is the right reading.

### 9.2 P3's experiment: `.351` unobtainable, the P45 Platinum pair answers it

P3 proposed analysing `A7512IMS.351` (P45 Neo2 v3.5b1) to see whether the newly
visible item lands on the bit v3.4 derives.  **`A7512IMS.351` could not be
obtained.**  It is not in the downloaded archive (only `.340` is), MSI's
download CDN returns 404 for every `7512v*` name tried — including
`7512v34.zip`, so it is the path that is gone, not the file — and the two
mirrors the search turned up (`msi-forum.de` and `user0870.ohost.de`) do not
resolve.  No result is claimed for the Neo2.

The same MS-7512 product family has a second line whose beta **is** in the
corpus, and it answers the question:

| image | token | derived | presence |
|---|---|---|---|
| P45 Platinum v1.6 (`A7512IMS.160`) | `0x16F6` | ext `0x5E`/6, mask `0x0040`, free map | hidden |
| P45 Platinum v1.7E beta (`A7512IMS.17E`) | **`0x16F6`** | **ext `0x5E`/6, mask `0x0040`**, free map | **visible** |

The later BIOS adds the `Intel Virtualization Technology` title and **the bit
does not move**: same token, same byte, same bit.  So P3's hypothesis — a newly
visible item landing on the bit the older build already derives — is
**confirmed on the pair that can be tested**, and the older build's item is
hidden.  For the Neo2, `.340`'s `0x16EE` → ext `0x5D`/6 is the candidate a
`.351` analysis would test; that remains an experiment.

### 9.3 Section 3's bit-stability warning stands, and it is why transfer is labelled

## History notes

* The corpus CSV was read at the `bios/full-corpus` branch tip `3bb117a`; the
  board lists in §1 group that CSV's own rows.
* Round 9 was added after the analyser could enumerate every setup item an
  image declares.  It showed that the 11 MSI images this document had called
  "no item" are hidden, not absent; §4's build-qualified "true negative" was
  the right reading.
* The dated source references in the body are publication dates of the external
  forum posts and manuals cited as evidence, not project dates.

## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-09 | ffa4d29 | docs: the fourth firmware family, the HP correction, and the 15-patch wiki |
| 2026-12-09 | aa486a0 | feat(bios): item-CMOS bit map, collision check, hidden items, labelled transfer |
| 2026-12-09 | 1b306d9 | docs(bios): community research on the five refusal families |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
