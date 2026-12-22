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

**Definitive run:** §13 is the whole-archive run — **1287 in-scope images,
1228 answer, 59 refuse**, with the ranked refusal taxonomy, the gap /
true-negative split and the four cross-checks.  The earlier sections record how
the analyser got there; §13 is the coverage statement.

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
| Controls still green? | **Yes.** 11/11 original ASUS P5G41T-M LX images still answer *extended `0x2A`/bit 7*, and 2/2 Dell Award images answer from the ROM (§9). The full acceptance run is **926 checks, 0 failures, 231 LH5 parts byte-identical, 5 rejected by both decoders**. **[proved]** |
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
  from vendor family fails twice in this run: **Biostar P31/P43/G31 is AMI**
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
| Dell 713D1P53 / 713D1S50 | Phoenix-Award 6.00PG | answers from the ROM (§9) |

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
the §8.5 derivation: their own 34-entry table does **not** contain `0xB7`, so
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

Award item derivation does not need an F-segment dump for the two Dell builds:
the 25-byte records are inside the `-lh5-` `_ITEM.BIN` member (type `0x40B5`) and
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

---

---

## 11. Round 6 — the live archive: 29 boards, five untested vendors

**Status:** the archive was fetched again with a **plain client** and this time it
answered.  **29 of 29** requested archives downloaded (HTTP 200,
`application/zip`, PK magic), yielding **78 images** from **29 boards across the
five vendors no earlier round had sampled** (MSI, Abit, Foxconn, Jetway, Zotac),
both cores and both flash classes.  **65 of the 78 answer**; **13 refuse** for
**three** reasons, one of which is a new structural shape.  Re-running the 28
existing corpus images with the same binary reproduces the round-5 state exactly
(26 answers, 2 `AWARD_NO_CHECKSUM`).  Across the combined **106 images**: **91
answer, 15 refuse**, no crash, no timeout, every SHA-256 unchanged.

### 11.1 The host was not down. What a plain client actually saw

This supersedes §2.1's "the live host is down" for the asset path.  Every request
below used a normal desktop Chrome `User-Agent`, the listing page as `Referer`,
one connection at a time, **1.2 s** between assets, no retries, no cookies, no
browser automation:

| step | request | answer |
|---|---|---|
| listing | `GET /lga775/modified-bios-lga771-775-xeon/` | 200, 257,938 B, `text/html`, **640** `775bios/...zip` links |
| one asset | `GET .../zotac/G31MAT-A-E.zip` | 200, 1,955,292 B, `application/zip`, starts `50 4B 03 04` |
| the sample | 29 sequential `GET`s | **29 × 200**, `application/zip`, 48,108,480 B total |
| one asset | `HEAD` on the same file | 200, `server: cloudflare`, **`cf-cache-status: HIT`**, `Age: 663` |

No challenge page, no 403 and no 429 occurred in this run.  The `cf-cache-status:
HIT` matters for the honest reading: these bytes came from **Cloudflare's edge
cache**, so the run proves the *URLs are obtainable by a normal client*, not that
the origin is alive, and it says nothing about the 608 archives that were not
requested.  The earlier round's 403s were on a cache `MISS` (§2.1); this round
never saw one.  Pacing was fixed rather than adaptive, and the sample size was
fixed in advance, so no decision here depended on the server's behaviour.

### 11.2 The sample: what was asked for, and why

Chosen for coverage, not volume — the point being to find shapes the analyser has
not met, not to accumulate ASUS/Gigabyte variants of families already covered:

* **the five never-sampled vendors** — MSI (7 boards), Abit (6), Foxconn (6),
  Jetway (5), Zotac (5);
* **both cores** — 26 AMI95 images and 52 Phoenix-Award 6.00PG images;
* **both flash classes** — 15 × 512 KiB, 61 × 1 MiB, and 2 × 4 MiB (a size class
  the corpus had never contained);
* **the era** — 945/945GC/946GZ/965/975X, G31/G33/G41/G43/G45, P31/P35/P43/P45,
  X38/X48, plus one nForce 630i;
* **skipped by design** — more ASUS P5G41T-M LX and more Gigabyte G31/G41.

Every archive carried the now-familiar `ORIG/` + `771/` (or two BIOS versions, or
both) structure, so the microcode-invariance control of §4.4 extends to four more
vendors: in **every** board with an `ORIG`/`771` pair the verdict, bank, index,
bit and mask are identical between the two images.

### 11.3 Per-board verdicts

`corpus_vtx_analyse.py` over the combined 106-image manifest
(`tmp/bios2/manifest_all.json`), committed analyser, no F-segment.  `images` is
the number of images of that board in the sample; where a board carries several
BIOS versions or an `ORIG`/`771` pair they all agree unless shown otherwise.

| board | vendor | chipset | images | size | core | verdict | derived CMOS |
|---|---|---|---|---|---|---|---|
| 945GZM5 | MSI | 945GZ | 2 | 512K | AMI | **ANSWER** | extended 0x3C/bit 1 (0x0002) |
| 975X Platinum PowerUp Edition | MSI | 975X | 2 | 1024K | Award | **ANSWER** | standard 0x44/bit 4 (0x0010) |
| P35NEO3-F | MSI | P35 | 2 | 1024K | AMI | **ANSWER** | extended 0x44/bit 3 (0x0008) |
| P45 Platinum | MSI | P45 | 2 | 4096K | AMI | REFUSED_AMI_NO_ITEM_STRING | - |
| G41M-P28 | MSI | G41 | 2 | 1024K | AMI | **ANSWER** | extended 0x3E/bit 3 (0x0008) |
| X38 Platinum | MSI | X38 | 2 | 1024K | AMI | **ANSWER** | extended 0x66/bit 6 (0x0040) |
| MSI G31M3-L V2 / G31M3-LS V2 | MSI | G31 | 3 | 512K | AMI | REFUSED_AMI_NO_ITEM_STRING | - |
| AW9D | Abit | 975X | 4 | 1024K | Award | **ANSWER** | standard 0x44/bit 7 (0x0080) |
| IP35 Pro | Abit | P35 | 6 | 1024K | Award | **ANSWER** | standard 0x44/bit 4 (0x0010) |
| IP35P | Abit | P35 | 6 | 1024K | Award | **ANSWER** | standard 0x44/bit 4 (0x0010) |
| IX38 GT3 | Abit | X38 | 5 | 1024K | Award | **ANSWER** | standard 0x44/bit 4 (0x0010) |
| IX48 GT3 | Abit | X48 | 5 | 1024K | Award | **ANSWER** | standard 0x44/bit 4 (0x0010) |
| IB9 | Abit | P965 | 2 | 512K | Award | **ANSWER** | standard 0x62/bit 7 (0x0080) |
| 45CM | Foxconn | 945GC | 2 | 512K | Award | **ANSWER** | standard 0x44/bit 4 (0x0010) |
| P35A | Foxconn | P35 | 2 | 1024K | AMI | **ANSWER** | extended 0x5B/bit 5 (0x0020) |
| P9657AA-8EKRS2H | Foxconn | P965 | 2 | 512K | Award | **ANSWER** | standard 0x44/bit 4 (0x0010) |
| G41MX | Foxconn | G41 | 1 | 1024K | AMI | **ANSWER** | extended 0x3D/bit 4 (0x0010) |
| X38A | Foxconn | X38/X48 | 2 | 1024K | AMI | **ANSWER** | extended 0x6B/bit 6 (0x0040) |
| G9657MA-8KS2H | Foxconn | G965 | 2 | 512K | Award | **ANSWER** | standard 0x44/bit 4 (0x0010) |
| 966PDAG | Jetway | 965 | 2 | 512K | Award | **ANSWER** | standard 0x44/bit 4 (0x0010) |
| XBLUE-P31 | Jetway | P31 | 2 | 1024K | Award | **ANSWER** | standard 0x44/bit 4 (0x0010) |
| BI-100 | Jetway | P35 | 2 | 1024K | Award | **ANSWER** | standard 0x44/bit 4 (0x0010) |
| I41M | Jetway | G41 | 2 | 1024K | AMI | **ANSWER** | extended 0x34/bit 5 (0x0020) |
| BI-500 | Jetway | P45 | 4 | 1024K | AMI + Award | **ANSWER** | extended 0x43/bit 5 (0x0020), standard 0x44/bit 4 (0x0010) |
| G31 | Zotac | G31 | 2 | 1024K | Award | REFUSED_AWARD_NO_ITEM | - |
| G41ITX-A-E | Zotac | G41 | 2 | 1024K | AMI | **ANSWER** | extended 0x1A/bit 2 (0x0004) |
| G43-ITX | Zotac | G43 | 2 | 1024K | Award | REFUSED_AWARD_NO_ITEM | - |
| G45-ITX-WiFi | Zotac | G45 | 2 | 1024K | AMI | **ANSWER** | extended 0x26/bit 0 (0x0001) |
| nForce 630i-ITX | Zotac | nForce 630i | 4 | 1024K | Award | REFUSED_AWARD_NO_CHECKSUM | - |

**The 28 existing images are unchanged.**  The same binary reproduces §8.8/§10.3
exactly: ASUS `0x2B`/7, `0x4E`/3, `0x4B`/3; ASRock `0x57`/3, `0x48`/4, `0x43`/2,
`0x3F`/4, `0x36`/3; Biostar `0x3F`/5, `0x28`/7 ×2, `0x26`/6; ECS `0x37`/0;
Gigabyte four answers at `0x1B`/2 and two `AWARD_NO_CHECKSUM`; Dell `0x44`/4.
That is the regression baseline for this round, and it holds.

### 11.4 The refusal taxonomy, ranked

13 of the 78 new images refuse.  Ranked by how many images each shape blocks,
with the existing corpus counted where it shares the reason (106 images total):

| # | reason | blocks (new) | blocks (all 106) | shape | status |
|---|---|---|---|---|---|
| 1 | `REFUSED_AWARD_NO_CHECKSUM` | 4 | **6** | the 0x2E/0x2F loop cannot be located | **new sub-shape** (§11.5) |
| 2 | `REFUSED_AMI_NO_ITEM_STRING` | 5 | **5** | the decoded Multilanguage part carries no VT title | true negative (§11.7) |
| 3 | `REFUSED_AWARD_NO_ITEM` | 4 | **4** | `_ITEM.BIN` and the 0x5000 page table exist, no record matches the VT selector | **new shape** (§11.6) |

Of the shapes the earlier rounds fixed, only the title-string one recurred.
`REFUSED_AMI_NO_DECODER`, `REFUSED_AMI_BAD_CHAIN`, `REFUSED_UNKNOWN_CORE`,
`REFUSED_AWARD_NO_SYSTEM_BIOS`, `REFUSED_AWARD_NEEDS_FSEG` and
`REFUSED_AMI_NO_CROSS_CHECK` — the §4.3 five plus round 2's by-design F-segment
refusal and round 3's cross-check — **did not occur once** in 78 new images.  The
one §4.3 shape that did recur, `AMI_NO_ITEM_STRING`, recurs as a **true
negative** (§11.7), which is the outcome the §8.1 gap-5 rule was built for.

### 11.5 New shape 1 — the Award checksum loop that exits with `jbe`

`AwardFindChecksum` matches a **21-byte exact pattern** (the 20-byte loop plus the
fixed `F1` displacement):

```
33 DB  32 E4  B1 10  8A C1  E6 70  E4 71  03 D8  FE C1  80 F9 2E  75 F1
xor bx,bx ; xor ah,ah ; mov cl,0x10 ; mov al,cl ; out 0x70 ; in al,0x71 ;
add bx,ax ; inc cl ; cmp cl,0x2E ; jne -15
```

On all four Zotac nForce 630i images the loop is present **at the same length and
with the same displacement**, differing in exactly one byte:

```
REFUSED_AWARD_NO_CHECKSUM  nForce 630i-ITX  Zotac  1024K  Award
  expected  ... 80 F9 2E 75 F1     (cmp cl,0x2E ; jne)
  found     ... 80 F9 AD 76 F1     (cmp cl,0xAD ; jbe)   @0x0FCDE4
  bytes     33 DB 32 E4 B1 90 8A C1 E6 70 E4 71 03 D8 FE C1 80 F9 AD 76 F1 B0
  store     @0x0FCDF9  B0 AE E6 70 E4 71 8A E0 B0 AF   (mov al,0xAE ... mov al,0xAF)
```

Two independent differences, and both matter:

1. **the exit branch is `76` (`jbe`), not `75` (`jne`)**, at pattern byte 19.  The
   displacement is the same `F1`, and because `cl` only increments the two
   branches are equivalent here (`loop while cl <= 0xAD` vs `loop until cl ==
   0xAD`).  The detector is an exact-byte test, so one opcode byte defeats it.
2. **the window is not 0x10–0x2D.**  The found loops are `mov cl,0x90 …
   cmp cl,0xAD` with storage `0xAE/0xAF`, and a second one at `0x0FCE0B` is
   0xC0–0xF9 — i.e. these are **extended-CMOS bank** sums, and the standard
   `0x10–0x2D` sum is genuinely absent from the image.  A relaxation that only
   accepted `0x76` would make the analyser report coverage `0x90–0xAD`, which is
   a different claim than "the standard Award sum does not cover this byte".

The store-sequence test the code applies next would **pass** on this image
(`B0 AE … B0 AF`, `hi+1 == lo`), so the branch opcode is the only byte between
these four ROMs and the item route.  This is *not* the 945-era shape of §8.6: the
two Gigabyte 945 boards fail much earlier, where the bytes after `8A C1` are
`BC 26 4E E9 22 B3 28 4E` — not an `out 0x70`/`in 0x71` loop at all.  Same
refusal name, **different cause**, which is why the taxonomy now separates them.

Not fixed in this round, per the brief.  The reading worth carrying forward: the
gate should be "a CMOS-indexed sum loop whose exit branch leaves the loop, over a
window the image itself states", not one 21-byte constant.

### 11.6 New shape 2 — `_ITEM.BIN` present, page table present, no VT record

The two Zotac Award G31MAT/A/E images and the two G43-ITX images refuse with
`REFUSED_AWARD_NO_ITEM`, whose detail line reads *"no 25-byte record carries the
VT-x label selector in `_ITEM.BIN`"*.  The members say the message is too
specific:

| member | G31MAT/A/E | G43-ITX |
|---|---|---|
| `_EN_CODE.BIN` (0x4029) | present, 20,896 B decoded | present, 20,368 B |
| VT title inside it | `Virtualization Technology` at `0x3CFF` | at `0x3C0C` |
| `_ITEM.BIN` (0x40B5) | present, 7,200 B decoded | present, 6,992 B |
| 0x5000 System BIOS | present, 131,072 B | present, 131,072 B |
| embedded page table | parses, pointer `0x0983`, 6-byte rows | parses |

What the analyser expected: a 25-byte record whose label selector at `+2`
(`index, group`) equals the selector the title occupies in `_EN_CODE.BIN`, **and**
whose `+0x17` help selector resolves to the VT help string.  What was found: **no
such record in `_ITEM.BIN`** — and, separately in this round, **no such record in
the 0x5000 page-ranged table either**, which the committed code never looks at
here: `AwardFindItemInEmbeddedTable` is only entered when there is **no** 0x40B5
member (`vtx_rom_analyse.c` §`AwardFindItemInRom`'s `HaveEn && !HaveItem` guard).
Running the repo's independent locator by hand
(`tools/bios/award_embedded_item.py`) on both boards returns
`"error": "no record carries the selector"` with a plausible page table, so the
negative is not an artefact of the route being skipped.

Two readings remain open, and the evidence does not choose between them:

* **true negative** — these boards' setup genuinely has no VT-x item (the title
  string can exist in the shared language dictionary without any menu record
  using it); or
* **a selector-encoding variant** — the record is there under a pair that the
  (index, group) rule does not produce, in which case the string lookup and the
  record search are wrong together and neither can detect it.

What is *proved* is narrower and still worth having: an image can carry **both**
record modules, **and** the VT title, and still yield no record under this rule.
That case did not exist in §8–§10, where the dichotomy was "`_ITEM.BIN` present
and matched (Dell/round 4)" or "`_ITEM.BIN` absent, table in 0x5000
(Gigabyte/round 5)".

### 11.7 A refusal that looks like a true negative — no title in the language part

Five MSI images refuse `REFUSED_AMI_NO_ITEM_STRING`:

| board | images | size | language part (0x21) | VT substring |
|---|---|---|---|---|
| MSI G31M3-L V2 / G31M3-LS V2 | 3 | 512 KiB | decodes, 27,481 B | **none** |
| MSI P45 Platinum | 2 | 4 MiB | decodes, 38,484 B | **none** |

The 0x21 Multilanguage part is the one part the rule inspects
(`vtx_rom_analyse.c`, `PartId != 0x21 → continue`), and on these five images it
**decodes cleanly** — the failure is not a decode gap.  Its text contains
`C1E Support`, `System Thermal` and the thermal help sentence, i.e. the same CPU
feature page the VT item lives on elsewhere, but no `Virtualization`,
`Virtualisation`, `Vanderpool`, `VT-x` or `Virtual Technology` substring in any
case.  On a *working* MSI image the same part decodes to 36,696 B and carries
`Virtualization` at `+6822` (`G41M-P28`).  So the refusal is the analyser doing
its job: the image's own string table has no such item.

Two caveats, stated rather than papered over:

* an image could name the item in words none of those patterns match; the search
  is a fixed pattern list, not a semantic one;
* **MSI P45 Platinum is a 4 MiB container**, a size class the corpus never had.
  The AMI image sits in its **top 1 MiB** (ABC header at `0x3CFFEA`); quarters
  0–2 of the file analyse as `REFUSED_UNKNOWN_CORE`, and the top quarter alone as
  `AMI_BAD_CHAIN` because its part links are 32-bit addresses beyond 1 MiB.  The
  analyser's one-image model still reaches the right BIOS, but what the leading
  3 MiB are is **not identified** in this round.

### 11.8 Cross-check: vendor conventions, and the vendor whose bits scatter

Known answers first.  **Gigabyte `0x1B`/2** holds on every Gigabyte image that
answers — six of the eight in the combined corpus (the four §10 boards plus
`GA-965P-DQ6` ORIG/771); the two 945-era Gigabyte boards still refuse
`AWARD_NO_CHECKSUM`.  **Dell `0x44`/4** holds on both Dell builds.  Neither
derived bit moved.

The Award ABI in this sample is otherwise remarkably uniform — and that is the
interesting part, because it means a *vendor* table would be right for the wrong
reason:

| Award family | derived byte | boards |
|---|---|---|
| `0x44`/bit 4, mask `0x0010` | standard 0x44 | Dell ×2, MSI 975X Platinum, Foxconn 45CM / P9657AA-8EKRS2H / G9657MA-8KS2H, Jetway 966PDAG / XBLUE-P31 / BI-100 / BI-500, Abit IP35 Pro / IP35P / IX38 GT3 / IX48 GT3 |
| `0x1B`/bit 2, mask `0x0004` | standard 0x1B | Gigabyte ×8 |
| `0x44`/**bit 7**, mask `0x0080` | standard 0x44 | **Abit AW9D** ×4 |
| `0x62`/**bit 7**, mask `0x0080` | standard 0x62 | **Abit IB9** ×2 |

**Abit scatters, and it is not the analyser guessing.**  The records are byte
level identical except in the two bytes that carry the answer:

```
Abit AW9D   _ITEM.BIN+0x1238  00 00 09 0A FF FF 80 00 44 80 00 02 ...
                               label 0x0A09  help 0x0A0A  cmosIndex 0x44  cmosMask 0x0080
Abit IP35 Pro _ITEM.BIN+0x1118 00 00 09 0A FF FF 10 00 44 10 00 02 ...
                               label 0x0A09  help 0x0A0A  cmosIndex 0x44  cmosMask 0x0010
Dell 713D1P53 _ITEM.BIN+0x14BF  ... status 0x0000 cmosIndex 0x44 cmosMask 0x0010
```

Same label selector, same help selector, same status `0x0000`, same option range
`0/1` — a different `cmosMask` byte in the record.  IB9 goes further and moves the
byte to `0x62`.  And the split is **stable per board across versions**: AW9D 13
and 17 agree, IP35P v10/v11/v16_beta agree, IX38 v10–v13 and IX48 v10–v12 agree.
So the scatter is *model*-level, not version noise.

The reading to carry forward: **a vendor convention is really a codebase
convention.**  Abit's IP35/IX family shares one Award codebase (`0x44`/4, the same
layout Dell, MSI's 975X, Foxconn and Jetway use); AW9D and IB9 are different
codebases and legitimately differ.  A table keyed on vendor would be wrong twice
inside one vendor here.  What *is* a vendor constant is the **bit-4 / `0x0010`**
form on the Award 6.00PG reference layout — **40 images on 14 board labels across
five vendors** (Abit, Dell, Foxconn, Jetway, MSI) — which is evidence the
derivation is reading the same object everywhere else.

Two more cross-checks from the sample:

* **Core is a property of the file, not the vendor or the board.**  Jetway BI-500
  ships **both** an Award image (`BI5X0KA5.BIN`, `0x44`/4) and an AMI image
  (`BI5X0KA5.ROM`, extended `0x43`/5) under one board name, and both answer.
  Foxconn's 945/P965/G965 boards are Award while its G41/P35/X38 boards are AMI.
* **AMI's extended-bank index is per board** (0x1A, 0x26, 0x34, 0x3C, 0x3D, 0x3E,
  0x44, 0x43, 0x5B, 0x66, 0x6B in this sample) — no vendor constant exists there,
  exactly as §8.8's per-image exclusion tables implied.

### 11.9 What was not obtained, and why

* **608 of the 637 archives were not requested.**  The brief bounds the sample at
  20–30 ROMs to stay polite; 29 archives / 78 images is that bound.
* **Nothing was blocked.**  There was no 403/429 to stop on, so no statement is
  made here about the rest of the archive beyond "the URLs this run touched were
  served".
* **These bytes came from a cache** (`cf-cache-status: HIT`), so they prove
  obtainability, not origin liveness.
* **Two questions the sample cannot settle:** whether the `jbe` loop recurs on
  other nForce Award builds (one board family only), and whether Zotac's
  no-record shape is a true negative (needs a board whose manual documents a
  VT-x setup item, or a live menu trace).

### 11.10 Hashes, reproduction, and the no-write proof

29 archives, 48,108,480 B total; 78 images, 80,216,064 B.  Every archive's
SHA-256 and size:

| # | archive | board | bytes | sha256 |
|---|---|---|---|---|
| 1 | `945GZM5.zip` | 945GZM5 | 782412 | `8F3CD1727FBF7ECC0425424EF8C700EE5CB7DD6FB0369E65850C3348A262809D` |
| 2 | `MS-7246.zip` | 975X Platinum PowerUp Edition | 983025 | `8D4670F49DE4A998328CF98165A4D1BB4DBC62555D3534858E92C0ED4A3795E1` |
| 3 | `P35NEO3-F.zip` | P35NEO3-F | 1170659 | `82D34BA5E0AC527741D08E50257A39A35B5ECB58BAE87FED944385AD58AD15A8` |
| 4 | `MSI-P45Platinum.zip` | P45 Platinum | 1241261 | `09D4A9BABCDA0CAC2D157AAD59EC5CC1ADA4834C431C8F0F76BE40B19154BEEE` |
| 5 | `G41M-P28.zip` | G41M-P28 | 1332687 | `B8185CBD13F4160B6566A6AC66DF3AF812EB05C642A8BF8F95108ED860423DE7` |
| 6 | `x38_Platinum.zip` | X38 Platinum | 1230133 | `0FEC9A24C2F842B1163DF0DDCA117AF4FCB986560E835FDC6E9FE3E1D515F6D0` |
| 7 | `G31M3-L_V2.zip` | MSI G31M3-L V2 / G31M3-LS V2 | 1217062 | `4B8050DEA87582F5FB0983B1A0CD40DE762264F9BBD6491B14DA5E20C1EB3DDA` |
| 8 | `AW9D.zip` | AW9D | 1887341 | `6EDD5D0D453CD58176168AE996E470CDA7DCB2AF5F6B392C148342ECEA91D916` |
| 9 | `IP35-Pro.zip` | IP35 Pro | 3298351 | `783AA5561D8396DB6B4C54597EDE744545F0C29829ABC4C55FBE7DCD65563988` |
| 10 | `IP35P.zip` | IP35P | 2262906 | `AF867C2DEF08793C60A1F617EBD7E42C3CEC65DFA7F17E5D6B8C2360C3365EC3` |
| 11 | `IX38_GT3.zip` | IX38 GT3 | 4748378 | `EC8E2704CAF0732CC9CA837BAD63CC5FFABB18D5888BB7F47E3B245C9CFB0B87` |
| 12 | `IX48_GT3.zip` | IX48 GT3 | 4789614 | `BA27FCDAF5E8DECC639839C1233EFE0EB625BE13EF1E7E7FC6AD28BED655E748` |
| 13 | `IB9.zip` | IB9 | 681776 | `DB36D9E3E44FB750F3600059B548FB741AFB20602E944BE8298B31014B51989E` |
| 14 | `45CM.zip` | 45CM | 787820 | `D404C85079C1C4CDD53318B2A6649038DB81B1C87AD8857A1A20D2117EEC257D` |
| 15 | `P35A.zip` | P35A | 990976 | `CCE360EFE0ACC43571FB0919ACA7948175FF5B2B46C4EAA946625BAC68A1509C` |
| 16 | `P9657AA-8EKRS2H.zip` | P9657AA-8EKRS2H | 803718 | `7C42B200FB1636F9D81E644E3738DA8BEF6C62513666F6D5B6B5872779508187` |
| 17 | `G41MX.zip` | G41MX | 970553 | `D7548E0ABC5204E57DA1FE9AA32BF3C34BA8A13E350BF8F3CA41452CE22DA75F` |
| 18 | `X38A.zip` | X38A | 1154656 | `2CB69C51FFC1B0FCDF45E9D34E6E6E6FE7C141280A0039C09011CE0C9C00D59F` |
| 19 | `G9657MA-8KS2H.zip` | G9657MA-8KS2H | 818944 | `F1E5C05C03FFF47EF885C6BE0548BB69614C9E2B9EE381FD7741F16F61EF8D54` |
| 20 | `966PDAG.zip` | 966PDAG | 697721 | `05B7563237D0BE48F80FE747E445391CCC08B4B22FAB07D8CA8BE0F5AC2CC0D1` |
| 21 | `XBLUE-P31.zip` | XBLUE-P31 | 905605 | `679F8C0F4F177D31E2009CC578D6EDE01269DF0888B0919D7CD3AC5669E14C1F` |
| 22 | `BI-100.zip` | BI-100 | 741148 | `EAA9542F20E0B521C5B57D73A12C2E8329A1C8F6598C3D1726275209B41838B7` |
| 23 | `I41M.zip` | I41M | 992729 | `8CFE4DC14A2170994D7ECD432AAB6A52005FA4E0483CB031D8A5034BE3320E75` |
| 24 | `BI-500.zip` | BI-500 | 2157762 | `9E37324E0C333D523F56AFEB0073A8EC079B0EEB4C2DCE7C48ACC18319C10D3E` |
| 25 | `G31MAT-A-E.zip` | G31 | 1955292 | `735C0AD507BF8B7B5FFFF926BA61619095D5C328F48933F6BC9FB6FBCF620A0D` |
| 26 | `G41ITX-A-E.zip` | G41ITX-A-E | 1069476 | `72CFC81A4F9D85AC1894403CC6E7D9531088B2C770EB48D31E8993939D23946F` |
| 27 | `G43-ITX.zip` | G43-ITX | 1177762 | `C1E211FFD8C5A240E98DD0A79467A3D56B9C85F8D1122E5B6AFCEB0F520218B2` |
| 28 | `G45ITX-B-E.zip` | G45-ITX-WiFi | 2590456 | `35869EF5D536C6E3D819CC97EF24D9A75A95BA0560CE5372DA25745E4A294496` |
| 29 | `NF630I-D-E.zip` | nForce 630i-ITX | 4668257 | `077B2F1A024E3446D3EB61FD4D307B762457968C7B64FC018EC073FA35A913E1` |

Every extracted image's SHA-256 and size:

| image | bytes | sha256 |
|---|---|---|
| `01_msi_945GZM5__ALT__v0__A7267IMS.930` | 524288 | `AA1C8B6F6ED63B9190297F9751EBA5B43FFA0E759A7F2E6F64270EEC45B5A6D5` |
| `01_msi_945GZM5__ORIG__v0__A7267IMS.930` | 524288 | `6970435F14D422AB1DE6F43C74F3C7DF5E7E63AA1C27D13B4FDB4A2090020931` |
| `02_msi_MS-7246__771__v0__W7246IMS.790` | 1048576 | `75321AF6F4DFD97466EF6BCB003F4F393C89699D6689C509F9A6065C7C985121` |
| `02_msi_MS-7246__ORIG__v0__W7246IMS.790` | 1048576 | `9A5563261F7CF63549B773E794DAE8732BA9BFACCB9FCB15237E8BCA8FFBE846` |
| `03_msi_P35NEO3-F__771__v0__bios1.bin` | 1048576 | `ED5D3C7EF669ABBB9C0C5506F17EE20177DAB29657C111EE5E7BAD22F027E007` |
| `03_msi_P35NEO3-F__ORIG__v0__bios1.bin` | 1048576 | `82EFD4F0972672E9156270C6486EB35157BD1DA41C404EA00E9076A3BF9EE77C` |
| `04_msi_MSI-P45Platinum__771__v0__A7512IMS.160` | 4194304 | `FB0AD051CFF2927186591A5567A837759FFB7069417C8AE46EAB96384A5F02CC` |
| `04_msi_MSI-P45Platinum__ORIG__v0__A7512IMS.160` | 4194304 | `4000AF90F27121743034F549FF85D9E13581303324FBAA4936DC8D1B1173F2E0` |
| `05_msi_G41M-P28__771__v0__A7592IMS.QB0` | 1048576 | `FAADC978789D5F640F22163C92F839A0C492CACDE42380B5963E3EBC638E0061` |
| `05_msi_G41M-P28__ORIG__v0__A7592IMS.QB0` | 1048576 | `2530CB75AC5F57A007B993781A3CE07EE94ED118C6B0CAA0384A60293C2DB86E` |
| `06_msi_x38_Platinum__771__v0__A7353IMS.150` | 1048576 | `A68F75B00AD738D8A2053B225F5F9320AD8227B2A16CB2A35291BE4C1A6EF011` |
| `06_msi_x38_Platinum__ORIG__v0__A7353IMS.150` | 1048576 | `1D715992FBA7FF5AA72978D0AAABAEE27633B9FDA59753242024E4E42E24FA73` |
| `07_msi_G31M3-L_V2__771__v0__A7529IMS.280-45nm` | 524288 | `CDFB27BD2FC6D6A605EFC896B3BA0490FE5847C514E12BE94F99FD556F667E76` |
| `07_msi_G31M3-L_V2__771__v0__A7529IMS.280-65nm` | 524288 | `3B5316658961AEDA1B245885C31DCBCF4BDEBD2AFCA9D2566C9A86DEAA8F54C4` |
| `07_msi_G31M3-L_V2__ORIG__v0__A7529IMS.280` | 524288 | `501BD47B0628C8C9908737A4F0CA97AAA3B5567C23CFC76769B5489DAC488F34` |
| `08_abit_AW9D__771__13__AW9D_13.BIN` | 1048576 | `A225ADA218EB75027A9CFBBA7E8BFD00A85A542700531273892352866A4F4E66` |
| `08_abit_AW9D__ORIG__13__AW9D_13.BIN` | 1048576 | `D7757A5359B71C36A40B6799FFDC05B92EE852F70AEBBE488D29866B176389A0` |
| `08_abit_AW9D__771__17__AW9D_17.BIN` | 1048576 | `DB85897DF9C6DDE63E1CF3D8CE6D6F1653B553381FC344A014F967CA649F8E2D` |
| `08_abit_AW9D__ORIG__17__AW9D_17.BIN` | 1048576 | `20B16B9A3453B082DA268DBB8EBB0F8E34501D75F4397B29BDA047410C11C0BE` |
| `09_abit_IP35-Pro__771__ID14__M629B_14.BIN` | 1048576 | `069F96A7D74E93988DFE666562D3851900C18D8B8CE670E001DD76E287061693` |
| `09_abit_IP35-Pro__ORIG__ID14__M629B_14.BIN` | 1048576 | `CC6053EF20C94A27F228F9A11B2F15241C3ADDBBFDAFDE97BBC46A1CEA7A66CB` |
| `09_abit_IP35-Pro__771__ID17__M629B_17.BIN` | 1048576 | `14AC32436FEED379727656C41948F7DD1E09F968EE3487C3A6EE2EC32D734FCA` |
| `09_abit_IP35-Pro__ORIG__ID17__M629B_17.BIN` | 1048576 | `84642137BD311EC5B945C83A78CF0577517DC567E3974DECB54DF2C04912625D` |
| `09_abit_IP35-Pro__771__ID18__M629B_18.bin` | 1048576 | `C0C5FFFFB00010A980F80DD9EE5490944F5FB0038E24597693EC0D55BA646ED6` |
| `09_abit_IP35-Pro__ORIG__ID18__M629B_18.bin` | 1048576 | `C5DCB007900235ED5618BEFF7D1C1E0572CF69DAA94E65ABB64373FBE352D13D` |
| `10_abit_IP35P__771__v10__M724L_10.BIN` | 1048576 | `0F902D7E89403A24622EC1A0A5E4D0039C72B1562439AF8052FD3B2E56818199` |
| `10_abit_IP35P__ORIG__v10__M724L_10.BIN` | 1048576 | `D564ECC4E61CB6E0F24780D348246A5156EE7CF8D64E6511417E39963B152EB8` |
| `10_abit_IP35P__771__v11__M724L_11.BIN` | 1048576 | `4D81FFB50E9B60AFD1B1579D01C3B2A7653A639D89688D5E042AD391D192EA85` |
| `10_abit_IP35P__ORIG__v11__M724L_11.BIN` | 1048576 | `42641CCBD986568B5B2031029F8950E74042ECCE11EA5EE5CD30C6681108F33B` |
| `10_abit_IP35P__771__v16_beta__IP35P_16_Beta.bin` | 1048576 | `A852AA0EAECC277D110EFF0835F720E68D1958B25BC94789C3C8A2C9F8A7D54A` |
| `10_abit_IP35P__ORIG__v16_beta__IP35P_16_Beta.bin` | 1048576 | `07637AFDE6D4C1E406650883A597C08B4CF7488BB20F39ABDD8A4EAF849E964C` |
| `11_abit_IX38_GT3__771__IX38_GT3-E0_SUPPORT__M703A.bin` | 1048576 | `5F9E48D79930D6C2612D3D227BA19AD7C5ED060788F12A5BBF5C68A9770EAE9B` |
| `11_abit_IX38_GT3__771__IX38_GT3-V10__M703A_10.BIN` | 1048576 | `07AE45A743BCE9074A69399BE3E8AA5BCF93FBFA5ADD15250DE41BFCB7ED3793` |
| `11_abit_IX38_GT3__771__IX38_GT3-V12__M703A_12.BIN` | 1048576 | `5C7024E05D71DA616149F2500F815BC343016E2293835CB6FDD2F2CF75E0E4F9` |
| `11_abit_IX38_GT3__771__IX38_GT3-V13__M703A_13.bin` | 1048576 | `E5216A1ADB0C195FA9ACF8569A5C822786C3CAF5BBF9802272CCFAEB6E826E4F` |
| `11_abit_IX38_GT3__ORIG__IX38_GT3-V13__M703A_13.bin` | 1048576 | `52D540377E11E5E6A10C8F9B81E7D071FA833C09209EE890371BA21163687FF9` |
| `12_abit_IX48_GT3__771__IX48_GT3-E0_SUPPORT__M703D.bin` | 1048576 | `ED5B4351372DD40A20878B2AF342733F04F9399D4D2B5B6EBE128AA23278AF44` |
| `12_abit_IX48_GT3__771__IX48_GT3-V10__M703D_10.BIN` | 1048576 | `D9485FD70F6A05F1E335027BEF079EA8FBC3228FBAC23027F67D74FD56116A4C` |
| `12_abit_IX48_GT3__771__IX48_GT3-V11__M703D_11.BIN` | 1048576 | `54900B681CFBB13A8A2FA94A84AD6267A8A82B4F8A14589FB172DD54C73B9448` |
| `12_abit_IX48_GT3__771__IX48_GT3-V12__M703D_12.bin` | 1048576 | `EA6DD5DF9ACBD87D5EFA6944AF149B170E782307D41D90CF16159B385212281C` |
| `12_abit_IX48_GT3__ORIG__IX48_GT3-V12__M703D_12.bin` | 1048576 | `D5B1E12A0BF478E28F790E6EE5EBE5CDBB51A41B767212C08C0EF1F75821D9D4` |
| `13_abit_IB9__771__v0__M615B_15.BIN` | 524288 | `779D7BD2492DFD1B4E93BB3BD59C8058938C4FE62DAAF8D67A03125C18C4DDC8` |
| `13_abit_IB9__ORIG__v0__M615B_15.BIN` | 524288 | `760106E5F644FE003CDC3460A07B232A55A9C7256620CDCB14A6E3D4BFA80C65` |
| `14_foxconn_45CM__771__45CM__731F1P27.BIN` | 524288 | `30A005A07C860611BECF6BEAAFA0C7C84E511E05C12122AE07539E4185D77CB0` |
| `14_foxconn_45CM__ORIG__45CM__731F1P27.BIN` | 524288 | `2A3C24CA76F1EAB5899E9662A32FB1F04B8178BD465B50155D2D73F35EE3E5B9` |
| `15_foxconn_P35A__771__v0__6B3F1P43.ROM` | 1048576 | `40237D923E5CE870F9154A91D8B32FA27486943D046DA65721F039CCA786F1DD` |
| `15_foxconn_P35A__ORIG__v0__6B3F1P43.ROM` | 1048576 | `3B3F12CE0656B950A5771DD7D479FC90B76B9EB9AFC34D5B2F02714413D0B65B` |
| `16_foxconn_P9657AA-8EKRS2H__771__P9657AA-8EKRS2H__638F1P51.BIN` | 524288 | `F018329D0C4F4226B718283266F98C35F4E052B27473A357F444B2A4FBD47437` |
| `16_foxconn_P9657AA-8EKRS2H__ORIG__P9657AA-8EKRS2H__638F1P51.BIN` | 524288 | `F2614BC8264614D403B16BDA5D09E4F2BC2247A36C90B4793D58A6DD1C6D2F3D` |
| `17_foxconn_G41MX__771__G41MX__875F1P06.ROM` | 1048576 | `AAA11ED5F155AD0340CBC27CF109DB8C6D87472FD28BEA1E4F9029D589907AC1` |
| `18_foxconn_X38A__771__v0__723F1P14.ROM` | 1048576 | `3D72A1AF521FC77844C9C8FF36DF7CACA1A7CBD9BD83F6EFE256D5C6B65E718A` |
| `18_foxconn_X38A__ORIG__v0__723F1P14.ROM` | 1048576 | `EF5285B06351ABB65661BE50F492F22AA4927D57AECF08DD640FE4EE5B6F7712` |
| `19_foxconn_G9657MA-8KS2H__771__G9657MA-8KS2H__631F1P61.BIN` | 524288 | `5D87D4AC2EDE2B04C4D81E4442D61A04990554D1A2FBFA32E0348184E4DB7012` |
| `19_foxconn_G9657MA-8KS2H__ORIG__G9657MA-8KS2H__631F1P61.BIN` | 524288 | `23B6EB7A4E5E343459B590FEAAA7ABD515F5CEC5C0415D4D9F7B2DDF6A07DBDF` |
| `20_jetway_966PDAG__771__v0__966PDAA6.BIN` | 524288 | `69D649CC47E2B0CE976E38111010234DEABD088D56065B47B1B066944546D84A` |
| `20_jetway_966PDAG__ORIG__v0__966PDAA6.BIN` | 524288 | `ABFF30B588C9953437A7F03E79155B52BDC563B91DED37EC91926E5367F2E7C3` |
| `21_jetway_XBLUE-P31__771__v0__XBP31A02.BIN` | 1048576 | `C9E36B588B3A41C6B158BC4686F1218A30BD8643B8FF405A42177185ADCB15D6` |
| `21_jetway_XBLUE-P31__ORIG__v0__XBP31A02.BIN` | 1048576 | `0E1EE58D09109570885F3C4ACF44C23287F6E765DB0EDE726C277758D20DCCF1` |
| `22_jetway_BI-100__771__BI-100__B100KUJ2.BIN` | 1048576 | `6D63C896565BF6EAAD261535040A3C0A4DDA53B6DAA6411FF8A5033FEED28EB1` |
| `22_jetway_BI-100__ORIG__BI-100__B100KUJ2.BIN` | 1048576 | `201C7B1876D585496A21E619DA7DB958CCC6601C02553272601B3C80B180104D` |
| `23_jetway_I41M__771__I41M__HTI4MA04.ROM` | 1048576 | `7DFCEAB9DFA8AEA130E55372F3A0A809BFAEEF3524944804C5F3018DF6282D89` |
| `23_jetway_I41M__ORIG__I41M__HTI4MA04.ROM` | 1048576 | `E6B138D3B32A2DBA0E50DE9F610B9BC98B5586EEA109580EFD6169D94E48E25C` |
| `24_jetway_BI-500__771__v0__BI5X0KA5.BIN` | 1048576 | `282A480AE82F3A2A5D96A40749E1396944B0F8F7521292CDFC15BCFA044D5D4E` |
| `24_jetway_BI-500__771__v0__BI5X0KA5.ROM` | 1048576 | `2FAFB28BAB7517F8DE86654E00FD5AE67811420747C1CA2B706B0A6BF9174884` |
| `24_jetway_BI-500__ORIG__v0__BI5X0KA5.BIN` | 1048576 | `A4BB422DEAAE5512E416A6BA0569B050B7B6ACFB6448777E04BE1FD5E4FC5C11` |
| `24_jetway_BI-500__ORIG__v0__BI5X0KA5.ROM` | 1048576 | `E32468BEDC73F66113D6D9AB77E1D632196AFEF0A764FEA19C1125CB824B587C` |
| `25_zotac_G31MAT-A-E__771__G31MAT-A-E__I0424FZT.BIN` | 1048576 | `407EE448060532F78D8E4BE6A545145B4167593F5843EB9DDCB9C02252B54020` |
| `25_zotac_G31MAT-A-E__ALT__G31MAT-A-E-ae4__I0424FZT.BIN` | 1048576 | `4D80A9F190156223CC257D1CABE5F04A7CE1576D11D6F8DB6FF2D3DFF03D824A` |
| `26_zotac_G41ITX-A-E__771__v0__I0222FZT.rom` | 1048576 | `9F96C642047021A7F0536457D3A96003718CBE37709308F27B863AD65B3C4FFB` |
| `26_zotac_G41ITX-A-E__ORIG__v0__I0222FZT.rom` | 1048576 | `CC46E160FAFEF36F8DFDF7C7BF31DCD92D8F487247BA47959F621508766738D4` |
| `27_zotac_G43-ITX__771__v0__I1218FZT.BIN` | 1048576 | `D500FCD6BC5E77F192797C398326F562F5EE94381A14A7568BE1DD7055783DF9` |
| `27_zotac_G43-ITX__ORIG__v0__I1218FZT.BIN` | 1048576 | `49EAFB86628F50EAC2A072418548D184AC66EEDD936C177D00C0FC3BAAB537A0` |
| `28_zotac_G45ITX-B-E__771__G45ITX-B-E__I1101FZT.rom` | 1048576 | `3BDA92290A46695AEA9DE69F33A60135BAC6AB7B26E13B0B990F11870AEC7F37` |
| `28_zotac_G45ITX-B-E__ALT__G45ITX-B-E-A135_(G45)_1011__I1101FZT.rom` | 1048576 | `BEA8E7E429658B14D2F98A1FB3CAF24B115CB76586FB71E7F595B0B51E9F5897` |
| `29_zotac_NF630I-D-E__771__NF630I-D-E__N1217_Zb.BIN` | 1048576 | `A1564D0CCF27862F57D572D0415EE4444C9A41095D4264E40AD1B2DEFA8DC28A` |
| `29_zotac_NF630I-D-E__771__NF630I-D-E__N1217_Zc.BIN` | 1048576 | `7AF5E0F52CB94FC12DFDA7EE98188086201B97C956140148C0883428EED1D4A2` |
| `29_zotac_NF630I-D-E__ALT__NF630I-D-E-AF3__N1217_Zb.BIN` | 1048576 | `454671B6E8412E8089C385A3851C04AADBE65D1920B8B780295CB1E3133CC3BA` |
| `29_zotac_NF630I-D-E__ALT__NF630I-D-E-AF3__N1217_Zc.BIN` | 1048576 | `5988B4185E1A30885CDE712FA782A4B4A4D7641A66E08E436787FDF71B64E66F` |

No ROM left `tmp/`; nothing in this section is committed except this text and the
hash tables.  The analysis is read-only: `corpus_vtx_analyse.py` hashes every
image before and after the run and fails if a hash changes — **all 106
`rom_unchanged` flags are true**, every verdict exited 0, and the slowest image
took well under a second.  Reproduction:

```
python tools/bios/corpus_vtx_analyse.py --manifest tmp/bios2/manifest_all.json \
    --out tmp/bios2/results_all.json --markdown tmp/bios2/results_all.md
```

The sample was fetched with a plain `curl` client at 1.2 s intervals
(`tmp/fetch_sample.py`); the archive list is `vtx_lga775_offered.csv` rows, and
the eight columns of §11.3 come from the analyser's own `analyse` output.

---

## 12. Round 7 — shape, not constants: 101/106, five evidenced true negatives

**Status:** the same 106-image manifest, re-run with the round-7 analyser.
**101 answer, 5 refuse, 0 crash, 0 timeout, every SHA-256 unchanged.**  The
five refusals are one reason (`REFUSED_AMI_NO_ITEM_STRING`) on five MSI images,
and §12.5 gives the evidence that each is a true negative.  No refusal in the
corpus is an unexplained gap.  The canonical run is
`tmp/bios2/results_round7.json`; the round-6 baseline is
`tmp/bios2/results_round7_baseline.json` (91 answers, 15 refusals), which
reproduces `results_all.json` exactly.

### 12.1 Answers before and after

| slice | before | after | delta |
|---|---|---|---|
| all images | 91 / 106 | **101 / 106** | **+10** |
| AMI95 cores | 39 / 39 | 39 / 39 | 0 |
| Phoenix-Award cores | 52 / 62 | **62 / 62** | **+10** |
| true-negative refusals | 5 (evidenced in §12.5) | 5 | 0 |
| our-gap refusals | 10 (§12.2.1, §12.2.2) | **0** | **-10** |

Per vendor (answered / images):

| vendor | before | after |
|---|---|---|
| ASRock | 5 / 5 | 5 / 5 |
| Abit | 28 / 28 | 28 / 28 |
| Asus | 6 / 6 | 6 / 6 |
| Biostar | 5 / 5 | 5 / 5 |
| Dell | 2 / 2 | 2 / 2 |
| ECS | 2 / 2 | 2 / 2 |
| Foxconn | 11 / 11 | 11 / 11 |
| Gigabyte | 6 / 8 | **8 / 8** |
| Jetway | 12 / 12 | 12 / 12 |
| MSI | 10 / 15 | 10 / 15 |
| Zotac | 4 / 12 | **12 / 12** |

The ten newly answered images, with the route that answered:

| board | images | core | cmos/bit/mask | item source | checksum |
|---|---|---|---|---|---|
| Zotac nForce 630i-ITX | 4 | Award | 0x44 / 4 / 0x0010 | `_ITEM.BIN` | second loop, logical 0x40–0x78, storage 0x7B/0x7C |
| Zotac G31MAT/A/E | 2 | Award | 0x44 / 4 / 0x0010 | `_ITEM.BIN` | 0x10–0x2D, no cover |
| Zotac G43-ITX | 2 | Award | 0x44 / 4 / 0x0010 | `_ITEM.BIN` | 0x10–0x2D, no cover |
| Gigabyte GA-945P-S3, GA-8I945GMBX | 2 | Award | 0x1B / 2 / 0x0004 | embedded table | first loop, 0x10–0x2D, storage 0x2E/0x2F |

### 12.2 What was changed, and the round-6 readings it disproved

#### 12.2.1 The Award checksum is a shape, and the NMI bit is not a bank

Round 6 matched one 21-byte constant and stopped at the first hit.  The
round-7 matcher recognises the structure instead:

* `xor bx,bx ; xor ah,ah ; mov cl,<raw start>`;
* `mov al,cl`, then a CMOS access: either the inline `out 0x70`/`in 0x71`
  pair, or a `mov sp,imm16; jmp helper` thunk whose helper contains both
  port accesses and a `ret` (the Gigabyte 945-era spelling);
* `add r16,ax ; inc cl ; cmp cl,<raw stop>` and **any** conditional branch
  whose target is exactly the loop body (`jne`, `jbe`, …);
* `mov al,<raw hi>`, the same inline-or-thunk CMOS access, `mov ah,al`,
  `mov al,<raw lo>` with `hi+1 == lo`;
* up to two distinct loops are kept, and the one whose logical window covers
  the item's CMOS byte is selected.

**Correction to §11.5.**  The raw immediates are not extended-bank indices.
`mov cl,0x90` means *CMOS 0x10 with the NMI-disable bit set*, and
`mov al,0xAE` stores to CMOS 0x2E; this is exactly how
`docs/CMOS_TOGGLE_DESIGN.md` §3.1 decodes the reference Dell routine.  The old
`& 0x7F` was hardware semantics, not a convention, and the new code keeps it:
`Start = raw_start & 0x7F`, `End = (raw_stop & 0x7F) - 1`, storage bytes
`& 0x7F`.  The raw immediates are recorded as evidence
(`award.checksum.loop`), the coverage fields are logical CMOS bytes
(`award.checksum.logical`, `award.checksum.storage`).

That also means the **second loop is real and was missed before**.  A
0xC0/0xF9 loop is logical 0x40–0x78 with storage 0x7B/0x7C, and many Award
boards carry both a 0x10–0x2D loop and a 0x40–0x7C loop.  Twenty of the 91
existing answers changed in the checksum they name (six only the family name,
fourteen also the selected window):

| change among old answers | images | effect |
|---|---|---|
| `Award 0x2E/0x2F` -> `Award CMOS loop`, same 0x10–0x2D window | 6 | name is now the family, coverage did not move |
| `none` -> `Award CMOS loop`, logical 0x44–0x7C (12) or 0x62–0x7C (2) | 14 | the item's byte **is** covered by the second loop; a flip must rewrite it |

The remaining 71 old answers have byte-identical checksum fields.  The six
Gigabyte 0x1B answers still name the 0x10–0x2D loop.  This is a correctness
gain, not a coverage change: the old code reported “no checksum” for a byte
that the image's own second loop sums.

**The two Gigabyte 945-era boards do have a checksum loop.**  §11.5 read
`8A C1 BC 26 4E E9 22 B3 28 4E` as “not an out/in loop at all”.  It is: the
`BC`/`E9` is a stack-based thunk to a helper at `0x6A144` that contains
`E6 70 … E4 71 … C3`, and the rest of the loop (`03 D8 FE C1 80 F9 AE 75 ED`,
store `B0 AE … 8A E0 B0 AF`) is intact.  Both boards now parse the loop and
answer from their embedded VT record (`0x1B` bit 2).  The “no loop” reading was
our gap, not a true negative.

The three outcomes are now distinct names:

| outcome | reason | corpus |
|---|---|---|
| no `mov cl`/`mov al,cl` loop at all | `REFUSED_AWARD_NO_CHECKSUM` | 0 images; negative fixture `award_no_checksum.rom` |
| loop start exists, shape not recognised | `REFUSED_AWARD_CHECKSUM_SHAPE` | 0 images; negative fixture `award_thunk_bad_target.rom` |
| complete loop(s) | answer, with derived logical window/storage | 62 Award answers |

#### 12.2.2 Both item routes, always

`AwardAnalyse` used to enter the embedded-table route only when there was no
`0x40B5` member (`HaveEn && !HaveItem`).  It now:

1. tries `_ITEM.BIN` (with `_EN_CODE.BIN` selector resolution);
2. if that misses and is not ambiguous, tries **every** LH5 member large
   enough to hold the F-segment page table, in System-BIOS-first order, each
   gated by its own Award banner and page table;
3. reports the route in `award_item_source` (2 = `_ITEM.BIN`, 3 = embedded).

The both-routes rule alone resolved **0** of the 106 images: the four Zotac
`AWARD_NO_ITEM` images were not missing a record.  Their `_ITEM.BIN` VT record
was there (`0x12D8`/`0x1261`) with `biosDefault=16`, `setupDefault=16` against
an option range of 0..1, and the old shape check rejected it before the
selector could win.  The record is now accepted by identity (label selector,
help selector, non-zero `cmosMask`); defaults are reported, not used as
identity, and `award_defaults_outside_options=1` labels the tolerance.  That
is what answered the four boards.  The both-routes rule is still proved by a
fixture where `_ITEM.BIN` exists but has no VT record and the embedded table
does (`award_both_routes.rom`, source 3), with
`award_both_routes_empty.rom` refusing `AWARD_NO_ITEM` when neither has one.

#### 12.2.3 A file is not a core

`VtxRomScan()` bounds firmware cores inside a file and the CLI grew
`scan <rom>` (one block per core):

* `AMIBIOSC` headers -> the flash size class containing the header, validated
  by the AMI part walk;
* Award `*MRB*` end markers -> the size class ending at the marker;
* Award `-lh5-` tables -> a second signature for the same Award region;
* the selected regions are the largest non-overlapping set, so a 2 MiB file
  with two 1 MiB images yields two cores, not one 2 MiB core.

The 106-image manifest contains **no multi-core file**: 106 files -> 106
cores.  Two findings matter anyway:

* **The 4 MiB MSI P45 Platinum is one 4 MiB AMI core**, not “3 MiB unknown +
  top 1 MiB AMI”.  The scanner returns `[0, 4 MiB)` from the `AMIBIOSC` header
  at `0x3CFFEA`; the part walk decodes 18 parts, including the 0x21
  Multilanguage part at `0x77D88` (38,484 B).  Slicing the top quarter is what
  produced `AMI_BAD_CHAIN` in round 6; the whole-file core is the correct
  reading.
* **Jetway BI-500 ships two files, not two cores in one file**: `BI5X0KA5.BIN`
  is one Award core (`0x44`/4) and `BI5X0KA5.ROM` is one AMI core
  (`0x43`/5).  The scanner reports one core each, and both answer.

The synthetic pair proves the multi-core path: `container_two_cores.rom`
(128 KiB Award + 64 KiB AMI) yields two regions at offsets 0 and 131072, both
answering; `ami_4mib_container.rom` yields one 4 MiB core.  No vendor bytes
are involved.

### 12.3 The remaining refusals, classified

All five are MSI and all five are `REFUSED_AMI_NO_ITEM_STRING`.  The evidence
is the same shape in each image, and it is a true negative under the round-6
definition:

| board | images | core (scan) | 0x21 part | decoded | VT substring in any decoded part |
|---|---|---|---|---|---|
| MSI P45 Platinum | 2 | AMI 4 MiB, `[0, 4 MiB)` | `0x77D88`, 16,603 B packed | 38,484 B, SHA-256 `c50eac1cef701beb…` | **none** |
| MSI G31M3-L V2 / G31M3-LS V2 | 3 | AMI 512 KiB | `0x448C8` / `0x4AD70`, 12,821 B packed | 27,481 B, SHA-256 `a8539ee9f34e710d…` | **none** |

For both shapes, the 0x21 part decodes cleanly (not an LH5 gap), contains
`C1E Support`, `System Thermal` and the same CPU-feature page, and contains
none of `virtualization`, `virtualisation`, `vanderpool`, `vt-x` or
`virtual technology` in any case.  Searching **every** decoded part of the
image, not only 0x21, also finds none.  The 4 MiB P45’s leading 3 MiB are
parts of the same image, not an unidentified core.

The two round-6-specific gaps are gone:

| round-6 refusal | images | round-7 reading | now |
|---|---|---|---|
| `AWARD_NO_ITEM` | 4 Zotac | record exists; defaults 16/16 rejected by the old shape check | **ANSWER** (gap) |
| `AWARD_NO_CHECKSUM` | 2 Gigabyte 945 | thunk loop exists; old matcher only accepted inline `out/in` | **ANSWER** (gap) |

There is no `REFUSED_AWARD_NO_CHECKSUM`, `REFUSED_AWARD_NO_ITEM` or
`REFUSED_AWARD_CHECKSUM_SHAPE` in the 106-image corpus.  Those names remain
exercised by the CI fixtures as negative controls.

### 12.4 The Abit-style consistency check

The check is: **same VT label selector + same status ⇒ same cmosMask**, within
a codebase.  Abit is the hardest case because one vendor carries three
different answers:

| codebase | images | label/help selectors | status | cmos | mask | loops |
|---|---|---|---|---|---|---|
| AW9D | 4 | `0x0A09` / `0x0A0A` | `0x0000` | `0x44` | `0x0080` (bit 7) | 0x10–0x2D + 0x44–0x7C |
| IP35 Pro, IP35P, IX38 GT3, IX48 GT3 | 22 | `0x0A09` / `0x0A0A` | `0x0000` | `0x44` | `0x0010` (bit 4) | 0x10–0x2D only |
| IB9 | 2 | `0x0A09` / `0x0A0A` | `0x0000` | `0x62` | `0x0080` (bit 7) | 0x10–0x2D + 0x62–0x7C |

Same label, same help, same status, three different masks — and the split is
stable per codebase across every version in the sample (AW9D 13/17, IP35 Pro
ID14/17/18, IP35P v10/v11/v16_beta, IX38 v10–v13, IX48 v10–v12).  No codebase
scatters.  **A table keyed on the vendor would scatter**, which is why the
work here is a shape and a derivation, not a vendor table.

The new second-loop result is visible in this table: AW9D's and IB9's item
bytes (`0x44`, `0x62`) are covered by the 0x44–0x7C / 0x62–0x7C loop, while
the IP35/IX family's `0x44` is not covered by any loop in that codebase.  The
same split recurs outside Abit: MSI 975X, Foxconn 45CM/P9657AA/G9657MA and
Zotac nForce carry the second loop; Jetway's Award builds and the IP35/IX
family do not.

### 12.5 Fixtures added for every new tolerance

Each rule has a positive fixture and a negative control; all run in CI
(`tools/bios/test_vtx_analyser.py`, no vendor bytes):

| tolerance | positive fixture | negative control |
|---|---|---|
| `jbe` exit, two logical windows, non-adjacent storage | `award_ext_checksum.rom`, `award_two_loop_select.rom` | `award_checksum_shape.rom` (loop start, no store) |
| CMOS read through a thunk + helper validation | `award_thunk_checksum.rom` | `award_thunk_bad_target.rom` (target is zeros) |
| no loop at all is distinct from a bad shape | `award_no_checksum.rom` (`NO_CHECKSUM`) | `award_thunk_bad_target.rom` (`CHECKSUM_SHAPE`) |
| both item routes | `award_both_routes.rom` (`_ITEM.BIN` decoy + embedded answer, source 3) | `award_both_routes_empty.rom` (`NO_ITEM`) |
| default fields outside the option range | `award_item_defaults16.rom` (answer, labelled) | `award_item_no_item.rom` / `award_both_routes_empty.rom` (absent record still refuses) |
| container scan: two cores in one file | `container_two_cores.rom` (2 regions, 2 verdicts) | `ami_4mib_container.rom` (one 4 MiB core) |

The suite is **504 checks, 0 failures** (`python tools/bios/test_vtx_analyser.py`,
fixture matrix; the real-ROM matrix is the separate local acceptance run).

### 12.6 Reproduction and the no-write proof

```
python tools/bios/corpus_vtx_analyse.py --manifest tmp/bios2/manifest_all.json \
    --out tmp/bios2/results_round7.json --markdown tmp/bios2/results_round7.md
```

The driver now calls `scan`, records one `cores` row per core with
`core_offset`/`core_size`/`core_route`, and hashes each image before and after;
**all 106 `rom_unchanged` flags are true**.  No ROM is committed.  The
round-6 baseline was re-run with the round-6 binary into
`results_round7_baseline.json` (91 answers, 15 refusals, same hashes), so the
delta above is measured with one driver and one manifest, not compared across
different tools.

What this does **not** prove: that every answer matches a live menu.  The
evidence is the image's own record and checksum loops; the five refusals are
evidenced absences under the definitions above.  The ceiling of the whole
exercise is written in `docs/VTX_ROM_ANALYSER.md` §11.

---

## 13. Round 8 — the whole archive: 1228 of 1287 answer, 59 refuse

**Status:** the analyser was run over **every in-scope image in the downloaded
archive** — **1287 images, 1288 firmware cores** (one ECS file carries two AMI
images), 10 vendors, both cores — with **no F-segment**.  **1228 images (1229
cores, 95.4%) answer** with a derived CMOS bank/index/bit/mask and a checksum
status; **59 images refuse for six named reasons**.  **13 of the 59 are
evidenced true negatives, 2 are defective ORIG images (their part chain points
into data), and 44 are named gaps** — 28 of them a single conservative AMI
width-check.  No crash, no timeout: **29.8 s** of analyser time for the
whole corpus, slowest image **70 ms**.  Every image's SHA-256 was unchanged
before/after every run and **re-hashed independently after it: 0 mismatches**.

Two structural fixes were made in this round (a title spelling the corpus
carries, and the MSR-0x3A writer's window/mask).  They move **64 images from
refusal to answer**, and **not one of the 1165 answers that already existed
changed any derived field**.  The per-image result table is
`docs/VTX_ROM_CORPUS_ROUND8.csv`; the canonical run is local
(`tmp/fc/results_p1.json`, not committed because the corpus is not).

### 13.1 The run, the corpus, and the no-write proof

* **Input.** `tmp/bios_all/image_list_in_scope.json`: 1287 entries, the rule
  `core in AMI/Award/multi-core and era != 32-bit-era` (`INVENTORY.md` §8).
  Each entry carries vendor, board label, chipset section, size, SHA-256, core
  and era; the manifest adds the absolute image path.
* **Analysis.** `tools/bios/corpus_vtx_analyse.py` over a generated manifest
  (`tmp/fc/manifest_all.json`), one `scan <rom>` per file, per-image timeout
  60 s, **no `--fseg`**.  `scan` is the container-aware entry point: one result
  row per firmware core inside a file.
* **One file, two cores.** `ecs/MCP73VT-PM/ORIG/mcp73vt-pm.rom` contains two
  AMI cores; both answer extended `0x45`/bit 7 (`0x0080`), so the image count is
  1287 and the core count 1288.
* **Runtime.** Serial sum of the analyser subprocesses **29,828 ms**; the
  slowest image **70 ms**; 0 timeouts; 0 non-zero exits other than the
  documented refusal exit 1.  Nothing was run unbounded.
* **No write.** Every file is hashed before and after its own analysis by the
  driver; all **1287 `rom_unchanged` flags are true**.  After the run, all 1287
  files were hashed again against the manifest: **0 mismatches in 4.9 s**.  No
  ROM, decoded module or F-segment dump is committed.

### 13.2 The answers

Counts are per firmware core (1288); image-level totals are in the vendor table.

| core | cores | answer | refuse | answer rate |
|---|---:|---:|---:|---:|
| AMIBIOS8 (AMI95) | 791 | **740** | 51 | 93.6% |
| Phoenix-Award 6.00PG | 497 | **489** | 8 | 98.4% |
| **total** | **1288** | **1229** | **59** | **95.4%** |

Image level: **1228 of 1287 (95.4%) answer**, 59 refuse (the two-core file is
one image with two answering cores).

| vendor | answer | refuse | total |
|---|---:|---:|---:|
| Abit | 58 | 0 | 58 |
| ASRock | 102 | 0 | 102 |
| Asus | 328 | 26 | 354 |
| Biostar | 110 | 12 | 122 |
| ECS | 122 | 6 | 128 |
| Foxconn | 65 | 0 | 65 |
| Gigabyte | 305 | 0 | 305 |
| Jetway | 46 | 0 | 46 |
| MSI | 63 | 13 | 76 |
| Zotac | 29 | 2 | 31 |
| **total** | **1228** | **59** | **1287** |

By era (cores): `core2-era` **1185 / 1240**; `unknown` **44 / 48**.  The
`unknown` tag is the CSV's coarse era label, not a gate; four of its 48 cores
refuse (MSI P6N SLI, MSI MS-7525), through the same gates as core2-era images.

**Checksum status, per answer:**

| core | answers | checksum covering the item byte | checksum located, not covering |
|---|---:|---:|---:|
| AMI | 740 | **740** (`0x3E/0x3F`, logical `0x37–0xF5` minus the image's exclusion table) | 0 |
| Award | 489 | **399** (a located loop whose window includes the byte) | **90** (the only located loop is `0x10–0x2D`; the item byte is outside it, so a flip is checksum-free) |

The Award windows that answer are `0x10–0x2D` (389 images), `0x40–0x78`
(41), `0x44–0x7C` (29), `0x40–0x79` (22), `0x10–0x2C` (6) and `0x62–0x7C` (2);
393 images carry two loops, 96 carry one.  The selection rule is the one from
§12.2.1: keep up to two distinct loops and name the one whose logical window
covers the item's CMOS byte; if none does, report the loop and
`coverage_covers_target=0` rather than inventing coverage.

### 13.3 The refusal taxonomy, ranked

| # | reason | images | boards | vendors | core | class |
|---|---|---:|---:|---:|---|---|
| 1 | `REFUSED_AMI_NO_CROSS_CHECK` | **28** | 10 | 3 | AMI | **our gap** — the width gate has conflicting witnesses |
| 2 | `REFUSED_AMI_NO_ITEM_STRING` | **11** | 5 | 1 | AMI | **true negative** — no VT title in a clean 0x21 decode |
| 3 | `REFUSED_AMI_NO_CHECKSUM` | **10** | 5 | 1 | AMI | **our gap** — bound and table outside the SLAB |
| 4 | `REFUSED_AWARD_AMBIGUOUS_ITEM` | **6** | 3 | 2 | Award | **our gap** — two titles, one record |
| 5 | `REFUSED_AMI_BAD_CHAIN` | **2** | 2 | 1 | AMI | **image defect** — the part link points into data; not a VT-x absence |
| 6 | `REFUSED_AWARD_NO_ITEM` | **2** | 1 | 1 | Award | **true negative** — title in the pool, no record |

The split is **13 evidenced true negatives** (rows 2, 6), **2 defective images**
(row 5) and **44 named gaps** (rows 1, 3, 4).  No refusal is a guess: every gap either derives the bit and
stops at a confidence gate, or stops before claiming one.  The earlier round's
refusal names `AMI_NO_DECODER`, `AMI_NO_WRITER`, `AMI_WRITER_SHAPE`,
`AMI_NO_BANK_ROUTE`, `AMI_CHECKSUM_NOT_COVER`, `AMI_LH5_FAILED`,
`AMI_NO_SLAB`, `AMI_NO_POST_CSEG`, `AMI_NO_ABC`, `AWARD_NO_CHECKSUM`,
`AWARD_CHECKSUM_SHAPE`, `AWARD_NEEDS_FSEG`, `AWARD_NOT_AWARD` and
`UNKNOWN_CORE` **do not occur once** in the 1287 images.  Two reasons were
*retired by this round's fixes*: `AMI_NO_WRITER` and `AMI_WRITER_SHAPE`.

Per vendor: Asus **26** (24 width-check + 2 broken chain), Biostar **12**
(10 checksum + 2 width-check), MSI **13** (11 title + 2 ambiguous), ECS **6**
(4 ambiguous + 2 no record), Zotac **2** (width-check).

#### 13.3.1 `AMI_NO_CROSS_CHECK` — 28 images, 10 boards, 3 vendors — **our gap**

Every one of these images already derives a complete answer before the gate:

| board | images | writer token | derived (not handed back) |
|---|---:|---|---|
| Asus P5W DH Deluxe | 8 | `0x15BC` | extended `0x37` / bit 4 / `0x0010` |
| Asus P5W_DH | 4 | `0x16BD` | extended `0x57` / bit 5 / `0x0020` |
| Asus P5W | 2 | `0x15BC` | extended `0x37` / bit 4 / `0x0010` |
| Asus P5B-VM (V-5G965) | 2 | `0x157D` | extended `0x2F` / bit 5 / `0x0020` |
| Asus P5KC | 2 | `0x1676` | extended `0x4E` / bit 6 / `0x0040` |
| Asus P5N32-SLI SE Deluxe | 2 | `0x1663` | extended `0x4C` / bit 3 / `0x0008` |
| Asus P5N7A-VM | 2 | `0x15A7` | extended `0x34` / bit 7 / `0x0080` |
| Asus P5Q | 2 | `0x157E` | extended `0x2F` / bit 6 / `0x0040` |
| Biostar GF7050V-M7 SE 6.x | 2 | `0x1539` | extended `0x27` / bit 1 / `0x0002` |
| Zotac GeForce 9300-ITX-WiFi | 2 | `0x1541` | extended `0x28` / bit 1 / `0x0002` |

**The gate is failing on too many witnesses, not on none.**  All 28 carry
`ami.cross_check.ambiguous`: the same setup-reader entry is called with tokens
of *different width classes*, and both calls are consumed by a byte-wise
equality compare.  P5KC is the clearest:

```
writer  0x1676 (width 1)   @ decoded 0x5CC5, reader F000:A058
width-8 0x8300 (first match) vs width-3 0x3481 @ decoded 0x3CB80   (conflict)
width-8 0x8368             @ decoded 0x1950C                        (agrees with 0x8300)
```

P5W: writer token `0x15BC`; the gate sees width-8 token `0x8300` at decoded
`0x133FF` and width-2 token `0x253A` through the same reader.  The rule from
§12.2.3 treats different width classes as a genuine disagreement, and it is
right to refuse rather than pick one — the width rule is exactly what the
cross-check exists to corroborate.  Distinguishing a *setup* consumer from a
clamp helper here needs a semantic test the analyser does not have; loosening
the gate to make these 28 answer would be the one thing this exercise must not
do.  They stay refused, with their derived bits recorded as
**[derived, unconfirmed]**.

#### 13.3.2 `AMI_NO_ITEM_STRING` — 11 images, 5 boards, 1 vendor — **true negative**

| board | images | 0x21 part (ROM) | decoded | `virtual` / `vanderpool` / `vt-x` / `vt technology` | CPU-feature page present |
|---|---:|---|---:|---|---|
| MSI G31M3-L V2 / G31M3-LS V2 | 3 | `0x448DC` | 27,481 B | 0 / 0 / 0 / 0 | `C1E Support`, `System Thermal`, `Intel EIST` |
| MSI P45 Platinum | 2 | `0x7BD9C` | 38,484 B | 0 / 0 / 0 / 0 | same page |
| MSI P45 diamond | 2 | `0x7AB9C` | 35,197 B | 0 / 0 / 0 / 0 | same page |
| MSI P45 Neo2 | 2 | `0x69CDC` | 37,945 B | 0 / 0 / 0 / 0 | same page |
| MSI P6N SLI | 2 | `0x24D54` | 24,482 B | 0 / 0 / 0 / 0 | `System Thermal`, `Intel EIST` |

The 0x21 part **decodes cleanly** (LH5 OK, no rejected part), contains the same
CPU-feature page the VT item lives on in a working MSI image, and contains none
of the title spellings the grammar knows — no `virtual`, `vanderpool`, `VT-x`,
`vt technology`, `Intel VT` or `Intel VT-d` substring in any case.  A working
MSI `G41M-P28` image decodes the same part to 36,696 B and carries
`Virtualization` at +6822 (the §11.7 control); these five do not.  Under the
definition used throughout — *the image's own string table has no such item* —
this is a **true negative**.  Caveat: the search is a fixed English grammar, so
a title in words none of the patterns cover would look the same; that residual
is stated, not papered over.

#### 13.3.3 `AMI_NO_CHECKSUM` — 10 images, 5 boards, 1 vendor — **our gap**

| board | images | derived (not handed back) |
|---|---:|---|
| Biostar G41-M7 V6.x | 2 | extended `0x34` / bit 3 / `0x0008` |
| Biostar G41-M7 V7.x | 2 | extended `0x36` / bit 0 / `0x0001` |
| Biostar G41D3C Ver. 7.x | 2 | extended `0x34` / bit 5 / `0x0020` |
| Biostar T41 HD Ver. 6.x | 2 | extended `0x35` / bit 1 / `0x0002` |
| Biostar T41-A7 Ver. 6.x | 2 | extended `0x34` / bit 7 / `0x0080` |

The two sums exist; the locator misses this codebase's spelling of them.  On
`G41-M7 V6.x` (decoded SLAB 385,419 B):

```
60 B9 1E 00 BE 10 00         first sum anchor              decoded 0xDA45
66 60 B9 1E 00 BE 10 00      second anchor (decoy)         decoded 0xDD66
2E 8B 0E EC 07               mov cx,cs:[0x07EC]            decoded 0xDA63
                             (inside the routine, after the first sum)
83 E9 36 BE 37 00            sub cx,0x36 / mov si,0x37     decoded 0xDA68
```

The matcher tests the `66 60` anchor first (0xDD66) and looks for `mov
cx,cs:[...]` in the 0x20 bytes *before* it; the only one there is
`2E 8B 0E 01 06`, whose value is `0x5387` (>0xFF), so it gives up — while the
valid routine at 0xDA45 carries the bound load *inside* the routine.  Separately,
the exclusion-table prefix
`2E 00 2F 00 33 00 34 00 35 00 36 00 3E 00 3F 00` is **absent from the SLAB**;
the only `2E 00 2F 00` in the image is at ROM `0xF3F1C`, in the F-segment tail
outside the part chain.  Both are structural differences from the ASUS-shaped
routine, not vendor noise: the same two facts repeat on all five boards.

Fixing this needs two new rules (accept a bound load anywhere inside the
routine; find the table outside the SLAB), and the second is a new scan rather
than a tolerance.  Per the round's brief this is *not* chased; the 10 images
stay refused with their derived bits labelled unconfirmed.

#### 13.3.4 `AWARD_AMBIGUOUS_ITEM` — 6 images, 3 boards, 2 vendors — **our gap**

The pool carries two VT titles; the record table uses exactly one of them:

| board | `_EN_CODE.BIN` (ROM/decoded) | `_ITEM.BIN` (ROM/decoded) | title A → records | title B → record |
|---|---|---|---|---|
| ECS P965T-A(V1.x) | `0x344B4` / 20,704 | `0x36877` / 7,504 | g10 i9 `Virtualization Technology`, +0x3E9F → **0** | g15 i14 `Vanderpool Technology`, +0x3A54 → **1** at `+0x142F`, `0x44`/`0x0010` |
| ECS PX1(V1.0B) | `0x342B1` / 21,008 | `0x366E9` / 7,648 | g10 i9, +0x3FCF → **0** | g15 i13 `Vanderpool Technology`, +0x3B71 → **1** at `+0x14BF`, `0x44`/`0x0010` |
| MSI MS-7525 (BOSTON) | `0x385D0` / 28,896 | `0x47E60` / 9,184 | g10 i9, +0x51EF → **0** | g16 i135 `Virtualization Technology`, +0x41C5 → **1** at `+0x18A8`, `0x44`/`0x0010` |

The one record in each case has a non-zero mask, status `0x0000`, option range
0..1, and a help selector that resolves to the VT help sentence (`0x0A0A` =
group 10 index 10 on the two ECS boards; `0x1022` = group 16 index 34 on
MS-7525), so the record itself corroborates the identity.  The current rule
refuses as soon as two titles satisfy the grammar; the record table is the
discriminator it does not consult.  All three would answer standard `0x44` /
bit 4 / `0x0010`.

**Not fixed this round:** trying each title selector and accepting the unique
record changes the identity rule for *all* 489 Award answers (the help selector
is currently the second identity field), so it needs more than a tolerance.  It
is a named gap, not vendor behaviour, and the evidence above is enough to
implement it deliberately.

#### 13.3.5 `AMI_BAD_CHAIN` — 2 images, 2 boards, 1 vendor — **image defect, not a VT-x negative**

Both are `ORIG` copies; their `771` counterparts answer.

```
P5B-MX/WiFi-AP ORIG  512 KiB  part 0 @0x4FFF4  pre=0014:8000 → next @0x14
   ... chain reaches @0x58EC4:  10 00 B5 EB FF FF 21 20 53 55 04 00 2D 45 DA EF ...
   RomPartSize = 0xEFDA452D, far beyond the 0x80000 image: the link points
   into data, not a part header.

P5B-VM ORIG          1 MiB   same shape at @0xCFABC:
   RomPartSize = 0x8296264D.
```

The chain's own links are the evidence; no analyser assumption is involved in
the failure.  The 771 copies are *different builds* (382,870 and 304,693 bytes
differ) whose chains are intact; they answer (`P5B-MX/WiFi-AP` `0x47`/bit 2
`0x0004`, `P5B-VM` `0x2F`/bit 4 `0x0010`).  These are the only two pair
disagreements in §13.5, and they are an image defect, not a derivation
difference.  They are **not** counted as VT-x true negatives: the 771 copy of
the same BIOS answers, so the board's firmware does carry the item; the defect
is in the ORIG file's own chain.

#### 13.3.6 `AWARD_NO_ITEM` — 2 images, 1 board, 1 vendor — **true negative**

ECS NF650iSLIT-A(V1.0): the pool carries `Virtualization Technology` (group 10
index 9, decoded `_EN_CODE.BIN` +0x4ECF); `_ITEM.BIN` is 7,952 B decoded and
contains **0** records carrying that label with a non-zero mask; the 0x5000
System BIOS (131,072 B, banner and page table present) contains **0** as well;
the both-routes scan is negative, and the independent locator
(`tools/bios/award_item.py`) also returns 0 candidates.  The string survives in
the shared pool; no setup item uses it.  **True negative.**

### 13.4 The two fixes, their fixtures, and their effect

Both are rules, not vendor cases; both have a positive fixture and a negative
control; neither weakens a gate.

#### 13.4.1 The title grammar accepts `Intel VT`

`VtxTitleIsVtx` now accepts the whole title `Intel VT` (optional `Intel(R) `
or `Intel ` prefix), because that is the string ECS/ACER's AMI builds carry:
`ACER G41T-AM` 0x21 part at ROM `0x87704` (packed 11,937 B, decoded 26,129 B)
has `Intel VT` at decoded `+0xB72`, bytes `49 6E 74 65 6C 20 56 54`.  The
matching is **whole-string**, so the adjacent `Intel VT-d` item (directed I/O,
a different MSR) is not accepted.

* Effect: **48 images answer** (46 ECS/ACER, 2 MSI MG43M; 20 boards, 2
  vendors) that refused `AMI_NO_ITEM_STRING` before.  The group drops 59 → 11,
  and all 11 remaining are the MSI true negatives above.
* Fixtures: `ami_title_intel_vt.rom` (answers) and
  `ami_title_intel_vt_d.rom` (still `AMI_NO_ITEM_STRING`); the existing
  `ami_help_only.rom` and `ami_other_language.rom` remain negative controls.

#### 13.4.2 The writer window ends at an instruction, and the AND mask is a bit rule

Two independent shape assumptions in `AmiFindWriters` were constants:

1. **Window end.**  The routine was bounded by the first raw `0xCB`/`0xC3`/
   `0xCF` byte.  In the decoding, those bytes can be operands.  `P5KPL-AM-GB-0505`
   is the measured case:
   `66 B9 3A…` at decoded `0x6DEE`, then `26 F6 06 CB 6D 01` (a `test byte
   [0x6DCB],1`) puts `0xCB` at `0x6E0B`; the raw window ended at `0x6E0C`, 16
   bytes before the routine's own `0F 30` at `0x6E1C`.  The window now walks
   instruction boundaries with the existing length decoder; if it meets an
   opcode it cannot measure, the old byte scan bounds it from there.
2. **AND mask.**  The code required the exact `24 F9` (`and al,0xF9`).  The
   operation is "clear the VMX-enable bit (bit 2) and keep the lock bit (bit
   0)"; `0xF9` and `0xFB` both do it, `0xFD` does not.  `P5W-0501` carries
   `24 FB` at decoded `0x5AD2` and its `wrmsr` at `0x5AE7`; the old test
   rejected it.  The rule is now the two bit positions, not the byte.

* Effect: **32 images move**.  16 answer (`P5E-VM DO` 2, `P5KPL-AM IN/GB` 4,
  `P5KPL-AM IN/GB/SI` 2, `P5KPL-SE` 2, `P31 NEO V2` 2, `P35NEO2-FR` 2,
  `P5QL-E` 2); 16 reach the width gate and refuse there (`P5W` 2, `P5W DH
  Deluxe` 8, `P5W_DH` 4, `P5N32-SLI SE Deluxe` 2).  `AMI_NO_WRITER` and
  `AMI_WRITER_SHAPE` are retired from the corpus.
* Fixtures: `ami_and_fb.rom` and `ami_window_immediate.rom` (answer);
  `ami_and_fd.rom` still refuses `AMI_WRITER_SHAPE` (mask keeps bit 2), and
  `ami_window_real_ret.rom` still refuses `AMI_NO_WRITER` (a real `retf`
  genuinely ends the routine before the `wrmsr`).

**Regression.**  Of the 1165 cores that answered before this round, **all 1165
still answer with byte-identical** bank/index/bit/mask/token/checksum fields.
The fixture matrix is **585 checks, 0 failures**; the LH5 differential is **75
parts byte-identical, 1 rejected by both decoders**.

### 13.5 The four cross-checks

**(a) ORIG/771 pairs.**  Pairing is strict: same archive, same member basename
(other than the `ORIG`/`771` directory), one image each.  **594 pairs in 521
archives** (532 archives carry both an ORIG and a 771 member; 545 in-scope
archives are multi-image).  **592 of 594 agree on every one of 15 compared
fields** (verdict, reason, core, bank, index, bit, mask, token, checksum kind,
coverage start/end/covers, Award status, item source).  The **2 exceptions are
the broken-chain ORIG files of §13.3.5**: the ORIG's own part link points into
data and the 771 build's chain is intact.  A derivation difference would show
up as a pair that agrees on structure but not on a bit; none does.

**(b) Duplicate SHA-256.**  1287 images contain **1245 unique contents**; 81
images fall in 39 duplicate groups (42 extra copies; the 1288-core count adds
one group and one record from the two-core file).  **All duplicates give
identical verdicts and identical derived fields** — 0 differences.  This is a
driver/join check as much as an analyser one: same bytes must not depend on the
archive they came from.

**(c) Per-codebase Award consistency.**  The check is: *same codebase
fingerprint ⇒ same mask*.  Fingerprint = item source, label selector, help
selector, status, option min/max, record offset in the module, label offset in
the string module, and version.  **132 fingerprints, 0 scatter** in index or
mask; the weaker board + selector + status grouping gives **198 groups, 0
scatter**.  Abit, the hardest vendor, splits exactly as §12.4 predicted:

| codebase | images | label / help | record | answer | loops |
|---|---:|---|---|---|---|
| AW9D | 4 | `0x0A09` / `0x0A0A` | `0x1238` | `0x44` / `0x0080` | `0x44–0x7C` |
| IP35 Pro, IP35/IP35-E, IP35P, IP35PRO XE, IP35V, IX38 GT3, IX38 QuadGT, IX48 GT3 | 44 | `0x0A09` / `0x0A0A` | `0x10F1–0x1598` | `0x44` / `0x0010` | `0x10–0x2D` |
| IB9 | 2 | `0x0A09` / `0x0A0A` | `0x148F` | `0x62` / `0x0080` | `0x62–0x7C` |
| Fatal1ty FP-IN9 SLI, I-N73H | 6 | `0x0A08` / `0x0A09` | `0x1541–0x16E1` | `0x44` / `0x0010` | `0x10–0x2D` |
| IN9 32X-MAX | 2 | `0x0A08` / `0x0A09` | `0x1451` | `0x50` / `0x0010` | `0x10–0x2D` |

Same label, same help, same status `0x0000` and three different masks — and the
split is stable inside each record-offset codebase across every version.  A
vendor table would scatter; the record does not.

**(d) Boundary sanity.**  **0 implausible derived values** in 1229 answers:
every bit is 0–7; every mask is non-zero and contiguous; every mask equals
`((1 << popcount(mask)) - 1) << bit` and the bit is its lowest set bit; no
standard or extended index exceeds `0x7F`.  The one class the brief asks to
list — *extended index inside the classic range* — occurs **411 times on 206
boards** (extended indices `0x1A–0x3F`; the full extended range is
`0x1A–0x6B`, standard `0x1B–0x62`).  It is **not** an error: the extended bank
is selected by ports `0x72/0x73` and the index is `logical_byte - 0x80`
(`docs/CMOS_TOGGLE_DESIGN.md` §2.4, proved by the reader at `F000:A53D`), so
extended index `0x1A` is a legitimate byte of the second bank, not a collision
with standard `0x1A`.  The values are listed here for audit rather than
suppressed; the analyser already requires the `cmp al,0x80`/`out 0x72`/`out
0x73` route in RUN_CSEG before it will hand back an extended answer.

### 13.6 The definitive statement

> **Coverage.**  Of the **1287** in-scope legacy BIOS images in the archive
> (**1288** firmware cores) from **10** vendors, the VT-x ROM analyser answers
> **1228 images / 1229 cores (95.4%)** with a derived CMOS bank/index/bit/mask
> and an explicit checksum status: all **740** AMI answers are covered by the
> image's own `0x3E/0x3F` sum; **399** of the **489** Award answers are covered
> by a located checksum loop and **90** lie outside the loop the image carries
> (a flip is checksum-free).  **59 images refuse** for six named reasons:
> **28** AMI width-cross-check ambiguity, **11** AMI absent item title, **10**
> AMI checksum locator, **6** Award multi-selector ambiguity, **2** AMI broken
> part chain, **2** Award absent item record.  **13 refusals are evidenced true
> negatives** (no item title / no item record); **2 are defective ORIG images**
> whose part chain points into data (their 771 copies answer); **44 are named
> gaps, not guesses**, and 28 of those are one conservative AMI gate that is
> deliberately not weakened.  No crash, no timeout; **29.8 s** for the whole
> corpus, slowest image **70 ms**; every image's SHA-256 was unchanged and
> re-verified after the run.  ORIG/771 pairs agree on every derived field in
> **592 of 594** pairs (the two exceptions are defective ORIG images); duplicate
> contents agree in all **39** groups; Award codebases do not scatter (**132**
> fingerprints, **0** scatter).  What is **not** proved: that the derived bit
> matches a live setup menu on these 1228 images — the evidence is the image's
> own token, record and checksum loops; the on-hardware mechanism (a live CMOS
> dump, a menu trace, `rdmsr(0x3A)`) is unproven for all of them.

A shorter README form:

> **The VT-x analyser on the downloaded archive:** 1287 in-scope legacy BIOS
> images, 1288 cores, 10 vendors.  **1228 images (95.4%) answer** with a
> derived CMOS byte/bit and a checksum status (AMI 740/740 covered by
> `0x3E/0x3F`; Award 399 covered, 90 checksum-free).  **59 refuse for six
> named reasons: 13 evidenced true negatives, 2 defective ORIG images and 44
> named gaps**, 28 of them a single conservative AMI width gate.  No crashes or
> timeouts; 29.8 s and a 70 ms slowest image; every SHA-256 unchanged and
> re-verified.  ORIG/771 pairs agree in 592/594 (the two exceptions are
> broken-chain ORIG images), duplicate contents agree in all 39 groups, and
> Award codebases do not scatter.

### 13.7 Reproduction

```
# manifest: 1287 entries, absolute image paths, every field of
# tmp/bios_all/image_list_in_scope.json
python tmp/fc/make_manifest.py

# the run (cwd = the repo worktree; no --fseg, 60 s per image)
python tools/bios/corpus_vtx_analyse.py \
    --manifest tmp/fc/manifest_all.json \
    --out tmp/fc/results_p1.json --markdown tmp/fc/results_p1.md \
    --timeout 60

# per-image rows (the committed CSV is docs/VTX_ROM_CORPUS_ROUND8.csv)
python tmp/fc/summary.py
```

The driver hashes each image before and after its analysis and fails if it
changes; all 1287 `rom_unchanged` flags are true.  The independent post-run
re-hash is `python tmp/fc/rehash.py` — 1287 files, 0 mismatches, 4.9 s.  The
fixture matrix is `python tools/bios/test_vtx_analyser.py` — **585 checks, 0
failures**.  The corpus itself is the `tmp/bios_all/` junction to `E:`; it was
not moved, copied or written, and no ROM is committed.

### 13.8 What remains unproven

* **The on-hardware mechanism.**  For these 1228 answers the derived bit is
  read from the image's token → MSR-0x3A writer (AMI) or ItemAward record
  (Award) and its checksum status from the image's own loop.  That is not a
  live menu trace, a CMOS dump, or an `rdmsr(0x3A)` on each board.  The write
  design (`docs/CMOS_TOGGLE_DESIGN.md`) is deliberately gated on exactly that
  live confirmation, and no board in this corpus has it; the derivation is
  **[proved from the image]**, the hardware mechanism is **[unproven]** here.
* **The 44 gap images.**  They are named and evidenced above; none is a
  guessed answer.  Closing them needs a new gate witness (28), a table scan
  outside the SLAB (10), or a selector enumeration in the Award identity rule
  (6) — not a tolerance, and not a reason to weaken a gate to hit 100%.
* **The 11 MSI true negatives.**  The search is a fixed English title grammar;
  a title in words none of its spellings covers would be indistinguishable from
  absence.  The same part decodes cleanly, so this is not a decoder gap.
* **The two broken ORIG images.**  Their intended content is not claimed; the
  771 copies of the same BIOS answer.
* **Out of scope by the mechanism, not by difficulty:** 2 UEFI-flagged images
  and 155 32-bit-era images (the `INVENTORY.md` scope rule), as stated in
  `docs/VTX_ROM_ANALYSER.md` §11.

---

## 14. Round 9 — the setup-item bit map, hidden vs absent, and labelled transfer

**Status:** the analyser now enumerates **every setup item the image itself
declares** and turns that map into a **fifth check**: the derived VT-x bit must
not be claimed by any other item.  The map builds for **1278 of 1288 cores**;
it is **free on all 1229 answering cores and all 49 refused-but-derived cores,
collides on none, and is unknown on 10**.  The 28 `NO_CROSS_CHECK` images all
derive a **free** bit, and this round says plainly why that still does not
justify answering them (§14.3).  The 11 MSI `NO_ITEM_STRING` images are
reclassified from *true negatives* to **hidden** items (§14.4).  Revision
transfer is implemented as **labelled speculation only** (`inferred_from_revision`,
source SHA-256, own result field, never an answer) and fires on exactly one board
pair; the P45 Neo2 experiment the research proposed could not be run because
`.351` is not obtainable here, so it is run on the P45 Platinum pair instead,
where it **confirms** the hypothesis (§14.5).  Nothing in round 8's 1229 answers
changed: the same 1229 answers, the same 59 refusals, the same reasons.

### 14.1 The map: every item the image declares, reduced to CMOS bits

The map answers one question per core: *which setup items does this image itself
declare, and which CMOS bits does each claim?*  It is built from the image, not
from a table:

| core | what is enumerated | how it is recognised | claims per image |
|---|---|---|---|
| AMI | every setup question the code reads | each `mov ax,<imm16>` immediately followed by `lcall <segment>:<offset>` whose target is **the writer's own setup-reader entry** (the callee the MSR-0x3A writer itself calls and whose return value it uses), anywhere in the decoded SLAB | **76–168**, median **107** |
| Award | every 25-byte ItemAward record in the module that carries the table | the whole decoded `_ITEM.BIN` at the anchor record's phase; or the page ranges the image's own F-segment page table names (Gigabyte layout, 12 ranges in one measured case); or the contiguous record run around the anchor when the caller supplies an F-segment | 52–256 stored, up to **1035 examined** |

The token→CMOS conversion is **the image's own arithmetic**, not a constant:
`byte = (T & 0x0FFF) >> 3`, `bit = T & 7`, `width = T >> 12` (0 means 16), and
the same routine the four existing checks locate (`and bx,0x0FFF`, `shr bx,3`,
`shr dx,0x0C`, `div bx,8`) is what decodes it.  An Award record contributes its
`cmosIndex` (+8) and `cmosMask` (+9) directly.

Two properties of the map matter:

* **It is bank-absolute.**  A claim is an interval over the packed 2048-bit
  space of the 256 logical CMOS bytes, so standard index `0x5A` and extended
  index `0x5A` are different bytes (bit 720 versus 1480) and never collide.  The
  first implementation used the bank-relative index and reported 47 false
  collisions, all of them this mistake (P5K-VM, RAMPAGE FORMULA, P5B-DE, MSI
  MG43M and others); the measured corpus is what caught it.
* **It is bounded in two different ways, and they mean different things.**
  `MapTruncated` says the *enumeration* may have missed items (a table that did
  not decode, more page ranges than the bound, an anchor that is not a record);
  it forbids a FREE verdict.  The claim *array* is a separate bound (256
  entries): a table with 1035 records stores 256 and **examines all 1035**, so
  the collision test is complete even when the printed map is not.  Round 9
  reports `map_claims` (stored) and `map_claims_seen` (examined) apart for that
  reason.

**Measured coverage.**  Claimed bits are 9.1 %–23.5 % of the 2048-bit space
across the 787 AMI images with a token inventory, **median 12.5 %**.  That number
is the reason §14.3 does not overstate what "free" means.

### 14.2 The fifth check: free, collides, unknown

The collision test asks whether any item **other than the derived one** claims
the derived bit.  It is applied *after* the four existing gates (decoder, bank
route, cross-check, checksum) have passed, so it can only ever veto an answer; an
image that already refused keeps its own refusal and the map verdict is recorded
alongside it.  A collision refuses with a new named reason,
`REFUSED_AMI_MAP_COLLIDES`, naming both claimants (token or record offset, byte,
bit).

| core | free | collides | unknown |
|---|---:|---:|---:|
| AMI answers (740) | **740** | 0 | 0 |
| Award answers (489) | **489** | 0 | 0 |
| AMI refusals (51) | **49** | 0 | 2 (`BAD_CHAIN`: no decoded SLAB, so no map) |
| Award refusals (8) | 0 | 0 | 8 (the item table was not found, so there is nothing to enumerate) |
| **total (1288 cores)** | **1278** | **0** | **10** |

**Zero collisions on the 1288-core corpus is the calibration, not a null
result.**  On the 1229 images that already passed every gate, the new test
agrees with the derivation 100 % of the time — it does not re-refuse a single
known answer.  And it is not vacuous: the negative controls in CI (a synthetic
second token and a synthetic second Award record that claim the VT bit) both
refuse, and the fixtures show a wide field one byte over does not.

### 14.3 The 28 `NO_CROSS_CHECK` images: 28/28 free, and still refused

Every one of the 28 derives a complete bit and every one of them maps **free**:

| board | images | derived (unconfirmed) | claims in the map | call sites examined |
|---|---:|---|---:|---:|
| ASUS P5W DH Deluxe | 8 | ext `0x37`/4 | 168 | 304–305 |
| ASUS P5W_DH | 4 | ext `0x57`/5 | 117–118 | 207–208 |
| ASUS P5W | 2 | ext `0x37`/4 | 168 | 304 |
| ASUS P5B-VM (V-5G965) | 2 | ext `0x2F`/5 | 122 | 187 |
| ASUS P5KC (0903) | 2 | ext `0x4E`/6 | 119 | 209 |
| ASUS P5N32-SLI SE Deluxe | 2 | ext `0x4C`/3 | 104 | 154 |
| ASUS P5N7A-VM | 2 | ext `0x34`/7 | 117 | 200 |
| ASUS P5Q | 2 | ext `0x2F`/6 | 114 | 209 |
| Biostar GF7050V-M7 SE 6.x | 2 | ext `0x27`/1 | 92 | 136 |
| Zotac 9300-ITX-WiFi (K-E) | 2 | ext `0x28`/1 | 107 | 163 |

The proposal was to answer them on **"free + both writers' tokens agree"**.  It
is not defensible, and the measurements are the reason — this is the important
part of the round, so the argument is stated in full:

1. **"Both writers' tokens agree" adds nothing.**  Two MSR-0x3A writers whose
   tokens or reader entries disagree already refuse with
   `REFUSED_AMI_AMBIGUOUS_WRITER` before the cross-check runs.  It is a
   precondition of reaching the gate, not new evidence.  And **16 of the 28 have
   exactly one writer**, so for them the condition cannot even be stated; the
   proposed criterion reduces, image by image, to `free`.
2. **`free` is weak on the bit, and the gate is not about the bit.**  With a
   median of 12.5 % of the bit space claimed, a **wrong** bit would be free
   about **87.5 %** of the time.  The fifth check answers a different question
   from "is this the VT item's bit" — it answers "is this bit double-booked".
3. **The check is blind to exactly the error class it would be trusted for.**
   Re-decoding every image's token inventory under deliberately wrong arithmetic
   (the same 787 AMI token sets from `bitmap`, the derived target held at its
   correct interval — the most favourable form of the test for the check):

   | decode of the claim set | images whose derived bit collides | reading |
   |---|---|---|
   | the image's own arithmetic | **0 / 787** | the check agrees with the derivation everywhere |
   | width taken from the token's low nibble | **787 / 787** | a wrong **width** rule is caught, hard |
   | bit offset shifted by one | **0 / 787** | a wrong **bit** rule is invisible to it |
   | byte index shifted by one | 6 / 787 | mostly invisible |
   | byte and bit fields swapped | 0 / 787 | invisible |

   So the map corroborates the **width** rule at corpus scale — which is the
   rule the cross-check corroborates per image — and corroborates **nothing**
   about the bit.  (A *systematic* bit-rule error is even less detectable: it
   moves the target and every claim together, which is why holding the target
   fixed here is the generous case.)  The width gate's refusal is about which of
   two width classes the image corroborates; swapping one width witness for a
   global non-overlap property that already holds on 100 % of the images
   (passing and failing alike) replaces a per-image check with a property, and
   leaves the bit exactly as unconfirmed as before.
4. **It would answer the boards the research warns about.**  P5KC 0903 derives
   `0x4E`/6 and is free; its answering siblings derive `0x4E`/4 and `0x4E`/5.
   Free-ness is shared by all three, so it separates nothing, while the width
   gate is the only check that marks 0903 as different from its siblings.

**Verdict: the 28 stay refused.**  Their derived bits remain
**[derived, unconfirmed]**, and the record now carries
`map_verdict=free` / `presence=unknown` as *additional* evidence — the bit is
not double-booked, and the refusal is about the width witness.  The width rule
was not loosened, no new acceptance path was added, and the answer count is
unchanged from round 8.

The same measurement applies to the **10 `NO_CHECKSUM`** images (Biostar G41
family): all 10 are **free** too.  They stay refused for their own named reason
(the checksum could not be located), and their maps corroborate the width rule
without answering the bit.

### 14.4 Hidden versus absent: the MSI group reclassified

Round 8 called the 11 MSI `NO_ITEM_STRING` images **true negatives**.  The map
changes that, and the research's own evidence pointed at it: MSI told the P45
Neo2 owner that VT "should be automatically enabled in BIOS Setup, even though
the actual option is not visible to you".  An item that the firmware reads but
does not show is **hidden**, not absent.

The test is made inside the current ROM: does the MSR-0x3A writer read a setup
token whose bit is unclaimed by every other item the image declares?  For all 11
the answer is yes:

| board | images | derived | presence | map |
|---|---:|---|---|---|
| MSI G31M3-L V2 / G31M3-LS V2 | 3 | ext `0x3C`/1 | **hidden** | free (76+ items) |
| MSI P45 Platinum (v1.6, `A7512IMS.160`) | 2 | ext `0x5E`/6 | **hidden** | free (128 items) |
| MSI P45 Diamond (v1.5) | 2 | ext `0x65`/7 | **hidden** | free |
| MSI P45 Neo2 (v3.4, `A7512IMS.340`) | 2 | ext `0x5D`/6 | **hidden** | free (126 items) |
| MSI P6N SLI (v2.7) | 2 | ext `0x45`/4 | **hidden** | free |

The complement is also classified now: `Presence` is **visible** when the
image's own string table carries the title (1229 cores), **absent** when the
code never reads a token for the gate or the Award pool has a title no record
uses (2 cores, the ECS NF650iSLIT-A pair), and **unknown** when the map is
unknown or the title search never ran (46 cores).

**What this does and does not change.**  The *verdict* stays
`REFUSED_AMI_NO_ITEM_STRING`: there is still no title string, so there is still
no menu entry to point a user at.  The claim is: the item is present, its bit is
derived from this image, and the menu does not list it — the answer the MSI
statement supports.

### 14.5 Revision transfer: three conditions, one pair, and the P45 experiment

The corpus outright forbids naive transfer (P5KC 0903 → `0x4E`/6 while 1001 →
bit 4 and 1105+ → bit 5; P5B-VM A0109-00 → `0x2F`/5 while 1004 → bit 4).  So a
transfer is allowed only when **all three** conditions hold:

1. the **newer** image's bit is derived **and** passes the full gate — it
   answered, its own map is free and complete, and it has a target;
2. that exact bit is **unclaimed** in the older image's map — `map_verdict=free`
   with a complete map, so no other item already uses it;
3. the older image has **no VT item** — `presence` is `hidden` or `absent`,
   never `visible`.

Condition 3 is what keeps the width-gate group out: all 28 carry the title, so
they can never be transfer targets, and their own derived bits stay
unconfirmed whatever any sibling revision says.  Condition 2 is what keeps a
transfer from landing on another item's bit.

**The record is labelled three ways so it cannot be mistaken for a derivation:**

* it is written by `VtxResultMarkInferred()`, which **refuses to touch anything
  but a refused result with no target** (and refuses a second inference), so an
  inferred bit can never displace, or be reported as, an answer: the result
  keeps `Refused=TRUE`, `Target=NONE`, and carries the bit in separate
  `Inferred*` fields;
* the provenance is the enum `inferred_from_revision`, and the source image's
  **SHA-256 (raw 32 bytes)**, its BIOS version label and the exact bit travel
  with it;
* the wording has one owner, `VtxProvenanceWording()`, and the two sentences
  cannot be confused:

  ```
  DERIVED FROM THIS IMAGE: CMOS 0x5E bit 6 (mask 0x0040)
  INFERRED, NOT DERIVED FROM THIS IMAGE: CMOS 0x5E bit 6 (mask 0x0040)
    transferred from BIOS A7512IMS.17E sha256 7274…4BA1
    - confirm the bit on the machine before relying on it
  ```

**What it fires on.**  `tools/bios/vtx_revision_transfer.py` reads the round-9
results, groups by vendor + board + BIOS model prefix, orders revisions by their
own version token, and applies the three conditions.  On the 1288-core corpus it
produces exactly **2 records**, both the same board pair:

| board | older image | result | transferred bit | source | agrees with own token |
|---|---|---|---|---|---|
| MSI P45 Platinum | `A7512IMS.160` (771) | `REFUSED_AMI_NO_ITEM_STRING`, hidden | ext `0x5E`/6 (`0x0040`) | `A7512IMS.17E`, sha256 `727482DEBA68008B…` | **yes** |
| MSI P45 Platinum | `A7512IMS.160` (ORIG, sha `4000AF90…`) | same | ext `0x5E`/6 | same | **yes** |

It **skips 39 pairs, and the skip reasons are the safety property working**:
28 by condition 3 — 26 where the older image's own result says its VT item is
**visible**, and 2 (the P5KC 0903 pair) where the status is **unknown** because
that image refuses before the title search runs.  The tool does not assume what
it cannot establish: `unknown` is not `hidden`, so those two are skipped too
(and the 0903 image's own 0x21 part does carry `Vanderpool` at decoded offset
`28972`, so skipping was also the right outcome) — and 11 boards with no
answering revision at all.  Every width-gate sibling pair is therefore excluded,
P5KC 0903 included.

**The P45 Neo2 experiment — what happened.**  The research proposed analysing
`A7512IMS.351` (P45 Neo2 v3.5b1) to see whether the newly visible
`Intel Virtualization Technology` item lands on `0x5D`/6, the bit our refused
v3.4 (`A7512IMS.340`) already derives.  **`.351` could not be obtained here**:
it is not in the downloaded archive (the corpus has only `.340`), the MSI
download CDN returns 404 for every `7512v*` name including the known-good
`7512v34.zip`, and the two mirrors the search turned up
(`msi-forum.de`/`user0870.ohost.de`) no longer resolve.  The experiment is
therefore **not** reported for the Neo2.

The same hypothesis **is** testable inside the corpus, on the sibling product
line that shares the `A7512IMS` model number — and it **confirms** it:

| image | version | verdict | token | derived | presence |
|---|---|---|---|---|---|
| `A7512IMS.160` (771 and ORIG) | v1.6 | `REFUSED_AMI_NO_ITEM_STRING` | `0x16F6` | ext `0x5E`/6 (`0x0040`), free map, 128 items | **hidden** |
| `A7512IMS.17E` (771 and ORIG) | v1.7E beta | **ANSWER** | **`0x16F6`** | **ext `0x5E`/6 (`0x0040`)**, free map | **visible** |

So in the one pair the corpus can test, **the later BIOS adds the title and
nothing about the bit moves**: same token, same byte, same bit, same mask — and
that bit was unclaimed in the older image's own map.  The older build's item is
hidden, exactly as MSI's "not visible to you" says, and the transfer records it
as inferred rather than derived.  By the same shape, the Neo2 `.340`'s
`0x16EE` → ext `0x5D`/6 is the candidate a `.351` analysis would test; that
remains an experiment, not a result.

### 14.6 In-image confirmation, cited: what the bit rests on, and where

Where the image's own code can corroborate the bit, it does, and the offsets are
in the result's evidence list.  Three worked examples (all offsets are
decoded-SLAB offsets for AMI; `PartRomOffset` in the evidence gives the ROM
offset of the part):

| image | what is cited | offsets |
|---|---|---|
| ASUS P5KC 0903 (refused, free) | writer `mov ecx,0x3A` … `wrmsr`; the token load; the setup-service `lcall`; the decoder arithmetic; the extended-bank route; the map | writer `0x5CC5`; `mov ax,0x1676` at `0x5CD4`; `lcall F000:A058` at `0x5CD7`; `and bx,0x0FFF` `0x33DF`, `shr bx,3` `0x33E4`, `shr dx,0x0C` `0x3402`, `div bx,8` `0x3456`; `sub al,0x80` `0xBB3C`, `out 0x72` `0x748B`, `out 0x73` `0x749E`; 119 items, 209 calls |
| MSI P45 Platinum .160 (hidden) | **two** writers, both reading the same token; the extended-bank route; the map; and the *absence* of the title in the decoded 0x21 part | writers `0x2164`/`0x2529`; `mov ax,0x16F6` at `0x2182`/`0x2548`; `lcall F000:7492` at `0x2185`/`0x254B`; `sub al,0x80` `0x163D6`; `out 0x72` `0x8E16`, `out 0x73` `0x8E1E`; **128 items, 210 call sites**; no `ami.item_string` evidence |
| Gigabyte EP45T-UD3R (Award) | the 25-byte record; the page table entry that names its page; the label selector from `_EN_CODE.BIN` | record `0x10784` (cmos `0x1B`, mask `0x0004`); the containing page is member `[0x105C2,0x10833)`, one of **12** ranges the table at member `0x1F85D` names; selector decode `0x2674`; **297 records examined**, bit free |

A menu page table that *lists* the item therefore confirms the Award bit (the
record is inside a page the image's own table names), a setup-service call site
plus the writer confirms the AMI bit's provenance, and the title string confirms
identity.  What none of them confirms is the **value semantics on hardware** —
see §14.10.

### 14.7 Fixtures and CI

Six new fixtures, each with a negative control, and 62 new assertions (585 →
**647 checks, 0 failures**):

| fixture | proves | control |
|---|---|---|
| `ami_bitmap_collides.rom` | a second setup read (`0x8550`, byte `0xAA` as a width-8 field) overlapping the VT bit refuses `REFUSED_AMI_MAP_COLLIDES` and names **both** tokens | `ami_bitmap_free_wide.rom`: the same wide read one byte over (`0x8560`) answers, map free |
| `award_item_bitmap_collides.rom` | a second Award record at `0x44`/`0x0030` overlapping `0x44`/`0x0010` refuses, naming both record offsets | `award_item_bitmap_free.rom`: the same record at `0x45` answers |
| `ami_no_string.rom` / `ami_other_language.rom` | a token with no title is `presence=hidden`, map free, evidence `ami.item.hidden` | the title-positive fixtures answer with `presence=visible` |
| transfer (CLI + tool) | a refused hidden image gets an `inferred_from_revision` record with the source SHA-256 and the exact bit; a **second** inference is refused; an **answering** image can never be overwritten | `transfer` on `ami_0902.rom` exits 1, `transfer_applied=0`, wording stays `DERIVED FROM THIS IMAGE`; the tool test asserts condition 2 and condition 3 each skip a row |

### 14.8 Reproduction

```
# round-9 corpus run: 1287 images, absolute paths, no --fseg, 120 s per image
python tools/bios/corpus_vtx_analyse.py \
    --manifest tmp/fc/manifest_all.json \
    --out tmp/fc9/results_r9.json \
    --csv docs/VTX_ROM_CORPUS_ROUND9.csv \
    --markdown tmp/fc9/results_r9.md

# the labelled revision transfers (2 records + 39 skips)
python tools/bios/vtx_revision_transfer.py \
    --results tmp/fc9/results_r9.json \
    --out tmp/fc9/transfers_r9.json \
    --csv docs/VTX_REVISION_TRANSFERS_ROUND9.csv \
    --markdown tmp/fc9/transfers_r9.md

# the map of one image, item by item
python tmp/fc/vtx_analyse bitmap <rom>

# the fixture matrix (what CI runs)
python tools/bios/test_vtx_analyser.py
```

Runtime 32.8 s of analyser time for the 1288 cores, slowest image 118 ms, no
timeouts, no non-zero exits other than the documented refusals.  Every image is
hashed before and after its analysis and the driver fails if one changes — all
1287 `rom_unchanged` flags are true.  No ROM, decoded module or F-segment dump is
committed; the committed artefacts are the two CSVs, which carry the SHA-256 of
every image they describe.

### 14.9 The taxonomy after round 9

| # | reason | images | class before | class now |
|---|---|---:|---|---|
| 1 | `REFUSED_AMI_NO_CROSS_CHECK` | 28 | our gap (width gate) | **our gap** — unchanged; the map is free on all 28 and does not change the verdict (§14.3) |
| 2 | `REFUSED_AMI_NO_ITEM_STRING` | 11 | true negative | **hidden item** — the code reads the bit, its map is free, the title was added in a later BIOS (§14.4, §14.5) |
| 3 | `REFUSED_AMI_NO_CHECKSUM` | 10 | our gap | our gap — unchanged; map free on all 10 |
| 4 | `REFUSED_AWARD_AMBIGUOUS_ITEM` | 6 | our gap | our gap — unchanged |
| 5 | `REFUSED_AMI_BAD_CHAIN` | 2 | image defect | image defect — unchanged (no map: the SLAB never decodes) |
| 6 | `REFUSED_AWARD_NO_ITEM` | 2 | true negative | **absent** (the strongest form: the pool has the title, no record uses it) |
| 7 | `REFUSED_AMI_MAP_COLLIDES` | 0 in corpus | — | **new**: a fifth check that vetoes an otherwise-answering image when another item claims the bit.  Fires on fixtures; the corpus has no such image, which is itself the result |

The count of "evidenced true negatives" therefore moves from 13 to **2** — not
because any verdict changed, but because 11 of them are now known to be hidden
items, which is the materially better answer.

### 14.10 What remains refused, and what remains unproven

* **The 28 + 10 + 6 = 44 named gaps** stay refused for their own reasons.  The
  map adds evidence to the first two groups (free in all 38) and answers none of
  them; §14.3 says why that is deliberate.
* **The 11 hidden items** stay refused as `NO_ITEM_STRING`: there is no title to
  point a user at.  The transfer upgrades two of them (P45 Platinum) to an
  *inferred* bit; the other nine remain *derived, unconfirmed*, because no later
  build exists in the corpus.
* **The on-hardware mechanism is still unproven** for every image, exactly as in
  §13.8.  The map corroborates the arithmetic; it does not read a CMOS byte.
  The write path stays gated on the verify-before-write check on the live
  machine, and an `inferred_from_revision` bit is **not** covered by that check
  (the checksum proves the algorithm, not the bit), which is why it must carry
  its label into the offer and be confirmed on the machine before any write.
* **The Award map can store less than it examines** (256 of up to 1035 records).
  The collision verdict is complete; the printed map is not, and
  `map_claims_seen` says so.
* **Transfer ordering is a heuristic.**  Revisions are ordered by the version
  token in the vendor's own file name (`A7512IMS.340`, `P5KC-ASUS-0903`), which
  is right for every family in this corpus but is not a clock.  A board whose
  file names do not carry an orderable version is skipped, not guessed — and a
  transfer is only ever a label on a refused image, never an answer.

---

## 15. Round 10 — the AMD SVM target (VM_CR), and the Intel corpus re-run

The analyser gained a second target in version 4: the writer of **`VM_CR`, MSR
`0xC0010114`** (bit 4 `SVMDIS`, bit 3 `LOCK`), its setup gate and that item's
CMOS byte/bit.  The full report is
[`AMD_SVM_ROM_ANALYSIS.md`](AMD_SVM_ROM_ANALYSIS.md).  For this corpus the
relevant fact is a negative one, and it is the regression proof:

* the 1287-image / 1288-core round-9 corpus was re-run with the AMD analyser;
* **all 1229 answers are byte-identical**, including the evidence offsets,
  checksum fields, map fields and wording; only the result `version` moved
  3 → 4;
* **no refusal changed reason**; no image selected the AMD path, because no
  image in this Intel-era archive has an AMD `VM_CR` access.

The archive search for AMD-chipset boards found none: the 32 "nForce" hits are
LGA775 nForce 610/630/7050/7100/7150 boards, not AM2/AM3 690/770/780/790
boards.  The real AMD images are the four ASUS K8/K10 downloads plus the HP
SoftPaq documented in the AMD report.

### 15.1 Version 5 does not intersect this archive

## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-09 | 58e24b2 | feat(bios): Phoenix/TrustedCore core, LZINT and the TEMPLAT gate |
| 2026-12-09 | 4f62ecc | feat(bios): AMD SVM target (VM_CR) with token, direct and inline gates |
| 2026-12-09 | aa486a0 | feat(bios): item-CMOS bit map, collision check, hidden items, labelled transfer |
| 2026-12-09 | 3bb117a | feat(bios): 1287-image run - 1228 answer, taxonomy, two fixes |
| 2026-12-09 | 3c68c98 | fix(bios): derive Award checksum/items by shape and scan containers |
| 2026-12-08 | f0153b7 | docs(bios): measure the analyser on 29 boards from the live archive |
| 2026-12-08 | d51659f | feat(bios): find the Award item table in Gigabyte's System BIOS |
| 2026-12-08 | 75299ec | feat(bios): answer the Award VT-x item from _ITEM.BIN, no F-segment needed |
| 2026-12-08 | eadc920 | fix(bios): widen the AMI cross-check by its measured structure |
| 2026-12-08 | 374d092 | fix(bios): close the five VT-x ROM analyser gaps the corpus exposed |
| 2026-12-08 | f2599be | feat(bios): validate the VT-x ROM analyser on 26 real LGA775 ROMs |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
