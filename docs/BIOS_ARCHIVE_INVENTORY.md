# The complete LGA775 archive: 637 links downloaded, verified and inventoried

**Status:** all 637 CSV rows resolved to an HTTP 200 body with an archive magic (**636 unique archives**, **837,155,998 bytes / 0.78 GiB**); the one duplicate row reuses the same archive.  **635 of 636 archives extracted cleanly**, yielding **1442 image candidates** (1.36 GiB); one Biostar ZIP is truncated at source and is counted as a damaged archive, not extracted.  Nothing here is committed except this document; every ROM, archive and extracted file lives outside the repository.

## 1. Method (unchanged rules of engagement)

The source is the committed enumeration [`vtx_lga775_offered.csv`](vtx_lga775_offered.csv): 637 rows, 629 distinct vendor+board labels, 636 unique URLs (one URL, Asus `P5G41T-M LX2/GB`, appears twice).  Every request used:

* a plain `curl` client with a normal desktop Chrome `User-Agent`;
* the listing page `https://oldrigrevive.com/lga775/modified-bios-lga771-775-xeon/` as `Referer`;
* one request at a time, **1.2 s** apart, no retries, no cookies, no proxy, no headless browser, no CAPTCHA service;
* a 2 GiB free-space floor and an immediate stop after a second 403/429.

Each body was tested for archive magic before being kept: a `PK\x03\x04` ZIP, `Rar!\x1a\x07` RAR, or `7z\xbc\xaf\x27\x1c` 7z header.  An HTML body saved under a `.zip` name would have been recorded as a failed row, not extracted; none occurred.  Every archive is recorded with URL, HTTP status, bytes, SHA-256 and `cf-cache-status`, and re-hashed after the run.

Manifests (not committed): `tmp/bios_all/manifest.json`, `tmp/bios_all/manifest.jsonl` and the 637-row table `tmp/bios_all/MANIFEST.md`.  The asset tree is on the roomy data volume through a directory junction: `tmp/bios_all` → `G:\dsh-bios-all`, so the documented paths are unchanged.

## 2. Coverage and verification

| metric | value |
|---|---|
| CSV rows / unique URLs | 637 / 636 |
| rows resolved (200 + archive magic) | 637 |
| unique archives | 636 |
| duplicate rows sharing one archive | 1 |
| failed rows | 0 |
| not requested rows | 0 |
| archive bytes | 837,155,998 (0.78 GiB) |
| archives re-hashed to manifest SHA-256 | 636 |
| SHA-256 mismatches / missing | 0 / 0 |
| structurally damaged archives | 1 |
| extracted archives complete | 635/636 |
| extracted files | 1625 |
| extracted bytes | 1,506,158,701 (1.40 GiB) |

HTTP status over the 636 unique URLs: **200=636**.  `cf-cache-status`: **EXPIRED=5, HIT=30, MISS=600, REVALIDATED=1**.

**No HTTP failures.**

### One damaged archive (fetched, not extractable)

| # | vendor | board | bytes | SHA-256 | why |
|---|---|---|---|---|---|
| 310 | Biostar | TP45E-Combo 6.2 | 369,436 | 3A8A5986FFEB57A063E5579CCE72D5E59FFDF274EE05CA58A468BDA21B487C56 | failed: ZIP central directory absent; body ends mid-member. Independent re-fetch at 2026-12-09T03:12Z returned the same 369436 bytes, same SHA-256, Content-Length 369436, cf-cache-status HIT; source-side truncated asset, not a transfer error. |

The ZIP passes the `PK\x03\x04` magic test but has no central directory and ends mid-member; `bsdtar` reports 541,779 bytes needed and 369,278 present.  A single independent re-fetch (same plain client, same URL, after the batch) returned **the same 369,436 bytes and the same SHA-256** with `Content-Length: 369436` and `cf-cache-status: HIT`.  That is a source/cache defect, not a transfer truncation on this side, and it was not retried again.

## 3. Inventory: archives → images

| metric | value |
|---|---|
| BIOS image candidates | 1442 |
| image bytes | 1,459,093,504 (1.36 GiB) |
| non-image files (flashers, readmes, docs) | 183 |
| unique image contents (SHA-256) | 1373 |
| duplicate image copies | 69 |
| archives with more than one image | 616 |
| multi-core files (both cores in one file) | 0 |
| multi-core archives (AMI + Award members) | 3 |
| archives with zero images | 1 |
| archives with extraction errors | 1 |

### By vendor

| vendor | CSV rows | archives | extracted | archive bytes | images | image bytes | AMI | Award | multi-core | UEFI | era |
|---|---|---|---|---|---|---|---|---|---|---|---|
| Asus | 174 | 173 | 173 | 266,498,298 | 397 | 463,994,880 | 367 | 30 | 0 | 0 | 32-bit-era:43, core2-era:352, unknown:2 |
| Gigabyte | 123 | 123 | 123 | 176,223,210 | 329 | 317,718,528 | 0 | 329 | 0 | 0 | 32-bit-era:24, core2-era:305 |
| Biostar | 81 | 81 | 81 | 69,853,482 | 160 | 130,023,424 | 90 | 70 | 0 | 0 | 32-bit-era:38, core2-era:122 |
| ECS | 66 | 66 | 66 | 75,189,468 | 138 | 129,499,136 | 132 | 6 | 0 | 2 | 32-bit-era:10, core2-era:128 |
| Foxconn | 55 | 55 | 55 | 54,708,571 | 93 | 79,691,776 | 42 | 51 | 0 | 0 | 32-bit-era:28, core2-era:61, unknown:4 |
| Asrock | 54 | 54 | 54 | 59,449,205 | 112 | 92,274,688 | 112 | 0 | 0 | 0 | 32-bit-era:10, core2-era:82, unknown:20 |
| MSI | 38 | 38 | 38 | 43,845,741 | 78 | 108,527,616 | 72 | 6 | 0 | 0 | 32-bit-era:2, core2-era:68, unknown:8 |
| Jetway | 20 | 20 | 20 | 21,197,348 | 46 | 46,137,344 | 28 | 18 | 0 | 0 | core2-era:46 |
| Abit | 13 | 13 | 13 | 36,348,409 | 58 | 58,720,256 | 0 | 58 | 0 | 0 | core2-era:44, unknown:14 |
| Zotac | 13 | 13 | 13 | 33,842,266 | 31 | 32,505,856 | 10 | 21 | 0 | 0 | core2-era:31 |

### By core

| core | images | share |
|---|---|---|
| AMI | 853 | 59.2% |
| Award | 589 | 40.8% |

### By era / architecture

| era tag | images | meaning |
|---|---|---|
| 32-bit-era | 155 | 945/946/955 and VIA/SiS P4 chipsets (also Asus P5L/P5GC/P5PE/P5VD/P5SD): pre-Core-2 boards, flagged and counted, not analysed |
| core2-era | 1239 | 965/G3x/P3x/G4x/P4x/X3x/X4x/nForce 6xx-7xx: the analyser's target set |
| unknown | 48 | CSV chipset section empty and the board label names no era token |
| UEFI (flag) | 2 | images carrying `_FVH` volume headers (flagged, not treated as UEFI-only) |
| UEFI-only core | 0 | no AMI/Award marker: a true UEFI image |

The era tag is deliberately coarse.  The CSV has 292 rows with an empty `chipset_section`, so a blank section is only a missing hint, not a claim about the silicon.  It is used for counting, never to suppress an analysis.

**Out of scope by architecture:** 0 UEFI-only images and 155 pre-Core-2 (32-bit-era) images are counted here and left for a different question.  The in-scope list is 1287 images.  A further 2 images carry a UEFI `_FVH` flag but are AMI legacy images (both copies of one ECS G31T-M3 ROM, with a 192 KiB firmware-volume-like block and a non-standard filesystem GUID), so they are counted as a *flag*, not as UEFI firmware.

## 4. Multi-image and multi-core

Almost every archive carries the stock image and the Xeon-modified image (directories `ORIG/` and `771/`, sometimes several board revisions), which is why the multi-image count is large by construction: **616 archives with more than one image**.

A **multi-core file** would carry both an AMI `AMIBIOSC` header and an Award `-lh5-` member table (or `*MRB*`) in one file.  The run found **0** such files.  A **multi-core archive** carries an AMI image and an Award image as separate members — the Jetway BI-500 shape (`BI5X0KA5.BIN` Award, `BI5X0KA5.ROM` AMI).  The run found **3** such archives; they are listed in `INVENTORY.md`.

## 5. What the analyser should be pointed at next

* **`tmp/bios_all/image_list.json`** — 1442 image candidates, one object each: vendor, board, chipset, archive, member path, size, SHA-256, core, era, and the raw marker offsets.  This is the full inventory.
* **`tmp/bios_all/image_list_in_scope.json`** — the 1287 candidates the VT-x analyser should actually open: core AMI/Award/multi-core and era not 32-bit-era.
* The images are rooted at `tmp/bios_all/img/<vendor>/<archive-stem>/`; each list entry's `path` is relative to `tmp/bios_all/img/`.
* Suggested driver invocation (the existing generic corpus driver):

```
python tools/bios/test_vtx_analyser.py --rom-dir <directory of images>
```

For a list-driven run, feed `image_list_in_scope.json` one file at a time; the driver's `--rom-extra` accepts a single image.  The per-image result keys are already in the list, so a result row can be joined back to vendor/board without guessing from file names.

## 6. Host behaviour, and where this stopped

The host answered every request with HTTP 200.  **No 403 and no 429 occurred**, so the prescribed slowdown was never triggered and the run never stopped: it covered all 637 rows.  The `cf-cache-status` mix (EXPIRED=5, HIT=30, MISS=600, REVALIDATED=1) is the honest caveat: a `MISS` means Cloudflare fetched from the origin, so the bytes prove the URLs are obtainable by a plain client, not that the origin was idle.  Pacing was fixed in advance at 1.2 s and was not raised or lowered in response to the server.

Two mechanical deviations, both recorded per row in the manifest:

1. 27 URLs contain a literal space (Asus `P5G41-M LX2-GB.zip`, several Biostar `... Ver. 6.x.zip`, the Gigabyte RAR).  The request line percent-encodes the space as `%20`; the manifest keeps the CSV's literal URL.  The first pass, before that encoding, failed one such row (`P5G41-M LX2-GB`, status 000); the idempotent rerun fetched it at 200.  No URL was dropped.
2. The one `.rar` row (`Gigabyte GA-G33-DS3R (rev. 1.x).rar`) was extracted with the platform's `bsdtar` (libarchive 3.8.9), the only non-ZIP container present; no 7z member was offered.

## 7. Reproduction

```
python tmp/bios_all/tools/download_all.py        # resumable, skips verified files
python tmp/bios_all/tools/extract_all.py         # idempotent per archive
python tmp/bios_all/tools/build_inventory.py     # re-hashes, writes the manifests
```

No credential store, cookie jar or proxy is read or written.  The only committed change is this document; `tmp/` is git-ignored.


## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-09 | a44c7cc | docs(bios): inventory the complete 637-link LGA775 archive |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
