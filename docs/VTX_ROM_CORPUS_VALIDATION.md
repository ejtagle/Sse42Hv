# The VT-x ROM analyser on a broad LGA775 corpus — validation

**Status:** the analyser was run, read-only, over **26 real LGA775 ROMs from five
vendors** — the requested oldrigrevive.com corpus, recovered through the Wayback
Machine, plus a secondary stock-vendor corpus from the Internet Archive. **Six
answer, twenty refuse, and both halves are informative**: the method generalises
across ASUS boards (three models, three *different* derived CMOS bits) and the
Xeon-microcode patch changes nothing about the answer; it does not yet generalise
to non-ASUS AMI builds or to Gigabyte's Award builds, and every refusal names the
exact confirmation step that stopped it. Scratch "what-if" builds (never
committed) show those steps are local: relaxing five of them moves all twelve AMI
boards to one shared final check and all Award boards to their by-design
F-segment refusal or one checksum shape.

**The live host is down.** `oldrigrevive.com`'s listing page is a stale Cloudflare
cache hit while its origin serves the host's "No Index … no website installed on
this domain yet" page for every asset — including the page's own logo. That held
for the whole observation window (§2.1). The corpus below came from the Wayback
Machine's snapshots of those same URLs (§2.2).

**Labels:** **[proved]** — measured by running the committed analyser on the named
image (SHA-256 in §6.3). **[derived, unconfirmed]** — a value the analyser
computed internally but refused to hand back. **[counterfactual]** — measured
with a scratch copy of the analyser carrying a stated patch; not committed, not a
verdict. **[inferred]** — the most likely reading of evidence.

---

## 0. Answers first

| question | answer |
|---|---|
| Does the method generalise? | **Within ASUS, yes and demonstrably.** Six ASUS images from three board models answer: P5G41T-M LX2/GB 0408 and 0504 (both ORIG and 771) → extended `0x2B`, bit 7; P5K → extended `0x4E`, bit 3; P5K SE → extended `0x4B`, bit 3. Three boards, three different bits, and the original P5G41T-M LX (the board the analyser was built on) is a *fourth*, `0x2A`/7. A table keyed to ASUS would have to know all four. **Outside ASUS it does not: 0 of 20 non-ASUS images answer**, for four named reasons (§4.3). **[proved]** |
| Did the Xeon microcode patch change anything? | **No.** Every archive carries `ORIG/` and `771/` pairs; for all five boards with both, the committed analyser produces the **identical verdict** (same answer or same refusal) on the two images. The setup/VT-x machinery really is stock in both. **[proved]** |
| How many answer? | **6 of 26** overall; **6 of the 12 requested-corpus images** (all ASUS); **0 of the 14** secondary stock images. Refusals across the 26: `AMI_NO_DECODER` 8, `BAD_CHAIN` 4, `UNKNOWN_CORE` 7, `AWARD_NO_SYSTEM_BIOS` 1. **[proved]** |
| Which vendors fail, and why? | **ASRock (AMI, 4 images):** `AmiCheckDecoder` needs `mov bx,8; div bx` within **0x80 bytes** of `and bx,0FFFh`; ASRock has it at **+129 bytes** — one byte outside the window → `NO_DECODER`. **Biostar (AMI):** same window (`NO_DECODER`, 2 images) and, on its 512 KiB G31 boards, a load-base bug (`BAD_CHAIN`, 3 images). **ECS (AMI):** same window (`NO_DECODER`, 2 images). **Gigabyte (Award):** seven images across six boards use an `E9` near-jump reset vector where the detector demands `EA 5B E0 00 F0` → `UNKNOWN_CORE`; the one board that passes the vector test has no "Phoenix - AwardBIOS" banner → `AWARD_NO_SYSTEM_BIOS`. **[proved]** |
| Is the derivation itself real? | **Yes, and now with answers, not just arithmetic.** The six ASUS answers differ per board, their checksum coverage is read from each image (`0x37–0xF5` with 76 or 75 exclusions for the G41 boards, `0x37–0xE1`/`0x37–0xDD` with 46 exclusions for the P5K boards), and the P5K images have **one** MSR-0x3A writer where the G41 images have **two** — a per-ROM difference no table could paper over. Separately, ten refused boards still derive a token and a bit before the refusal (four ASRock, two Biostar, two ECS, two Gigabyte); those are recorded as *derived, unconfirmed*. **[proved / derived]** |
| Crashes, timeouts, writes? | **None.** Every analysis finished in ≤ 42 ms, exit 0, and every ROM's SHA-256 was identical before and after. No CMOS, flash, reset or device path was touched. **[proved]** |
| Controls still green? | **Yes.** 11/11 original ASUS P5G41T-M LX images still answer *extended `0x2A`/bit 7*, and 2/2 Dell Award images still refuse `AWARD_NEEDS_FSEG` (**superseded in round 4**: they now answer from the ROM, §9). The full acceptance run is **926 checks, 0 failures, 231 LH5 parts byte-identical, 5 rejected by both decoders**. **[proved]** |
| New fixtures? | **Three**, all positive (they assert answers, not refusals): a stored/uncompressed SLAB, a failed chain link that must be skipped, and an 8-bit-wide writer token. CI goes from 139 to **197 checks**. **[proved]** |

---

## 1. What the site actually offers

The listing page is a WordPress post with one download link per board; the vendor
is the URL directory (`/wp-content/uploads/bios/775bios/<vendor>/<board>.zip`).
Parsed from the page itself:

| vendor | download links | chipset subsections on the page | example boards |
|---|---|---|---|
| Asus | 174 | – (flat list) | P5Q, P5B, P5K, P5G41T-M LX, P5W DH Deluxe |
| Gigabyte | 123 | 12 (945, 946, 965, G33, NVIDIA, P31/G31, P35, P41/G41, P43/G43, P45, Q/X/3\*/4\*, VIA) | GA-EP45-UD3R, GA-P35-DS3, GA-965P-DS3 |
| Biostar | 81 | 10 (945, G31, G965, nForce, P31, P35, P41/G41, P43, P45, P965) | TP45-HP, P43-A7, G31-M7 |
| ECS | 66 | 13 (945, 965P, G31, G33/P33, P35, G41/P41, G43/P43, G45/P45, X48, VIA, NVIDIA, SIS, OEM) | G41T-M2, G41T-M6, P45T-A |
| Foxconn | 55 | 13 (945GC, 946GZ, G33, G41, G43, G45, G965, OEM, P31, P35, P965, Q965, X38/X48) | P35A, MARS, G41MX |
| Asrock | 54 | – (flat list) | P45XE, P43DE, G41M-VS3, G31M-GS |
| MSI | 38 | – (flat list) | P45 Platinum, P45 Neo3-FR, G41M-P28 |
| Jetway | 20 | 7 (965, G31, G41, P31, P35, P43, P45) | I41M, MI5-G41SVMD2 |
| Zotac | 13 | – (flat list) | G31, G41ITX-A-E, nForce 630i-ITX |
| Abit | 13 | – (flat list) | IP35 Pro, IX48 GT3, AW9D |
| **total** | **637** | **55** | **629 distinct vendor+board labels** (8 labels repeat: different revisions/versions of the same board) |

**What the page does *not* state:**

* **core** — no AMI/Award/Phoenix field exists anywhere on the page. Predicting it
  from vendor family was wrong twice in this run: **Biostar P31/P43/G31 is AMI**
  and **ECS G41T-M6 is AMI**, both measured **[proved]**. Vendor is not core.
* **BIOS version** — rarely stated (65 of 637 labels carry a parenthetical, and
  most of those are board revisions, e.g. `(V1.0)`). The version lives in the
  archive and in the image.
* **the archive layout** — `ORIG/` (stock) and `771/` (Xeon microcode added) is
  exactly what the recovered archives contain **[proved, §2.2]**.

So: **10 vendors, 637 files / 629 boards, 0 cores stated, 2 cores measured
(AMI95 and Phoenix-Award 6.00PG).** The full enumeration — one row per link, with
vendor, chipset subsection, board label and URL — is committed as
[`vtx_lga775_offered.csv`](vtx_lga775_offered.csv) (637 rows), so the counts are
auditable without re-fetching the page.

---

## 2. How the corpus was obtained

### 2.1 The live host: down, not rate-limiting

The listing page returns 200, but it is a **Cloudflare cache hit** of a site whose
origin is gone (`cf-cache-status: HIT`, `Age: 513`, `server: cloudflare`), while
every asset returns WPX's fallback page:

```
GET /wp-content/uploads/2025/12/bios-logo.jpg      -> 403, "No Index … no website installed on this domain yet"
GET /wp-content/uploads/bios/775bios/asus/P5Q.zip  -> 403 (3574 B) or 200 (3093 B) carrying the same HTML
```

* cache-busting query strings return 403 with `cf-cache-status: MISS`, i.e. the
  **origin** answers, not a poisoned edge cache;
* a different User-Agent (a fresh cache variant) also gets 403 from the origin;
* the site logo, the WP REST API and every BIOS ZIP behave identically, so it is
  not a per-file or per-path block;
* **21 one-request-per-minute probes over 21 minutes** (18:35–18:56) never
  returned ZIP bytes; probing then stopped.

### 2.2 The requested corpus, recovered from the Wayback Machine

The Wayback CDX index lists **50 snapshots** under `/775bios/`; only **8 are real
files** (the rest are the host's ~2 KB error page, captured by the crawler too).
Six downloaded; two were lost to Wayback's own limits (one `429`, one `404`):

| archive | board | vendor | images inside |
|---|---|---|---|
| `asus/P5G41T-M-LX2-GB.zip` | P5G41T-M LX2/GB (0408 and 0504) | Asus | 2 × ORIG + 2 × 771 |
| `asus/ahci_p5k_epu1.rom` | P5K (AHCI mod) | Asus | 1 raw |
| `asus/ahci_p5k_se_ahci_771.rom` | P5K SE (771) | Asus | 1 raw |
| `biostar/P43-A7_Ver._6.x.zip` | P43-A7 6.x | Biostar | 1 ORIG + 1 × 771 |
| `ecs/G41T-M6_(V1.0).zip` | G41T-M6 (V1.0) | ECS | 1 ORIG + 1 × 771 |
| `gigabyte/GA-965P-DQ6.zip` | GA-965P-DQ6 | Gigabyte | 1 ORIG + 1 × 771 |

**12 ROM images, 6 boards, 4 vendors, both cores, 965 → G41.** Every archive has
the advertised `ORIG/` + `771/` structure **[proved]**, which gives the
microcode-invariance control of §4.4.

Two further snapshots were attempted and lost: `abit/Fatal1ty_FP-IN9_SLI.zip`
(HTTP 429 from Wayback) and `asus/P5K_Premium_WIFI.zip` (404). They are the only
other real files in the index, so **the remaining 629 boards were never archived
and are unobtainable from this source** — a hard corpus limit, not a choice.

### 2.3 The secondary corpus: 14 stock vendor images

Because the requested corpus initially looked unobtainable, 14 stock images were
also pulled from the Internet Archive's public firmware library. They add three
vendors (ASRock, Gigabyte, Biostar) and the 512 KiB flash class, and they are what
produced the 512 KiB load-base finding and the ASRock/ECS window finding:

| board | vendor | chipset | image | source |
|---|---|---|---|---|
| P45DE (1.60) | ASRock | P45 | 1 MiB | `archive.org/details/asrock-P45DE` |
| P43C-ME (1.00) | ASRock | P43 | 1 MiB | `asrock-P43C-ME` |
| G41M-GS (1.30) | ASRock | G41 | 1 MiB | `asrock-G41M-GS` |
| G41C-S (1.10) | ASRock | G41 | 1 MiB | `asrock-G41C-S` |
| G31M-GS (1.90) | ASRock | G31 | 512 KiB | `asrock-G31M-GS` |
| GA-EP45-DQ6 | Gigabyte | P45 | 1 MiB | `gigabyte-7a89pg06` |
| GA-G31-S3L | Gigabyte | G31 | 1 MiB | `gigabyte-6a89og0h` |
| GA-G31M-ES2L | Gigabyte | G31 | 512 KiB | `gigabyte-6a99og0e` |
| GA-EP41T-USB3 | Gigabyte | G41 | 1 MiB | `gigabyte-6a79pg0b` |
| GA-945P-S3 | Gigabyte | 945 | 512 KiB | `gigabyte-6a79tg08` |
| GA-8I945GMBX | Gigabyte | 945 | 512 KiB | `gigabyte-6a79hg04` |
| G31-M7 (G31CM201 / 09-25-09 / 07-31-08) | Biostar | G31 | 3 × 512 KiB | `biostar-g31-m7` |

All downloads were sequential with a 2–3 s gap. No ROM left `tmp\bios\`.

---

## 3. Per-ROM verdicts

Analyser: committed `hw/bios/vtx_rom_analyse.c`, built host-side by
`tools/bios/corpus_vtx_analyse.py` (clang, `-std=c99 -Wall -Wextra -Werror`). No
F-segment was supplied.  This section describes the round-2/3 runs, when Award answers
were believed impossible without one; **round 4 (§9) supersedes that**: the two Dell
images answer from the ROM alone.

### 3.1 The requested corpus (12 images, 6 boards)

| board | vendor | core | verdict | derived CMOS bank/index/bit | checksum | refusal |
|---|---|---|---|---|---|---|
| P5G41T-M LX2/GB 0408 ORIG | Asus | AMI95 | **ANSWER** | extended `0x2B` / 7 / mask `0x0080` | `0x3E/0x3F` `0x37–0xF5`, 122 B, 75 excl. | – |
| P5G41T-M LX2/GB 0408 771 | Asus | AMI95 | **ANSWER** | extended `0x2B` / 7 / mask `0x0080` | same | – |
| P5G41T-M LX2/GB 0504 ORIG | Asus | AMI95 | **ANSWER** | extended `0x2B` / 7 / mask `0x0080` | same | – |
| P5G41T-M LX2/GB 0504 771 | Asus | AMI95 | **ANSWER** | extended `0x2B` / 7 / mask `0x0080` | same | – |
| P5K (AHCI mod) | Asus | AMI95 | **ANSWER** | extended `0x4E` / 3 / mask `0x0008` | `0x3E/0x3F` `0x37–0xE1`, 131 B, 46 excl. | – |
| P5K SE (771) | Asus | AMI95 | **ANSWER** | extended `0x4B` / 3 / mask `0x0008` | `0x3E/0x3F` `0x37–0xDD`, 127 B, 46 excl. | – |
| P43-A7 ORIG | Biostar | AMI95 | REFUSED | – (`0x15FD` → ext `0x3F`/5, unconfirmed) | none | `REFUSED_AMI_NO_DECODER` |
| P43-A7 771 | Biostar | AMI95 | REFUSED | – (`0x15FD` → ext `0x3F`/5, unconfirmed) | none | `REFUSED_AMI_NO_DECODER` |
| G41T-M6 ORIG | ECS | AMI95 | REFUSED | – (`0x15B8` → ext `0x37`/0, unconfirmed) | none | `REFUSED_AMI_NO_DECODER` |
| G41T-M6 771 | ECS | AMI95 | REFUSED | – (`0x15B8` → ext `0x37`/0, unconfirmed) | none | `REFUSED_AMI_NO_DECODER` |
| GA-965P-DQ6 ORIG | Gigabyte | unknown | REFUSED | – | none | `REFUSED_UNKNOWN_CORE` |
| GA-965P-DQ6 771 | Gigabyte | unknown | REFUSED | – | none | `REFUSED_UNKNOWN_CORE` |

### 3.2 The secondary corpus (14 images)

| board | vendor | core | verdict | derived | checksum | refusal |
|---|---|---|---|---|---|---|
| P45DE (1.60) | ASRock | AMI95 | REFUSED | – (`0x16BB` → ext `0x57`/3) | none | `REFUSED_AMI_NO_DECODER` |
| P43C-ME (1.00) | ASRock | AMI95 | REFUSED | – (`0x1644` → ext `0x48`/4) | none | `REFUSED_AMI_NO_DECODER` |
| G41M-GS (1.30) | ASRock | AMI95 | REFUSED | – (`0x161A` → ext `0x43`/2) | none | `REFUSED_AMI_NO_DECODER` |
| G41C-S (1.10) | ASRock | AMI95 | REFUSED | – (`0x15FC` → ext `0x3F`/4) | none | `REFUSED_AMI_NO_DECODER` |
| G31M-GS (1.90) | ASRock | AMI95 | REFUSED | – (`0x15B3` → ext `0x36`/3, under what-if) | none | `REFUSED_AMI_BAD_CHAIN` |
| GA-EP45-DQ6 | Gigabyte | unknown | REFUSED | – | none | `REFUSED_UNKNOWN_CORE` |
| GA-G31-S3L | Gigabyte | unknown | REFUSED | – | none | `REFUSED_UNKNOWN_CORE` |
| GA-G31M-ES2L | Gigabyte | unknown | REFUSED | – | none | `REFUSED_UNKNOWN_CORE` |
| GA-EP41T-USB3 | Gigabyte | unknown | REFUSED | – | none | `REFUSED_UNKNOWN_CORE` |
| GA-945P-S3 | Gigabyte | unknown | REFUSED | – | none | `REFUSED_UNKNOWN_CORE` |
| GA-8I945GMBX | Gigabyte | Award 6.00PG | REFUSED | – | none | `REFUSED_AWARD_NO_SYSTEM_BIOS` |
| G31-M7 (G31CM201) | Biostar | AMI95 | REFUSED | – | none | `REFUSED_AMI_BAD_CHAIN` |
| G31-M7 (09/25/09) | Biostar | AMI95 | REFUSED | – | none | `REFUSED_AMI_BAD_CHAIN` |
| G31-M7 (07/31/08) | Biostar | AMI95 | REFUSED | – | none | `REFUSED_AMI_BAD_CHAIN` |

### 3.3 Controls (not part of the 26)

| image | core | verdict |
|---|---|---|
| ASUS P5G41T-M LX, BIOS 0304–1001 (10) + 1101 (1) | AMI95 | **ANSWER**: extended `0x2A`, bit 7, mask `0x0080`, `0x3E/0x3F` `0x37–0xF5`, 121 B, 76 excl. |
| Dell 713D1P53 / 713D1S50 | Phoenix-Award 6.00PG | `REFUSED_AWARD_NEEDS_FSEG` (**superseded in round 4**: both answer from the ROM, §9) |

---

## 4. Coverage, consistency, anomalies — the actual deliverable

### 4.1 Coverage and the distribution of refusals

**6 answers / 26 images.** Split honestly by corpus: **6/12 of the requested
images answer, 0/14 of the secondary ones.** The refusals are four named walls,
not one:

| refusal | count | images | last fact before refusing |
|---|---|---|---|
| `REFUSED_AMI_NO_DECODER` | 8 | ASRock ×4, Biostar P43-A7 ×2, ECS G41T-M6 ×2 | `ami.decoder.partial` — `and bx,0FFFh`, `shr bx,3`, `shr dx,0Ch` found; `mov bx,8; div bx` present at `AndBx+129`, past the `+128` window |
| `REFUSED_UNKNOWN_CORE` | 7 | Gigabyte ×7 (5 secondary, GA-965P-DQ6 ORIG+771) | nothing — classification failed before any parse |
| `REFUSED_AMI_BAD_CHAIN` | 4 | ASRock G31M-GS, Biostar G31-M7 ×3 | `ami.abc_header` — the chain link resolves outside the image |
| `REFUSED_AWARD_NO_SYSTEM_BIOS` | 1 | Gigabyte GA-8I945GMBX | `award.system_bios_member` — 11 members walked, 0x5000 decoded, banner absent |

**Stage reach [proved]: 6/26 answered; 8 more located the MSR-0x3A writers and
their setup token (4 ASRock, 2 Biostar P43-A7, 2 ECS); 1 decoded an Award 0x5000
member; 7 stopped at classification; the 2 GA-965P-DQ6 images derive a token
only under the counterfactual.**

### 4.2 What generalises

1. **ASUS AMI builds, across models [proved].** Six images from three board models
   answer, and each model's answer is different: `0x2B`/7 (P5G41T-M LX2/GB),
   `0x4E`/3 (P5K), `0x4B`/3 (P5K SE) — against `0x2A`/7 for the original
   P5G41T-M LX. Checksum coverage and exclusion tables are read per image too
   (`0x37–0xF5`/75/76 entries for the G41 boards, `0x37–0xE1`/46 and
   `0x37–0xDD`/46 for the P5K boards).
2. **The writer count is derived, not assumed [proved].** The G41 images have
   **two** MSR-0x3A writers (primary + SMX); both P5K images have **one**. The
   analyser accepts either, and still refuses when two writers disagree.
3. **The AMIBIOS8 container and LH5 decoder are vendor-blind [proved].** ASRock
   P45DE walks a 19-part chain and decodes **19/19 parts with 0 failures**; the
   one-MiB ASRock images walk 19–21 parts; Biostar, ECS and ASRock SLABs all
   decode. Nothing in the container path is ASUS-specific.
4. **The MSR-0x3A gate search is vendor-blind [proved].** On four ASRock, two
   Biostar and two ECS images never seen before, the analyser found the writers,
   the setup token through the same far-call entry, and a read-only 0x3A consumer;
   the ten tokens are all different and all decode to plausible extended-bank
   bits. The search itself is the strongest positive result of the run.
5. **Award container and LHA member walk [proved].** GA-8I945GMBX passes the
   end-marker test, walks 11 members, locates the 0x5000 member and decodes
   131 072 bytes; GA-965P-DQ6 walks its members too under the counterfactual.

### 4.3 What does not generalise — five confirmation shapes

| # | the shape the analyser demands | what the corpus has instead | images affected | consequence |
|---|---|---|---|---|
| 1 | `AwardIsAward`: bytes at EOF-16 must be `EA 5B E0 00 F0` | `E9 <disp16>` then `*MRB*` at EOF-11 | **7** (Gigabyte ×6 boards) | `UNKNOWN_CORE`, zero parsing |
| 2 | decoded 0x5000 must contain `"Phoenix - AwardBIOS"` | GA-8I945GMBX has no Phoenix banner | 1 | `AWARD_NO_SYSTEM_BIOS` |
| 3 | `AmiCheckDecoder`: `mov bx,8; div bx` searched only within `AndBx+0x80` | present, but at `AndBx+0x81` | **8** (ASRock ×4, Biostar ×2, ECS ×2) | `AMI_NO_DECODER` |
| 4 | `AmiPartOffset`: `(Hi<<4)+Lo` must be < image size | 512 KiB images store a 1 MiB-space address; `link − 0x80000` is a valid part header | 4 (ASRock ×1, Biostar ×3) | `AMI_BAD_CHAIN` |
| 5 | item title must be `"Intel(R) Virtualization Tech"`, `"Virtualization Technology"` or `"Vanderpool"` | ASRock says `"Intel(R) Virtualization tech."`; Biostar/ECS use the exact string | ASRock (would fail after #3 is fixed) | not reached |

**Shape #3 is a one-byte boundary, and it is the single biggest blocker.** In the
decoded SLAB of ASRock P45DE (`part_05_id1B`):

```
and bx,0FFFh      at 0x0F6B8   <- anchor (AmiCheckDecoder's AndBx)
shr bx,3          at 0x0F6BD   found
shr dx,0Ch        at 0x0F6E6   found
mov bx,8; div bx  at 0x0F739   = anchor + 129; the search window ends at anchor + 128
```

and the bytes around it are unmistakably the same routine the ASUS images use:
`52 8b c3 33 d2 | bb 08 00 f7 f3 | 8a ca 5a …` =
`push dx; mov ax,bx; xor dx,dx; mov bx,8; div bx; mov cl,dl; pop dx …` — the
divide-by-8 whose quotient is the CMOS byte and whose remainder is the bit.
**[proved by the bytes]**

**Shape #1 is the Award detector being narrower than Award.** All seven Gigabyte
images carry `*MRB*` at EOF-11 and the `"Award BootBlock"` text; five secondary
images end `E9 <disp16> 2a 4d 52 42 2a …` and GA-965P-DQ6 ends
`e9 ea fa 00 00 2a 4d 52 42 2a …`. The `EA 5B E0 00 F0` far jump is *a* legal
reset vector, not *the* Award reset vector.

**Shape #4 is a real address-space bug.** For `bio_g31m7.ROM` (512 KiB):

```
ABC header at 0x5FFEA:  BeginLo=0x000C  BeginHi=0xDF83
link as the walker computes it:  (0xDF83<<4)+0x0C = 0x0DF83C   (> 0x80000, outside)
link minus the 0x80000 load base:            0x05F83C
bytes at 0x05F83C: pre=DA1B:0010 csize=0x798 id=0x08 stored romsz=0x0C0001 exp=0x13520
```

A valid part header at exactly `link − 0x80000`, in all four 512 KiB images
(the other is `asrock_g31mgs.ROM`: `0xE783C → 0x6783C`, same part id and sizes).
The image is mapped at `0x80000–0xFFFFF`, its ABC header sits just below the boot
block, and `(Hi<<4)+Lo` is an absolute address the walker never rebases.
**[proved by the header contents; the mapping base is inferred]**

### 4.4 Consistency

* **ORIG ≡ 771, board by board [proved].** For all five boards with both images
  (P5G41T-M LX2/GB 0408 and 0504, P43-A7, G41T-M6, GA-965P-DQ6) the analyser's
  verdict is identical on stock and Xeon-patched images. The microcode patch does
  not move the setup gate, which is exactly the premise of this corpus.
* **Within a vendor.** ASRock: 5/5 `AMI95`, four one-MiB boards refusing at
  `NO_DECODER` with four different tokens. Biostar: 5 images, two distinct
  refusals, consistent with flash size (1 MiB → `NO_DECODER`, 512 KiB →
  `BAD_CHAIN`). ECS: 2/2 identical `NO_DECODER`. Gigabyte: 7/8 identical
  `UNKNOWN_CORE`, the eighth differing only because its vector is the `EA` form.
* **Between cores.** The core is decided purely from image content (`AMIBIOSC`
  chain vs Award end marker). No vendor, file name or path enters the decision.
* **Against the pre-run assumptions.** Two of three vendor-level guesses were
  wrong: Biostar and ECS are both AMI, not Award. The page cannot tell you a
  board's core.

### 4.5 Anomalies

* **No crash, no timeout, no write.** 26/26 exit 0, max 42 ms, SHA-256 unchanged
  before/after each file.
* **Core reported on a refusal.** GA-8I945GMBX reports `Core = Phoenix-Award
  6.00PG` while refusing `AWARD_NO_SYSTEM_BIOS`, because `AwardAnalyse` sets
  `Core` before it looks for the banner. Cosmetic, but a log consumer could read
  it as identification.
* **`CoversTarget` was never `FALSE`** — the answers all cover their bit, and no
  refused image reaches a checksum, so the anomaly the assignment asks about does
  not occur here.
* **One refusal is a *late* trap.** ECS's derived byte `0xB7` (token `0x15B8`) is
  inside the `0xB7..0xEF` run that the ASUS-family exclusion tables exclude: if
  the decoder window were widened
  without checking, ECS would progress and then be refused by
  `AMI_CHECKSUM_NOT_COVER` — the analyser's checksum logic doing its job on a
  vendor whose exclusion table differs.

### 4.6 The counterfactual: what each relaxation would buy

Two scratch copies of `vtx_rom_analyse.c` were built in `tmp\` (**not committed,
not verdicts**): **A** accepts `E9` at EOF-16, accepts `"Award Modular BIOS"` and
subtracts the AMI load base; **B** adds a 0x100-byte decoder window and ASRock's
title spelling. **[counterfactual]**

| image group | committed analyser | what-if A | what-if B |
|---|---|---|---|
| 3 ASUS boards (6 images) | **ANSWER** | answer | answer |
| 5 Gigabyte `E9` boards + GA-965P-DQ6 (7 images) | `UNKNOWN_CORE` | **`AWARD_NEEDS_FSEG`** — container, banner and 0x2E/0x2F checksum all derive | unchanged |
| GA-945P-S3, GA-8I945GMBX | `UNKNOWN_CORE` / `NO_SYSTEM_BIOS` | `AWARD_NO_CHECKSUM` — the 945-era checksum loop is another Award shape | unchanged |
| ASRock ×4, Biostar P43-A7 ×2, ECS ×2 (8 images) | `AMI_NO_DECODER` | unchanged | **`AMI_NO_CROSS_CHECK`** — decoder passes, token and bit derive |
| 512 KiB AMI ×4 | `AMI_BAD_CHAIN` | **`AMI_NO_CROSS_CHECK`** | unchanged |

Under what-if B **all twelve non-ASUS AMI images converge on one step** —
`AmiCrossCheck`:

| board | token | derived answer (unconfirmed) |
|---|---|---|
| ASRock P45DE | `0x16BB` | extended `0x57`, bit 3 |
| ASRock P43C-ME | `0x1644` | extended `0x48`, bit 4 |
| ASRock G41M-GS | `0x161A` | extended `0x43`, bit 2 |
| ASRock G41C-S | `0x15FC` | extended `0x3F`, bit 4 |
| ASRock G31M-GS | `0x15B3` | extended `0x36`, bit 3 |
| Biostar P43-A7 | `0x15FD` | extended `0x3F`, bit 5 |
| Biostar G31-M7 | `0x1547` | extended `0x28`, bit 7 |
| ECS G41T-M6 | `0x15B8` | extended `0x37`, bit 0 (byte is excluded from the sum) |

`AmiCrossCheck` wants a second setup token of a *different width*, read through the
*same* far-call entry, consumed with `cmp al,bl` within 14 bytes. ASRock does read
a width-8 token (`0x8268`) in the same routine — but through entry `F000:7634`
while the writers use `F000:7628`: the same reader entered 12 bytes later, 8 such
sites against 203 at the writer's entry. The check looks right past it.
**[inferred from the 203-vs-8 site counts; the consumer is not traced]**

So the distance to an answer is: **already answered** for ASUS; **one literal**
for 7 Gigabyte images (which then stop at the by-design F-segment refusal) and
**one literal + one checksum shape** for the two 945-era Gigabyte boards; and for
the twelve non-ASUS AMI images **three small changes** (load base, decoder window,
title spelling) **plus the cross-check shape**.

### 4.7 What this implies

* **The method is real, and ASUS is not a special case of one board.** Three ASUS
  models yield three different bit positions, the checksum coverage is read from
  each image, and the writer count differs. That is derivation, not a database.
  **[proved]**
* **The analyser is an ASUS/AMI instrument with a Dell/Award reader.** It answers
  6/6 ASUS images and 0/20 others. Its *confirmation* layer encodes four literals
  and one 128-byte window; every non-ASUS image stops at one of them, and two of
  the twenty (Biostar and ECS) were assumed to be Award before the run and turned
  out to be AMI — the analyser identified them correctly as AMI95 and still could
  not answer.
* **Award answers were never possible from a ROM alone** — *as of rounds 2/3*.
  Round 4 (§9) disproves this for the 6.00PG builds that carry an `_ITEM.BIN`
  member: the Dell pair answers `cmosIndex 0x44`/bit 4 from the image alone.  The
  Gigabyte boards still stop at `AWARD_NEEDS_FSEG` because they carry **no**
  `_ITEM.BIN` member, so what the corpus shows is narrower and more useful: the
  ROM route is proved, and it is not universal.
* **The 512 KiB rebase is the most valuable single fix**, because it is a real
  address-space bug rather than a string convention: it affects a whole class of
  G31/G41-era boards across vendors, and post-fix those images walk their chain,
  decode their SLAB and derive their token.
* **The one-byte decoder window is the cheapest fix**: 8 images across three
  vendors turn from `NO_DECODER` into a derived token by changing `0x80` to
  `0x100`.

**Recommendations (not applied here — validation, not redesign):** (1) rebase AMI
part links by the image load base; (2) accept `E9 disp16` at EOF-16; (3) accept
`"Award Modular BIOS"` as an Award 6.00PG banner and fix the version offset; (4)
widen the `mov bx,8; div bx` search window from `0x80` to `0x100` bytes — the
ASRock/Biostar/ECS builds have it at +129; (5) match the item title
case-insensitively and with the trailing period; (6) for the cross-check, allow an
entry point a few bytes into the same setup-reader routine (ASRock's byte-wide
read enters at +0xC). Each needs a fixture and a real-ROM re-run before it can be
called proved; (6) is the one that needs more tracing before it is changed.

---

## 5. Fixtures added (CI)

`tools/bios/mk_vtx_fixture.py` + `tools/bios/test_vtx_analyser.py`. All three are
generated from constants — no vendor bytes — and all three assert an **answer**,
so they widen what CI proves without canonising any refusal above.

| fixture | shape it covers | asserted result |
|---|---|---|
| `ami_slab_stored.rom` | SLAB part **stored/uncompressed** (12-byte header, `IsComprs 0x80`, payload at +0x0C) | same answer as the baseline: ext `0x2A`/7/`0x0080`, `0x3E/0x3F` `0x37–0xF5` |
| `ami_bad_slab_first.rom` | a **second 0x1B chain link whose LH5 fails the Kraft check**, walked before the real SLAB — the shape the 0802+ ASUS images carry as a false entry | answer as baseline, with `ami_parts_rejected = 1` and the good SLAB still decoded |
| `ami_std_40_width8.rom` | an **8-bit-wide writer token** (`0x8200`), cross-check token of a *different* width (`0x1157`) | standard bank, byte `0x40`, bit 0, mask `0x00FF`, `field_width = 8`, `0x3E/0x3F` |

The LH5 differential now covers 18 decoded parts plus the one deliberately broken
link, which both the C and Python decoders must reject. Test totals: **139 → 197
checks**, all passing; the real-ROM acceptance run is unchanged at **926 checks /
231 parts**.

---

## 6. Reproduction

```
# the corpus driver (generic; prints a row per ROM and writes JSON+Markdown)
python tools/bios/corpus_vtx_analyse.py --manifest <manifest.json> \
    --out <results.json> --markdown <table.md>

# CI (fixtures only: no ROM is committed)
python tools/bios/test_vtx_analyser.py

# the local acceptance run, with the 13 control ROMs
python tools/bios/test_vtx_analyser.py --rom-dir tmp/bios/versions \
    --rom-extra tmp/bios/P5G41T-M-LX-ASUS-1101.ROM \
    --award-rom tmp/bios/awd/rom/713D1P53.rom \
    --award-rom tmp/bios/awd/rom/713D1S50.rom
```

The analyser was only ever read: `corpus_vtx_analyse.py` hashes each file before
and after and aborts if a ROM changed. No CMOS, flash, reset or device path was
touched; no ROM was written, and `tmp/` is outside the repository, so no ROM can
be committed.

### 6.1 The requested corpus (Wayback recovery) — hashes

| image | bytes | SHA-256 |
|---|---|---|
| P5G41T-M LX2/GB 0408 ORIG | 1 048 576 | `1893775073F156DAD9C2ACA9195563A1A83B07F5291CD1F8AACE2CEC82EFD144` |
| P5G41T-M LX2/GB 0408 771 | 1 048 576 | `D378661EC7F8FA97D9CDD07040F07FCEE03F153C6720C98782CF62F675671EE5` |
| P5G41T-M LX2/GB 0504 ORIG | 1 048 576 | `95D4715057E3D9AB8D2FDBB4226F38E5ED5E8DFC3E5897AD0EA8D1003F81107C` |
| P5G41T-M LX2/GB 0504 771 | 1 048 576 | `7512837F90143A073A814ADB4839AC0DEB330A343B7CAEDB425DEE4656BD448C` |
| P5K (AHCI mod) | 1 048 576 | `965AD1BF2E084B28323C00E0D7D84CC9814EA11422A4820F6C45AFD280217157` |
| P5K SE (771) | 1 048 576 | `C2ED59A11E537E12BD9C7AB672A0CD5B2CE86451EB9891A31EE8EC80F1A83A22` |
| P43-A7 ORIG | 1 048 576 | `A76DAB38CDE267FF9E723A439F5667F2DB57194AC06CF32C988F58BEC56E6E22` |
| P43-A7 771 | 1 048 576 | `F921CF471447BC19CB595E469504EEEDCE4BD716161E1A5BEA5E8BB71AF5363A` |
| G41T-M6 ORIG | 1 048 576 | `8A061E55FE466A661319F8C4C8A8F077A95951DD0E2BE6A2F8D0A58A4920DFB5` |
| G41T-M6 771 | 1 048 576 | `065D1B092298A26D1B00CB008C70B84FF47831A21FBBF98D6E63D946970DB056` |
| GA-965P-DQ6 ORIG | 1 048 576 | `0791265FA152F32E39E9379AD4A7AE7CFC01C8FDC9E6B8BC4E971F1633EF886F` |
| GA-965P-DQ6 771 | 1 048 576 | `260F46862D6F988903477EA4B8A7753511D31C2DB9A24C2D3B776DC086BC6B5F` |

### 6.2 The secondary corpus — hashes

| board | bytes | SHA-256 |
|---|---|---|
| ASRock P45DE (1.60) | 1 048 576 | `7ACCFFB712B17A95AEF645795141450F8F203C586A9B65ADC86226FFE3071789` |
| ASRock P43C-ME (1.00) | 1 048 576 | `7493E328B041BD4036AFE74448009AEA3CEDC7303564098EFFEA36BBD23E33DC` |
| ASRock G41M-GS (1.30) | 1 048 576 | `9BE1FC5B17C737040EBFE8A96CF3BE39B1BE71A760F5FEF134386BF47E72FFC5` |
| ASRock G31M-GS (1.90) | 524 288 | `FAFB7F74EBF008EFEFD0E19E0AAF12E46C6D88DB5D5ED5FEDFBAC9BE8F3C2E0B` |
| ASRock G41C-S (1.10) | 1 048 576 | `F667DDB344E7C90BBA34DFFC7E8709D63482A34D22F0C6E8B4B85CC562BF2A6E` |
| Gigabyte GA-EP45-DQ6 | 1 048 576 | `7A3133D31D4E75B54058E99D60FC8A14A490445C0B7B24DA74767E7CFAEFBFB3` |
| Gigabyte GA-G31-S3L | 1 048 576 | `909FC1C12354A8C8F6CB4AA287CA8F7EAD5F13944D4E76E41327952AB3DAD39D` |
| Gigabyte GA-G31M-ES2L | 524 288 | `9F2D91CE84ED8FBA0450454BA7DFA8F3396C556A6C4318D0BFD1893C64AB65B0` |
| Gigabyte GA-EP41T-USB3 | 1 048 576 | `8B2133BFC6523B7869773F1350810891DF91E91BDA1986130AE6BD07807DB701` |
| Gigabyte GA-945P-S3 | 524 288 | `2E06E263FA6AF69287FB90E944AAB1A3575BADBB87B1597B626DED13304B7237` |
| Gigabyte GA-8I945GMBX | 524 288 | `9A38D48F24C2642544E2C698DF2D073522A196E3ACD2E8C97743103C94F89DDF` |
| Biostar G31-M7 (G31CM201) | 524 288 | `C12001DCE8A8A68D795DB4FC80FEB3D19AD064AE5D0EF667DB3EBC466D70BA4C` |
| Biostar G31-M7 (09/25/09) | 524 288 | `9C00764163F3E9E0431C72FF9FC91D5A30675A3E2D63278A5B5EA4B6C726D549` |
| Biostar G31-M7 (07/31/08) | 524 288 | `7093586CB50633CFC24AF5CDFA06B55A8651AC276EA389F151E8A6DE502A6B18` |

---

## 7. Limits, stated plainly

* **The live host was never reached.** The requested corpus came from the Wayback
  Machine's snapshots of the page's own URLs, and only 8 of the 637 files were
  ever archived. The 12 requested images are 6 boards; the other 623 remain
  untested. Two archived files were lost to Wayback's own rate-limit/404.
* **Five vendors of the ten.** MSI, Abit, Foxconn, Jetway and Zotac are untested. The
  per-vendor split (ASUS answers, ASRock/Biostar/ECS stop at the window, Gigabyte
  at the vector) must not be extrapolated to them.
* **No F-segment, no live hardware.** Award item derivation was unproven in this
  run; round 4 (§9) proves it from the ROM for the two Dell builds. Nothing in
  any run writes CMOS, flash or a reset.
* **Derived-but-unconfirmed values** are *not* answers: they are the arithmetic
  the analyser performed before refusing, recorded because they show the
  derivation is real. They must not be used to flip a bit.
* **The counterfactual builds are not the analyser.** §4.6 measures what patches
  would unlock; the committed code does none of it.
* **The secondary corpus is stock, not Xeon-patched.** For the analyser's question
  the difference is immaterial (and §4.4 proves it on the pairs where both exist),
  but it is not the corpus the page distributes.

---

## 8. Round 2 — the five local gaps fixed

**Status:** the five confirmation shapes of §4.3 are fixed in the committed
analyser, and the same 26-image corpus was re-run. The six ASUS answers are
**byte-for-byte unchanged** (§8.3); **all 20 refusals moved off the wall they
were stuck on**, and none became an answer, because the next gate is a real
one: the twelve non-ASUS AMI images now stop at `AMI_NO_CROSS_CHECK` (the check
was deliberately not weakened, §8.5) and the Award images stop at their
by-design `AWARD_NEEDS_FSEG` or at the 945-era checksum shape (§8.6).  Round 4
(§9) then takes the two Dell Award images from refusal to answer, because they
carry `_ITEM.BIN` and the Gigabyte boards do not.
**Labels:** **[proved]** measured with the committed analyser on the named image
or fixture; **[inferred]** the reading stated.

### 8.1 The five rules, and why each is structural

| # | old behaviour | new rule | why it is structural | effect on the 26 |
|---|---|---|---|---|
| 1 | `AmiPartOffset` treated `(Hi<<4)+Lo` as a file offset for every image ≤ 1 MiB. It never formed a load base, so a 512 KiB image's links (`0x80000-0xFFFFF`) were read as out-of-image offsets and the chain died | `Base = 0x100000 - ImageSize`; the ABC header's own first link decides whether the chain is physical (link ≥ ImageSize, subtract Base) or image-relative (link inside the image, base 0); every link is range-checked | The base is a function of the image size, not a constant; the header's link is the image's own statement of its address space. A 1 MiB image necessarily has Base 0 (every seg:off is < 0x100000), so it cannot move | **4** `BAD_CHAIN` → `NO_CROSS_CHECK`: ASRock G31M-GS, Biostar G31-M7 ×3. Parts walked: 15/16/16/15 (was 0) |
| 2 | `mov bx,8; div bx` searched in `[AndBx, AndBx+0x80)` | Search the enclosing **RUN_CSEG block** (start/end read from the SLAB container) for the full idiom `mov ax,bx; xor dx,dx; mov bx,8; div bx; mov cl,dl` | Function boundaries do not bound this: the anchor's own routine ends 5 ret/retf instructions before the divide helper in ASUS (which already answers) and 3 in ASRock. The block is the structural unit that contains both; the 11-byte idiom makes the block-wide match more specific, not less. Measured distance: 119 bytes (ASUS), 129 (ASRock/Biostar/ECS) | **8** `NO_DECODER` → `NO_CROSS_CHECK`: ASRock ×4, Biostar P43-A7 ×2, ECS ×2 |
| 3 | Award reset vector must be exactly `EA 5B E0 00 F0` | `EA <off16> <seg16>` with `seg == F000` and target `< 0xFFF0`, **or** `E9 <rel16>` with target `(0xFFF3+rel) & 0xFFFF < 0xFFF0`; then `*MRB*` at EOF-11 and `Award BootBlock` are still required | A reset vector is a control transfer out of the 16-byte cell at F000:FFF0 into the F-segment, not one literal. The form and target are validated; the marker that follows is unchanged | **7** `UNKNOWN_CORE` → 6 × `AWARD_NEEDS_FSEG` + GA-945P-S3 `AWARD_NO_CHECKSUM` |
| 4 | decoded 0x5000 must contain `"Phoenix - AwardBIOS"`, then `v6.00PG` anywhere in the component | Banner = prefix + optional suffix; prefixes `Phoenix - AwardBIOS` and `Award Modular BIOS`; the suffix is reported in `BiosVersion`; an explicit non-6.00PG suffix is refused, an absent suffix is not | A banner is an identity prefix plus a version field, and the container/marker/checksum are the structural Award evidence. The GA-8I945GMBX banner is `Award Modular BIOS v6.00PG` | **1** `AWARD_NO_SYSTEM_BIOS` → `AWARD_NO_CHECKSUM` (GA-8I945GMBX) |
| 5 | item title must equal one of three literals (case-sensitive) | Whole NUL-terminated string matches `[Intel(R) | Intel ] (Virtualization Technology | Virtualization Tech | Vanderpool Technology | Vanderpool)` + optional trailing punctuation, case-insensitively; Award records must point at it with their **Name** field | The string boundary is the item name, and the body is the English item name; help text is a different, longer string and a translated title has different words. No substring search | no corpus movement (the 12 AMI images stop at cross-check first). Fixtures pin the ASRock `tech.` spelling and both negative controls |

### 8.2 The 512 KiB bug, stated exactly

**What the code assumed [proved]:** for `ImageSize <= 0x100000`,
`AmiPartOffset` returned `(Hi << 4) + Lo` and the walker used that as a file
offset. That is only correct when the image fills the 1 MiB real-mode space
(load base 0). A 512 KiB image is mapped at `0x80000-0xFFFFF`, so its links are
physical addresses and need `-0x80000`; the old code never subtracted anything
and therefore "computed the load base as if the image were 1 MiB" (base 0)
rather than `0x100000 - ImageSize`.

**The correct rule [proved]:** `Base = 0x100000 - ImageSize` for images up to
1 MiB. The ABC header's first link tells which convention the image uses: if it
is inside the file the chain is image-relative (base 0); if it is in the
top-mapped window (`>= ImageSize` and `link - Base < ImageSize`) the base is
subtracted. Every link is rejected if it falls below the base or outside the
image.

**Evidence [proved]:** `bio_g31m7.ROM`: ABC at `0x5FFEA`, first link
`0xDF83C`, part header at `0x5F83C = 0xDF83C - 0x80000` (pre=DA1B:0010,
csize=0x798, id=0x08, stored). `asrock_g31mgs.ROM`: `0xE783C -> 0x6783C`.
The analyser now records `ami.load_base` as evidence: **524288 (0x80000)** with
header links **0xE783C / 0xDF83C** on those four images.

**1 MiB images are unaffected [proved]:** their `(Hi<<4)+Lo` is always
`< 0x100000 = ImageSize`, so the rule returns base 0 and the offset is the same
number as before. The analyser's `ami.load_base` evidence on the ASUS 0408
control is 0 with header link `0xB01F4`; all 14 one-MiB AMI images walk the same
part count before and after (20, 21, 19, 24, 19, 21 …). The Python reference
`tools/bios/ami_parts.py` carries the same rule.

### 8.3 Corpus delta — before and after (round 2)

> **Current state:** this section records the round-2 result. Round 3 (§8.8)
> widens `AmiCrossCheck` by the three structural facts of §8.5, and the twelve
> non-ASUS AMI images below **now answer** with those derived bits. The Award
> rows are unchanged by round 3.

| verdict | before | after |
|---|---|---|
| `ANSWER` | 6 | **6** |
| `REFUSED_AMI_NO_DECODER` | 8 | 0 |
| `REFUSED_AMI_BAD_CHAIN` | 4 | 0 |
| `REFUSED_UNKNOWN_CORE` | 7 | 0 |
| `REFUSED_AWARD_NO_SYSTEM_BIOS` | 1 | 0 |
| `REFUSED_AMI_NO_CROSS_CHECK` | 0 | **12** |
| `REFUSED_AWARD_NEEDS_FSEG` | 0 | **6** |
| `REFUSED_AWARD_NO_CHECKSUM` | 0 | **2** |

Per image (`corpus_vtx_analyse.py` over the 26 images, run before and after):

| image | before | after | derived token → bit (refused, unconfirmed) |
|---|---|---|---|
| P5G41T-M LX2/GB 0408/0504 ORIG+771, P5K, P5K SE | ANSWER | **ANSWER** | unchanged (§8.4) |
| ASRock P45DE | `AMI_NO_DECODER` | `AMI_NO_CROSS_CHECK` | `0x16BB` → ext `0x57`/3, mask `0x0008` |
| ASRock P43C-ME | `AMI_NO_DECODER` | `AMI_NO_CROSS_CHECK` | `0x1644` → ext `0x48`/4, mask `0x0010` |
| ASRock G41M-GS | `AMI_NO_DECODER` | `AMI_NO_CROSS_CHECK` | `0x161A` → ext `0x43`/2, mask `0x0004` |
| ASRock G41C-S | `AMI_NO_DECODER` | `AMI_NO_CROSS_CHECK` | `0x15FC` → ext `0x3F`/4, mask `0x0010` |
| ASRock G31M-GS | `AMI_BAD_CHAIN` | `AMI_NO_CROSS_CHECK` | `0x15B3` → ext `0x36`/3, mask `0x0008` |
| Biostar P43-A7 ×2 | `AMI_NO_DECODER` | `AMI_NO_CROSS_CHECK` | `0x15FD` → ext `0x3F`/5, mask `0x0020` |
| Biostar G31-M7 (G31CM201, 09/25/09) | `AMI_BAD_CHAIN` | `AMI_NO_CROSS_CHECK` | `0x1547` → ext `0x28`/7, mask `0x0080` |
| Biostar G31-M7 (07/31/08) | `AMI_BAD_CHAIN` | `AMI_NO_CROSS_CHECK` | `0x1536` → ext `0x26`/6, mask `0x0040` |
| ECS G41T-M6 ×2 | `AMI_NO_DECODER` | `AMI_NO_CROSS_CHECK` | `0x15B8` → ext `0x37`/0, mask `0x0001` (byte `0xB7` is covered by this image's own 34-entry exclusion table; §8.5) |
| Gigabyte GA-965P-DQ6 ×2, GA-EP45-DQ6, GA-G31-S3L, GA-G31M-ES2L, GA-EP41T-USB3 | `UNKNOWN_CORE` | `AWARD_NEEDS_FSEG` | Award; no F-segment supplied |
| Gigabyte GA-945P-S3 | `UNKNOWN_CORE` | `AWARD_NO_CHECKSUM` | Award; 945-era checksum loop is a different shape |
| Gigabyte GA-8I945GMBX | `AWARD_NO_SYSTEM_BIOS` | `AWARD_NO_CHECKSUM` | Award; same 945-era checksum shape |

The last 8 are **not answers** and cannot be: Award item derivation needs a live
F-segment (§5 of [`VTX_ROM_ANALYSER.md`](VTX_ROM_ANALYSER.md)). The three
predicted movements were **8 (gap 2), 7 (gap 3) and 4 (gap 1)** and all three
landed exactly. Gap 5 moved no corpus number, for the stated reason: the item
string is checked after the cross-check, which none of the 12 passes yet.

### 8.4 The six answering images are unchanged (regression baseline)

| image | bank | index | bit | mask | token | cross-check |
|---|---|---|---|---|---|---|
| P5G41T-M LX2/GB 0408 ORIG / 771 / 0504 ORIG / 771 | extended | `0x2B` | 7 | `0x0080` | `0x155F` | `0x8300` |
| P5K (AHCI mod) | extended | `0x4E` | 3 | `0x0008` | `0x1673` | `0x8300` (round 3; was `0x3700`) |
| P5K SE (771) | extended | `0x4B` | 3 | `0x0008` | `0x165B` | `0x8300` (round 3; was `0x36E0`) |

Every decision field in the JSON summary is identical before and after (verdict,
bank, index, bit, mask, setup token, coverage), and the SHA-256 of every image
was identical before and after every run. Round 3 changes two summary fields
only: the P5K/P5K SE `cross_check_token` becomes the width-8 `0x8300` (the real
cross-check, §8.8) instead of the width-3 clamp token, and `evidence_count`
grows by the new `agree`/`not_equality` records. The derived bits are the same.
`0x2A`/7 is the
*control* board (P5G41T-M LX, ten packages + 1101); the corpus's four LX2/GB
images derive `0x2B`/7, and that is also unchanged. The round-2 full local
acceptance run was **1056 checks / 0 failures**, 231 LH5 parts byte-identical,
5 rejected by both decoders. Round 3 is **1152 checks / 0 failures** with the
same 231/5 (§8.8).

### 8.5 What the cross-check would need, with evidence

> **Implemented in round 3.** The three tolerances below, and the P5K trap,
> are implemented in `AmiCrossCheck`; §8.8 records the result. The rest of this
> section is the evidence that motivated them, left as measured.

All twelve non-ASUS AMI images now reach `AmiCrossCheck` and stop there. The
check demands: `mov ax,<token>; lcall <the exact setup-reader entry>`, a token of
a different width from the writer's, and `cmp al,bl` (`38 D8`) within 14 bytes.
The evidence below was read from the decoded SLAB of every image after the five
fixes. **[proved]**

| image | writer token | reader entry | exact-entry width-8 read → compare | second width-8 token → compare | ASRock +0xC read |
|---|---|---|---|---|---|
| ASRock P45DE | `0x16BB` | `F000:7628` | `0x8300` → `cmp al,ah` at +18 | `0x8358` → `cmp al,bh` at +8 | `0x8268` at `F000:7634` (+12), 8 sites |
| ASRock P43C-ME | `0x1644` | `F000:7658` | `0x8300` → `cmp al,ah` +18 | `0x8688` → `cmp al,bh` +8 | `0x8268` (+12) |
| ASRock G41M-GS | `0x161A` | `F000:73DE` | `0x8300` → `cmp al,ah` +18 | `0x8650` → `cmp al,bh` +8 | `0x8268` (+12) |
| ASRock G41C-S | `0x15FC` | `F000:73CE` | `0x8300` → `cmp al,ah` +18 | `0x8630` → `cmp al,bh` +8 | `0x8268` (+12) |
| ASRock G31M-GS | `0x15B3` | `F000:784E` | `0x8300` → `cmp al,ah` +18 | `0x8278` → `cmp al,bh` +8 | `0x8268` (+12) |
| Biostar P43-A7 ×2 | `0x15FD` | `F000:76B2` | `0x8300` → `cmp al,ah` +18 | `0x8648` → `cmp al,bh` +8 | – |
| ECS G41T-M6 ×2 | `0x15B8` | `F000:73BE` | `0x8300` → `cmp al,ah` +18 | `0x8600` → `cmp al,bh` +8 | – |
| Biostar G31-M7 (201, 09/25) | `0x1547` | `F000:788E` | `0x8300` → `cmp al,ah` +18 | `0x82A8` → `cmp al,bh` +8 | – |
| Biostar G31-M7 (07/31/08) | `0x1536` | `F000:780E` | `0x8300` → `cmp al,ah` +18 | `0x82E0` → `cmp al,bh` +8 | – |

Representative bytes (ECS G41T-M6, decoded SLAB `0x35FE`):

```
B8 00 83          mov ax,0x8300
9A BE 73 00 F0    lcall F000:73BE          <- the exact writer reader entry
1E 68 00 F0 1F    push ds ; push F000 ; pop ds
8A 26 BA 02       mov ah,[0x02BA]          <- the byte to compare against
1F                pop ds
38 E0             cmp al,ah                <- at token_site+18, outside +14
74 12             je ...
0F B6 DC          movzx bx,ah
B8 00 83 9A CA 73 00 F0   mov ax,0x8300 ; lcall F000:73CA  (reader+0xC)
E8 62 02          call ...
```

The same bytes with `38 D8` (ASUS 0408, `0x13DD0`) are the shape the current
check already accepts:

```
B8 00 83 9A C8 92 00 F0    mov ax,0x8300 ; lcall F000:92C8
38 D8 74 12                cmp al,bl ; je ...
```

So the cross-check needs to be tolerant of **three structural facts**, and no
more:

1. **The compare register is not fixed.** The corpus compares AL against AH
   (`38 E0`) or BH (`38 F8`); ASUS compares against BL (`38 D8`). The evidence is
   still "the returned byte is compared byte-wise with another 8-bit value".
2. **The compare is not necessarily 14 bytes away.** The 10-byte DS/segment
   prefix that loads AH puts `cmp al,ah` at +18; the `cmp al,bh` form is at +8.
   The structural bound is the end of the enclosing basic block (first
   branch/return after the `lcall`), not a byte count.
3. **Several wide tokens may match.** Each of the 12 carries two different
   width-8 tokens (`0x8300` and the `0x82xx/0x86xx` one). They agree on the
   width class (8), so they corroborate the width rule; the current
   `MatchToken != Token → ambiguous` branch would turn that agreement into a
   refusal. The next round must decide that agreeing width classes are evidence
   and only disagreeing widths are ambiguous.

**The trap for the next round: P5K / P5K SE.** A register-agnostic widening is
not enough by itself. The two P5K images (which must keep answering) contain
`0x8300`/`cmp al,ah` at +18 and `0x82C0`/`cmp al,bh` at +8 *and* the width-3
tokens `0x3700`/`0x36E0` with `cmp al,bl` at +8 that the current check uses. A
rule that accepts every AL compare and then requires a single width would call
those three different widths (3, 6, 8) ambiguous and **lose the P5K answer**.
The P5K `0x3700` context is `B8 00 37 9A ... 38 D8 76 02 86 C3` (compare, `jbe`,
`xchg bl,al`) — a clamp-looking helper, not obviously the setup-reader
cross-check. Any relaxation must re-establish why that site is or is not the
same proof before it is relied on. **A refusal still beats a guess.**

**Entry-point tolerance is optional, not required, for these twelve:** every one
has the wide-token read through the exact writer entry, so the +0xC read is not
needed to pass. If the next round does use the ASRock `0x8268` site, the rule is
"an entry inside the same ret-terminated reader routine" (the +0xC entry is the
same routine entered 12 bytes in), which is structural; the `0x8268` site has no
`cmp al,r8` within 24 bytes, so it would still need (2).

**Measured consequence [counterfactual, not committed]:** a scratch copy of the
committed source with one change — `AmiCrossCheck` returns TRUE — makes **all
twelve answer** with the §8.3 bits (`0x57`/3, `0x48`/4, `0x43`/2, `0x3F`/4,
`0x36`/3, `0x3F`/5, `0x28`/7 ×2, `0x26`/6, `0x37`/0), with checksum kind
`AMI 0x3E/0x3F` and coverage covering the byte. Nothing else was relaxed, and
the ASRock spelling is exercised in that run: without gap 5 the G41-family
ASRock images would then stop at `AMI_NO_ITEM_STRING`. The cross-check is
therefore the **only** remaining gate between these twelve images and answers;
that is why it must be widened by evidence, not bypassed. The counterfactual is
in `tmp/` and was never committed.

**Correction to §4.5's ECS late trap [proved by the counterfactual]:** the ECS
G41T-M6 image's own exclusion table has **34** entries and starts
`2E 2F 33 34 35 36 3E 3F 54 60 62 68 70 A9 C0..D3`; `0xB7` is **not** in it, so
the derived byte `0xB7` is covered by `0x3E/0x3F` and ECS passes the checksum
gate. The round-1 sentence that ECS would be refused by
`AMI_CHECKSUM_NOT_COVER` assumed the ASUS-family table; the table is per image,
as the design says. The twelve tables differ in length (32-84 entries) and
contents, and every derived byte is covered by its own image's table.

### 8.6 Award banners actually carried by the corpus

| image | decoded 0x5000 banner | version reported |
|---|---|---|
| 7 Gigabyte `E9` images + GA-8I945GMBX | `Award Modular BIOS v6.00PG` | `v6.00PG` |
| Dell 713D1P53 / 713D1S50 (controls, not in the 26) | `Phoenix - AwardBIOS v6.00PG` | `v6.00PG` |

**Correction to the round-1 wording:** GA-8I945GMBX does carry `v6.00PG`; what it
lacks is the `Phoenix - AwardBIOS` *prefix*, and that is what the old exact-string
test refused. No image in the corpus carries a prefix with an **empty** suffix;
the optional-suffix path is proved by the `award_banner_no_version.rom` fixture
(empty version, same structural core, same `AWARD_NEEDS_FSEG` gate), not by a
real image. GA-8I945GMBX now gets past the banner and stops at
`AWARD_NO_CHECKSUM`, the 945-era checksum loop being a shape this module does
not know. It still does not answer, and could not without an F-segment.

### 8.7 New CI fixtures, and what still refuses

All generated from constants by `tools/bios/mk_vtx_fixture.py`; no ROM bytes are
committed.

| fixture | shape | asserted result |
|---|---|---|
| `ami_512k_load_base.rom` | 512 KiB image, every part link stored as a 1 MiB physical address | the baseline answer (`0x2A`/7/`0x0080`, `0x37-0xF5`) |
| `ami_decoder_129.rom` | divide-by-8 helper at anchor+129 (the corpus distance) | baseline answer |
| `ami_decoder_0x180.rom` | helper at anchor+0x180, beyond any near window | baseline answer |
| `ami_title_asrock.rom` | `Intel(R) Virtualization tech.` | baseline answer |
| `ami_title_vanderpool.rom` | `Vanderpool Technology` | baseline answer |
| `ami_help_only.rom` | the phrase only inside a long help sentence | `REFUSED_AMI_NO_ITEM_STRING` |
| `ami_other_language.rom` | `Intel(R) Virtualisierungstechnik` | `REFUSED_AMI_NO_ITEM_STRING` |
| `award_e9_vector.rom` | `E9 disp16` reset vector + `*MRB*` | `REFUSED_AWARD_NEEDS_FSEG`, core 6.00PG |
| `award_bad_vector.rom` | `E9 00 00` jumps back into the vector cell | `REFUSED_UNKNOWN_CORE` |
| `award_modular_bios.rom` | `Award Modular BIOS v6.00PG` | `REFUSED_AWARD_NEEDS_FSEG`, version `v6.00PG` |
| `award_banner_no_version.rom` | `Award Modular BIOS` + NUL | `REFUSED_AWARD_NEEDS_FSEG`, version empty |
| `award_451pg.rom` | explicit `v4.51PG` | `REFUSED_UNKNOWN_CORE` |
| `fseg_help_only.bin` | the phrase is only a record's Help string | `REFUSED_AWARD_NO_ITEM` |
| `fseg_translated.bin` | translated item label | `REFUSED_AWARD_NO_ITEM` |

**CI (round 2):** the fixture matrix goes from **197 to 327 checks**, all
passing; the LH5 differential on fixtures goes from 18 parts to **39 parts (+1
deliberately broken link)**, still byte-identical between C and Python. The
local acceptance run is **1056 checks / 0 failures** (the extra 130 are the same
new fixtures), 231 real parts byte-identical, 5 rejected by both decoders.

**What still refuses after round 2, and why [proved]:**

* **12 non-ASUS AMI images** at `AMI_NO_CROSS_CHECK`: the cross-check evidence
  exists (§8.5) but the check is not yet tolerant of it; unchanged by design in
  this round. Round 3 (§8.8) makes all twelve answer.
* **2 Gigabyte 945-era images** (`GA-945P-S3`, `GA-8I945GMBX`) at
  `AWARD_NO_CHECKSUM`: the checksum loop is a 945-era shape, not the 0x2E/0x2F
  loop the analyser knows. Unchanged by round 3.
* **6 Gigabyte images** at `AWARD_NEEDS_FSEG`: the by-design refusal. Award item
  derivation still needs a live F-segment dump. Unchanged by round 3.

Reproduction: the commands of §6, with `--manifest` pointing at the 26-image
manifest and the same `mkdir`-free, read-only driver. The driver still hashes
every image before and after; all 26 hashes were unchanged.

---

## 8.8 Round 3 — the cross-check widened by evidence

**Status:** `AmiCrossCheck` now implements the three structural facts of §8.5
and resolves the P5K/P5K SE trap. All **12 non-ASUS AMI images answer** with the
§8.5 bits; the **6 ASUS answers are unchanged** in bank/index/bit/mask, setup
token and coverage; the **8 Award refusals are unchanged**. The check is still
mandatory: a token with no byte-wise equality consumer, or two cross tokens that
disagree on width, still refuses with `REFUSED_AMI_NO_CROSS_CHECK`.

### 8.8.1 The three rules, and why each is structural

| # | old behaviour | new rule | why it is structural |
|---|---|---|---|
| 1 | only `cmp al,bl` (`38 D8`) counted | accept `cmp al,r8` (`38 /r` with `rm=AL`) **and** the equivalent `3A /r` with `reg=AL`, for any r8 != AL | the value is read into AL and compared byte-wise with another 8-bit value. The register is a scratch choice, not the evidence. AL-vs-AL is rejected because it proves nothing |
| 2 | `38 D8` searched in the 14 bytes after `mov ax,<token>` | decode instructions from the end of the `lcall` to the end of the **enclosing basic block** (first branch/return), and require the compare's flags to be consumed by the **immediately following je/jne** | the ten-byte DS/segment load puts `cmp al,ah` at +18; a byte count is a guess about that prologue. The block end is the structural unit. Requiring the equality branch separates the cross-check (`cmp; je`) from P5K's clamp (`cmp; jbe; xchg`) |
| 3 | `MatchToken != Token` was ambiguous | all accepted cross tokens must agree on the **derived width class**; different token values of the same width corroborate, and only a width disagreement is ambiguous | each image carries two different width-8 tokens (`0x8300` and `0x82xx/0x86xx`). They are different setup questions, so their bank/index/bit payloads differ by design; the width is the derivation the cross-check tests. A width disagreement would move the mask and is refused |

The code also decodes instruction boundaries instead of raw-searching bytes. This
matters for the real P5K bytes: `24 38 C0 E8 03` is `and al,0x38; shr al,3`, and
a raw scanner reads the `38 C0` across the instruction boundary as `cmp al,al`.
That is not an instruction and is not evidence.

### 8.8.2 P5K / P5K SE: the clamp is not the cross-check

The two answering P5K images carry four kinds of exact-reader token. Round 3
re-examined all of them:

| token | bytes after `lcall` | meaning | used? |
|---|---|---|---|
| `0x8300` (w8) | `1E 68 00 F0 1F 8A 26 <a16> 1F 38 E0 74 12` | DS load, `cmp al,ah`, `je` | **yes** |
| `0x82C0` (P5K) / `0x82B8` (P5K SE), w8 | `38 F8 74 0F` | `cmp al,bh`, `je` | **yes**, agrees with `0x8300` on width 8 |
| `0x3700` / `0x36E0`, w3 | `38 D8 76 02 86 C3 59 5B C3` | `cmp al,bl; jbe +2; xchg bl,al; pop; pop; ret` | **no**: a min/clamp helper, not an equality cross-check |
| `0x62D1` (w6) | `24 38 C0 E8 03 5B CB` (and in the other copy `24 07 5B CB`) | `and al,0x38; shr al,3; pop bx; retf` | **no**: no compare instruction at all |

The P5K answer therefore rests on the width-8 pair, not on `0x3700`. The derived
bit is unchanged: P5K `ext 0x4E`/bit 3, P5K SE `ext 0x4B`/bit 3. The analyser
records `ami.cross_check.not_equality` at the `0x3700` compare sites and
`ami.cross_check.agree` for the second width-8 token, so the decision is visible
in the evidence, not implied by a special case. There is no P5K/P5K SE branch in
the code.

### 8.8.3 Corpus delta

`corpus_vtx_analyse.py` over the same 26-image manifest, before and after:

| outcome | before round 3 | after round 3 |
|---|---|---|
| `ANSWER`, ASUS controls | 6 | **6** (unchanged fields; P5K/P5K SE cross token now `0x8300`) |
| `ANSWER`, non-ASUS AMI | 0 | **12** |
| `REFUSED_AMI_NO_CROSS_CHECK` | 12 | **0** |
| `AWARD_NEEDS_FSEG` | 6 | **6** |
| `AWARD_NO_CHECKSUM` | 2 | **2** |

Per image, the twelve newly answering non-ASUS AMI images:

| image | writer token | cross token | bank | index | bit | mask | exclusion entries | coverage |
|---|---|---|---|---|---|---|---|---|
| ASRock P45DE | `0x16BB` | `0x8300` | extended | `0x57` | 3 | `0x0008` | 41 | `0x37-0xF5` |
| ASRock P43C-ME | `0x1644` | `0x8300` | extended | `0x48` | 4 | `0x0010` | 32 | `0x37-0xF5` |
| ASRock G41M-GS | `0x161A` | `0x8300` | extended | `0x43` | 2 | `0x0004` | 45 | `0x37-0xF5` |
| ASRock G41C-S | `0x15FC` | `0x8300` | extended | `0x3F` | 4 | `0x0010` | 40 | `0x37-0xF5` |
| ASRock G31M-GS | `0x15B3` | `0x8300` | extended | `0x36` | 3 | `0x0008` | 51 | `0x37-0xF5` |
| Biostar P43-A7 ORIG | `0x15FD` | `0x8300` | extended | `0x3F` | 5 | `0x0020` | 71 | `0x37-0xF5` |
| Biostar P43-A7 771 | `0x15FD` | `0x8300` | extended | `0x3F` | 5 | `0x0020` | 71 | `0x37-0xF5` |
| Biostar G31-M7 (G31CM201) | `0x1547` | `0x8300` | extended | `0x28` | 7 | `0x0080` | 84 | `0x37-0xF5` |
| Biostar G31-M7 (09/25/09) | `0x1547` | `0x8300` | extended | `0x28` | 7 | `0x0080` | 84 | `0x37-0xF5` |
| Biostar G31-M7 (07/31/08) | `0x1536` | `0x8300` | extended | `0x26` | 6 | `0x0040` | 52 | `0x37-0xF5` |
| ECS G41T-M6 ORIG | `0x15B8` | `0x8300` | extended | `0x37` | 0 | `0x0001` | 34 | `0x37-0xF5` |
| ECS G41T-M6 771 | `0x15B8` | `0x8300` | extended | `0x37` | 0 | `0x0001` | 34 | `0x37-0xF5` |

Every one agrees with the derived bits of §8.5. The two ECS rows also confirm
the §8.5 correction: their own 34-entry table does **not** contain `0xB7`, so
the derived byte is covered by `0x3E/0x3F`.

### 8.8.4 The exclusion table is per image (32-84 entries)

The table length is read from the image. The ASUS controls happen to have 76
entries; the 26-image corpus ranges from **32** (ASRock P43C-ME) to **84**
(Biostar G31-M7 G31CM201 and 09/25/09). The other values are 34 (ECS), 40
(G41C-S), 41 (P45DE), 45 (G41M-GS), 46 (P5K, P5K SE), 51 (G31M-GS), 52 (G31-M7
07/31/08), 71 (P43-A7) and 75 (the four ASUS P5G41T-M LX2/GB images). Every
derived byte is covered by its own image's table. No code may assume the ASUS
76-entry table; `VTX_MAX_EXCLUSIONS` is only a 128-entry array bound, and
`ami.checksum.exclusion_table` records the count actually read.

### 8.8.5 CI fixtures and counts

Six generated fixtures pin the new tolerances (`tools/bios/mk_vtx_fixture.py`,
no ROM bytes committed):

| fixture | shape | asserted result |
|---|---|---|
| `ami_cross_ah.rom` | one cross token, `cmp al,ah` at +18 after the ten-byte DS load | baseline answer, cross token `0x8300` |
| `ami_cross_block_window.rom` | 160 NOPs put the compare at +168, inside one block | baseline answer |
| `ami_cross_after_branch.rom` | a branch precedes the compare; the compare is in a successor block | `REFUSED_AMI_NO_CROSS_CHECK` |
| `ami_cross_double_token.rom` | two different width-8 tokens, both read through the exact reader and equality-compared | baseline answer, `ami.cross_check.agree` |
| `ami_cross_width_disagree.rom` | width-8 and width-3 tokens, both equality-compared | `REFUSED_AMI_NO_CROSS_CHECK`, `ami.cross_check.ambiguous` |
| `ami_cross_p5k_trap.rom` | the P5K shape: writer `0x1673`, width-8 pair, `0x3700` clamp and `0x62D1` `and`/`shr` site, 75-entry table | `ext 0x4E`/3, cross token `0x8300`, `ami.cross_check.not_equality` + `agree`, 75 exclusions |

**CI counts:** the fixture matrix goes from **327 to 423 checks**, all passing;
the fixture LH5 differential goes from **39 to 57 parts** (+1 deliberately broken
link), still byte-identical between C and Python. The local acceptance run goes
from **1056 to 1152 checks / 0 failures**, with the same **231 real parts
byte-identical** and the same **5 parts rejected** by both decoders.

### 8.8.6 Controls and hashes

The six ASUS corpus answers are unchanged in bank/index/bit/mask/setup-token/
coverage (§8.4), including the four LX2/GB `0x2B`/7 and the two P5K-family
`0x4E`/3 and `0x4B`/3. The eleven P5G41T-M LX local acceptance images are still `0x2A`/7.
All 26 ROM SHA-256 values are identical before and after the round-3 runs, and
the driver checks each file's hash before and after analysis; all 26
`rom_unchanged` flags are true. No ROM is committed; the corpus stays in `tmp/`.

---

## 9. Round 4: the Award `_ITEM.BIN` route

The earlier rounds concluded that Award item derivation needs an F-segment dump.
That conclusion was wrong for the two Dell builds and is corrected here: the
25-byte records are inside the `-lh5-` `_ITEM.BIN` member (type `0x40B5`) and
the label reference is an `(index, group)` selector into the `-lh5-`
`_EN_CODE.BIN` member (type `0x4029`), so the analyser can derive the item from
the image alone.  See
[`AWARD_PHOENIX_VTX_TRACE.md`](AWARD_PHOENIX_VTX_TRACE.md) §6.2 for the
derivation and the proof, and [`VTX_ROM_ANALYSER.md`](VTX_ROM_ANALYSER.md) §5
for the two-route design.

The corpus re-run (`corpus_vtx_analyse.py` over the 14 local corpus images plus
the two Dell images; manifest and result under `tmp/bios/corpus/round4_*`):

| group | images | before | after |
|---|---|---|---|
| ASUS/ASRock/Biostar/ECS (AMI95) | 14 | unchanged by this change | 8 ANSWER, 6 refuse as before — the Award route does not touch AMI |
| Gigabyte Award 6.00PG | 6 | 2 `AWARD_NO_CHECKSUM`, 4 `AWARD_NEEDS_FSEG` | **unchanged in this round**: these builds carry `_EN_CODE.BIN` but **no `_ITEM.BIN` member**, so the `_ITEM.BIN` route cannot run and the analyser still asks for an F-segment.  **Round 5 (§10) supersedes this row: the records are embedded in the 0x5000 System BIOS.** |
| **Dell 713D1P53 / 713D1S50** | 2 | 2 `AWARD_NEEDS_FSEG` | **2 ANSWER** — standard bank, `cmosIndex 0x44`, bit 4, mask `0x0010`, status `0x0000`, defaults `0/0`, `coverage_covers_target=0` (no checksum covers `0x44`) |

So the Award-answer count on the available images goes **0 → 2**, and the six
Gigabyte boards are a *clean, evidenced negative*: their `_EN_CODE.BIN` does
contain `Virtualization Technology` (e.g. `giga_g31s3l.ROM` at `0x24CF`), but
there is no `0x40B5` member to hold the records, so the table lives somewhere
this pass did not identify.  The route is proved, not universal.

**CI counts:** the fixture matrix goes from **423 to 445 checks**, all passing
(the three `award_item_*` images, the ROM-route assertions and the decompressed
record-table test).  The local acceptance run goes to **1132 checks / 0
failures**; the LH5 differential is unchanged (231 real parts byte-identical in
the eleven ASUS images, 57 fixture parts, 5 real parts rejected by both).
Every input hash is identical before and after; no ROM or decoded module is
committed.

---

## 10. Round 5: Gigabyte's table is in the System BIOS, not missing

The round-4 conclusion for the six Gigabyte 6.00PG boards was "`_EN_CODE.BIN`
exists but there is no 0x40B5 member, so the table lives somewhere this pass did
not identify."  This round identifies it: the 25-byte records and their page
table are embedded in the **F-segment half of the 0x5000 System BIOS member**.
Gigabyte did not omit the table; it moved it.

### 10.1 The locator, and the Dell control

The 0x5000 member is 131,072 bytes - E000:0000..E000:FFFF followed by
F000:0000..F000:FFFF.  `u16` at member offset **0x1F85D** is the page-table
offset in the F-segment; the table is 6-byte `{start,end,0}` entries terminated
by `0xFFFF`, every non-empty range a multiple of 25, and the records are at
`F000:start + 25*k`.  A record is accepted only when its `(index, group)`
selector at +2 and its help selector at +0x17 both resolve through the
`_EN_CODE.BIN` directory to the VT title/help, and its `cmosMask` is nonzero.

Applied to Dell first, this reproduces the known answer exactly:

| ROM | record | status | cmosIndex | cmosMask | bit | defaults |
|---|---|---|---|---|---|---|
| 713D1P53 | `_ITEM.BIN+0x14BF` | `0x0000` | `0x44` | `0x0010` | 4 | 0/0 |
| 713D1S50 | `_ITEM.BIN+0x14DF` | `0x0000` | `0x44` | `0x0010` | 4 | 0/0 |

The Dell page table is at F000:0AB3 and its offsets are `_ITEM.BIN` offsets,
which is why the same locator covers both layouts: the page table always lives
in 0x5000, only the record module changes.

### 10.2 The six Gigabyte boards

All six ROMs were decoded member by member with `tools/bios/lh5.py`.  Every
`-lh5-` member's header sum and LHA CRC-16 matched.  The `-lh0-` stored blobs
(`MEMINIT.BIN`, `DS3_DDR3.BIN`, `DQ6_DDR2.BIN`, `UTS64K.BIN`) were copied and
inspected, but their header CRC-16 does not match a plain copy — an Award
stored-member detail, not a decode failure — so they are not counted as
CRC-validated; none contains the item table.  None of the six has a 0x40B5
member.  `ggroup.bin` / `ffgroup.bin` are present in four/five builds and
contain `add bx,0x19` sites, but no record in them carries the VT selector; the
item table's page pointer is the 0x5000 one above.  The VT record is unique in
every image:

| board | 0x5000 member | page table | record | status | cmosIndex | cmosMask / bit | defaults |
|---|---|---|---|---|---|---|---|
| GA-8I945GMBX | `945gmbx.BIN` | `0x1653` | `0x10859` (F000:0859) | `0x0000` | **`0x1B`** | **`0x0004`** / 2 | 0/0 |
| GA-945P-S3 | `test.BIN` | `0x1613` | `0x10707` (F000:0707) | `0x0000` | **`0x1B`** | **`0x0004`** / 2 | 0/0 |
| GA-EP41T-USB3 | `P41TUSB3.BIN` | `0x1D63` | `0x106CC` (F000:06CC) | `0x0000` | **`0x1B`** | **`0x0004`** / 2 | 0/0 |
| GA-EP45-DQ6 | `ep45dq6.BIN` | `0x22E3` | `0x10844` (F000:0844) | `0x0000` | **`0x1B`** | **`0x0004`** / 2 | 0/0 |
| GA-G31M-ES2L | `tt.BIN` | `0x17A3` | `0x106B1` (F000:06B1) | `0x0000` | **`0x1B`** | **`0x0004`** / 2 | 0/0 |
| GA-G31-S3L | `test.BIN` | `0x1883` | `0x106C1` (F000:06C1) | `0x0000` | **`0x1B`** | **`0x0004`** / 2 | 0/0 |

`cmosIndex 0x1B` is **inside** the standard `0x2E/0x2F` window (unlike Dell's
0x44), so a flip needs the sum rewritten.  The standard loop (`start=0x10`,
`stop=0x2E`, storage `0x2E/0x2F`) is present in four images: GA-EP41T-USB3
`0xF2EBF`, GA-EP45-DQ6 `0xF2E4D`, GA-G31M-ES2L `0x6A07C`/`0x74D4F`,
GA-G31-S3L `0xE9DA8`/`0xF40D5`.  The two 945-era boards have the already-known
different checksum shape and still refuse at `AWARD_NO_CHECKSUM`; their item
record is proved, but their own coverage remains inferred from the convention.

In every image, `awardext.rom` loads the same page-table pointer with
`mov si,<ptr>` immediately before an `add bx,0x19` loop (GA-G31-S3L
`0x772B`→`0x7735`; the other five are listed in
[`AWARD_PHOENIX_VTX_TRACE.md`](AWARD_PHOENIX_VTX_TRACE.md) §6.3), so the table
found is the one the setup engine itself walks.

The complete member lists (LHA order; no `_ITEM.BIN` in any of the six) are:

| board | members |
|---|---|
| GA-8I945GMBX | `945gmbx.BIN`, `awardext.rom`, `ACPITBL.BIN`, `AwardBmp.bmp`, `awardeyt.rom`, `_EN_CODE.BIN`, `lakeport.vga`, `ICH7RAID.BIN`, `573vpxrl.lom`, `PPMINIT.ROM`, `SBF.BIN` |
| GA-945P-S3 | `test.BIN`, `awardext.rom`, `ACPITBL.BIN`, `AwardBmp.bmp`, `ggroup.bin`, `awardeyt.rom`, `_EN_CODE.BIN`, `rtegpxe.lom`, `PPMINIT.ROM`, `SBF.BIN` |
| GA-EP41T-USB3 | `P41TUSB3.BIN`, `awardext.rom`, `ACPITBL.BIN`, `AwardBmp.bmp`, `ggroup.bin`, `ffgroup.bin`, `y2group.bin`, `awardeyt.rom`, `tgroup.bin`, `t1group.bin`, `t2group.bin`, `_EN_CODE.BIN`, `DS3_DDR3.BIN`, `dbios.bmp`, `usb3.bmp`, `PPMINIT.ROM`, `SBF.BIN`, `RTEGROM.LOM` |
| GA-EP45-DQ6 | `ep45dq6.BIN`, `awardext.rom`, `ACPITBL.BIN`, `AwardBmp.bmp`, `ggroup.bin`, `ffgroup.bin`, `awardeyt.rom`, `tgroup.bin`, `t1group.bin`, `t2group.bin`, `_EN_CODE.BIN`, `ICHAAHCI.BIN`, `jmb10678.bin`, `DQ6_DDR2.BIN`, `ICHARAID.BIN`, `rtegrom.lom`, `dbios.bmp`, `des_dq6.bmp`, `TPMMPDRV.ROM`, `TCGSMI32.BIN`, `PPMINIT.ROM`, `SBF.BIN`, `UTS64K.BIN` |
| GA-G31M-ES2L | `tt.BIN`, `awardext.rom`, `ACPITBL.BIN`, `AwardBmp.bmp`, `ggroup.bin`, `ffgroup.bin`, `awardeyt.rom`, `tgroup.bin`, `t1group.bin`, `t2group.bin`, `_EN_CODE.BIN`, `BLB_1471.DAT`, `MEMINIT.BIN`, `RTEGROM.LOM`, `dbios.bmp`, `PPMINIT.ROM`, `SBF.BIN` |
| GA-G31-S3L | `test.BIN`, `awardext.rom`, `ACPITBL.BIN`, `AwardBmp.bmp`, `ggroup.bin`, `ffgroup.bin`, `awardeyt.rom`, `_EN_CODE.BIN`, `BLB_1471.DAT`, `rtegrom.lom`, `s3.bmp`, `PPMINIT.ROM`, `SBF.BIN`, `MEMINIT.BIN` |

### 10.3 Corpus/CI delta

| group | images | before | after |
|---|---|---|---|
| Gigabyte Award 6.00PG | 6 | 4 `AWARD_NEEDS_FSEG` + 2 `AWARD_NO_CHECKSUM` | **4 ANSWER** (`0x1B`/2/`0x0004`, coverage 1) + 2 `AWARD_NO_CHECKSUM` |
| Dell 713D1P53 / 713D1S50 | 2 | 2 ANSWER (`0x44`/4/`0x0010`, coverage 0) | **unchanged** |
| ASUS/ASRock/Biostar/ECS AMI95 | 14 | 14 ANSWER | unchanged (the Award route is not entered) |

The fixture matrix goes **445 → 455 checks**, all passing.  The new fixture
`award_embedded_item.rom` reproduces the Gigabyte shape from constants (no ROM
byte) and asserts source 3, `cmosIndex 0x1B`, bit 2, and coverage 1.
`tools/bios/award_embedded_item.py --self-test` reproduces both layouts from
synthetic images; the same locator was validated against both **real** Dell
images before it was applied to Gigabyte.

All 16 images in this run (the 14-image local corpus plus the two Dell
controls) kept the same SHA-256 before and after the analysis; no ROM or
decoded module is committed.

### 10.4 What remains unproven

* the 945-era `0x2E/0x2F` shape (two boards), so their checksum coverage is
  inferred, not read;
* that the BIOS's MSR 0x3A gate consumes CMOS `0x1B` bit 2 on each Gigabyte
  board - the record and the page table are proved, the runtime consumer needs
  a live `rdmsr(0x3A)`/CMOS flip, as with Dell;
* whether status `0x0000` is enough for the item to be drawn on every board -
  no Gigabyte menu trace exists here.
