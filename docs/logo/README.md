# Sse42Hv project logo

Two source images and the generated derivatives live here.

| file | bytes | what it is |
|---|---|---|
| `sse42hv-logo-dark.jpg` | 1,045,675 | 1376x768, the circular gold/green **SSE42Hv** emblem on a dark circuit-board background.  This is the variant the splash uses and the one to upload as GitHub's social preview source. |
| `sse42hv-logo-checkerboard.jpg` | 871,505 | 1376x768, the same emblem on a checkerboard "transparency" background (a source variant, not used by the firmware). |
| `sse42hv-logo-256.jpg` | generated | 256x256, the firmware asset: a **square crop** of the emblem, resized aspect-preserving.  Committed so the JPEG the firmware carries is reviewable. |
| `social-preview.png` | generated | 1280x640, the emblem recorded on the splash background.  GitHub's recommended social-preview size. |

## Provenance

**AI-generated (Google Gemini) and supplied by the project author, Eduardo Jose
Tagle.**  The image was generated at the author's request and selected by him.
It is not derived from any third-party logo, photograph or font, and no other
person or organisation is an author of it.  `CREDITS` records the generating
tool as assistance only; it does not claim authorship or copyright.

GitHub has no API field for a repository's social preview image: setting it is
**one manual step**, in *Settings -> General -> Social preview -> Upload an
image*, using `docs/logo/social-preview.png` from this directory.

## Licensing

The logo is distributed as a project asset under this repository's terms.  The
project's documentation assets are `BSD-2-Clause-Patent` (see `LICENSE`), and
the same terms are offered for these images.  Note the honest caveat: in some
jurisdictions an image generated entirely by an AI model may not attract
copyright protection at all, so there may be no exclusive right to license.
The author makes no claim beyond what applies, and the images are provided
"as is", without warranty of any kind.  They are not attributed to any other
author.

## How the firmware image is made (aspect ratio is part of the contract)

The 1 MB JPEG is **not** embedded in the firmware and Pillow is **not** a build
dependency.  `tools/mk_logo.py` is run once (with any Python that has Pillow,
for example the DSH bundled interpreter) and its output is committed:

```
<python-with-pillow> tools/mk_logo.py
```

The emblem is **circular**, and the source frame is **1376x768** (not square).
Resizing the whole frame straight to 256x256 squashes that circle into an
ellipse; that is exactly the defect this pipeline must not reintroduce.  The
script therefore:

1. verifies the source SHA256
   (`b7cdd5dc97defc946ca6c58fe597fc2d89de573d424c2719dddcc487c9e7650c`), so a
   replaced image fails instead of silently changing the crop;
2. finds the emblem's **actual** bounding box instead of assuming it is
   centred or full-height: threshold the gold ring (`red > 80 and red > blue +
   20`) and take the min/max of every passing pixel.  On the committed source
   that box is `(359,52)-(1018,716)`, i.e. **659x664**, centre `(688.5, 384)`;
3. crops a **square** region centred on that box, with a 6% margin:
   `(336,32)-(1040,736)`, **704x704**, clamped to the frame so it never
   stretches;
4. resizes that square crop to 256x256 with Lanczos and saves
   `docs/logo/sse42hv-logo-256.jpg` at quality 85 (25,732 B; the 30 KB budget
   is enforced);
5. re-opens the JPEG it just wrote, finds the emblem again and **fails** if
   `|width - height| > 2 px`.  Measured on the committed asset: emblem bbox
   `(8,8)-(248,249)` = **240x241**, `|dw| = 1`;
6. writes `hw/release/bootmenu/Sse42HvLogoJpeg.c` + `Sse42HvLogoJpeg.h`
   (25,732 B JPEG array).

The same numeric check is committed as `tools/test_logo_aspect.py` and runs in
the `tools` CI job, so re-generating a squashed asset cannot pass review.  That
test also checks the renderer: `Sse42HvBootGfxDrawLogo()` takes one `Size`
argument and maps both source axes through it, and the header refuses a
non-square `WIDTH`/`HEIGHT` at compile time (`#error`), so a square source goes
into a square destination 1:1 in aspect.

**Why JPEG and not the old RGB565 array?**  The JPEG is 25,732 B in the image
instead of a 131,072 B RGB565 array (196,608 B as RGB24); picojpeg decodes it
once per graphics session into a pool buffer, which is far cheaper in the
FAT32-before-cache budget than the raw array.  The old RGB565 path and its
`Sse42HvLogo.c`/`Sse42HvLogo.h` files are gone.

At run time the menu draws the logo at `min(width, height)/3`, capped at
256 px: 256 px on 1024x768 and 200 px on 800x600.  Below 800x600 the logo is
omitted and the text is kept, because the emblem's own fine print would be
illegible; the 80x25 text fallback never draws it.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11: history table added. |
| 2026-12-07 | `f625d6f` | fix(bootmenu): circular logo crop and a proportional body face |
| 2026-12-07 | `2b190ff` | feat(banner): identity banner, graphical splash with the project logo, support page |
