# Sse42Hv project logo

Two source images and one generated derivative live here.

| file | bytes | what it is |
|---|---|---|
| `sse42hv-logo-dark.jpg` | 1,045,675 | 1376x768, the circular gold/green **SSE42Hv** emblem on a dark circuit-board background.  This is the variant the splash uses and the one to upload as GitHub's social preview source. |
| `sse42hv-logo-checkerboard.jpg` | 871,505 | 1376x768, the same emblem on a checkerboard "transparency" background (a source variant, not used by the firmware). |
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

## How the firmware bitmap is made

The 1 MB JPEG is **not** embedded in the firmware and Pillow is **not** a build
dependency.  `tools/mk_logo.py` is run once (with any Python that has Pillow,
for example the DSH bundled interpreter) and its output is committed:

```
<python-with-pillow> tools/mk_logo.py
```

It:

1. verifies the source SHA256
   (`b7cdd5dc97defc946ca6c58fe597fc2d89de573d424c2719dddcc487c9e7650c`), so a
   replaced image fails instead of silently changing the crop;
2. crops the 668x668 square around the emblem (centre `(688,381)`, gold-ring
   radius 334 px, measured with a radial brightness profile on the 1376x768
   source);
3. resizes to 256x256 with Lanczos, masks outside the ring to the splash
   background `#0B1220` with a one-pixel feather, and converts to **RGB565**;
4. writes `hw/release/bootmenu/Sse42HvLogo.h` + `Sse42HvLogo.c`
   (131,072 B pixel array, 849 B header) and `docs/logo/social-preview.png`
   (1280x640).

**Depth tradeoff:** RGB565 is 2 bytes/pixel, 131,072 B for the array.  24-bit
RGB would be 196,608 B: only 65,536 B more, but RGB565 is already invisible at
the 160-256 px sizes the splash draws, and the smaller image keeps the boot
menu `.efi` (which is on a FAT32 volume read by DUET before any cache exists)
under 200 KB of added data.  No dithering or palette is used, so the decoder in
`Sse42HvBootGfx.c` is a fixed expansion and one `PackColor` per pixel.

At run time the splash draws the logo at `min(width, height)/3`, capped at
256 px: 256 px on 1024x768 and 200 px on 800x600.  Below 800x600 the logo is
omitted and the scaled text is kept, because the emblem's own fine print would
be illegible; the 80x25 text fallback never draws it.
