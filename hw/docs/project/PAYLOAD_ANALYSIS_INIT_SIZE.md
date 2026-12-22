# Why the rebuilt image says "ZSTD-compressed data is corrupt"

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What was measured

| item | value |
|---|---|
| `vmlinux.zst` (standalone, you provided) | `zstd -t` **OK**, 379 MiB decompressed, 397,587,960 bytes |
| `vmlinux` (uncompressed) | 397,587,960 bytes - identical size, so the standalone stream is good |
| image payload header (both images) | `28 b5 2f fd 04 88 ...` - valid zstd magic, **FCS flag 0** (streaming frame, no declared content size) |
| `vmlinux.zst` header | `28 b5 2f fd 84 68 ...` - FCS flag 2 (content size present) |
| `init_size` - original image | 65,937,408 bytes |
| `init_size` - rebuilt image | 65,851,392 bytes |

Two of my own attempts were inconclusive and should not be trusted as evidence:
extracting `payload_length` bytes produced a **truncated** frame (`zstd -l` says
"incomplete frame"), because that field is not the frame length; and PowerShell
redirection of a 380 MB binary stream is not a valid comparison.

## The likely cause, and it fits every observation

`init_size` is the amount of memory the decompressor is allowed to use - it must
hold the **decompressed** kernel.  Both images declare about **66 MB**.

The standalone vmlinux decompresses to **380 MB** - because it was built with
debug information.  If the bootable image embeds that same kernel, the
decompressor is handed a 66 MB budget for a 380 MB image, and the failure it
reports is exactly what we see: `ZSTD-compressed data is corrupt`.

That also explains why the **original** image boots to 0.117 s and the rebuilt one
does not: the original was built without debug info in the image.

## What to build

Separate the two artifacts, which is what the original did:

* **bootable image** (`bzImage`/UKI): `CONFIG_DEBUG_INFO=n`, so the payload
  decompresses to something that fits `init_size` (~66 MB) and the image boots;
* **symbols** (`vmlinux`, `System.map`): build once with
  `CONFIG_DEBUG_INFO=y`, `CONFIG_KALLSYMS_ALL=y`, and keep them beside the image.

The symbol *addresses* only shift if the code changes, so a debug build of the
same source is good enough for breakpoints and RIP lookup even when the bootable
image is the non-debug one - that is the combination to use with the debugger.

## Verified meanwhile (no action needed)

The injection path is correct end to end: the container carries the kernel at the
right size, the loader copies `setup_bytes` onward into memory sized by
`max(init_size, kernel_bytes)`, and it sets `code32_start` and `pref_address` to
the actual placement.  The payload lands exactly where the boot protocol expects
it (`placement + 0x2c4`).
