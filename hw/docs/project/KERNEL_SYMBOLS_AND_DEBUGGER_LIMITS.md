# Kernel symbols are in place; the debugger needs a different payload path

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What the supplied artifacts gave us

`System.map` (7 MB), `vmlinux` (397 MB), `vmlinux.zst`, `config`, and a rebuilt
`bzImage-LifeboatLinux.efi`.  With KASLR disabled (our command line has
`nokaslr`), the symbol addresses are the link-time ones:

```
_text / startup_64      0xffffffff81000000
paging_init             0xffffffff82feb160
free_area_init          0xffffffff82ffd110
setup_arch              0xffffffff82fd5710
panic                   0xffffffff81d312c0
native_setup_apic       (in the map)
```

## Two findings from checking the images

1. **The rebuilt image rejects its own payload.**  Booting
   `bzImage-LifeboatLinux.efi` prints `ZSTD-compressed data is corrupt` /
   `-- System halted`, while the original `LifeboatLinux.efi` still boots to
   0.117 s.  Both files look structurally identical: `HdrS`, `setup_sects=39`,
   `xloadflags=0x7f`, `code32_start=0x100000`, `pref=0x1000000`, and in both the
   zstd magic sits at file offset `0x52c4` = `setup_bytes + payload_offset`
   (exactly where our loader's copy puts it, since it copies from `setup_bytes`
   and sets `code32_start` = the placement).  So this is a property of the
   rebuilt file, not a loader bug - worth re-running whatever step assembles the
   UKI/bzImage.

2. **The debugger build cannot load the payload.**  Our rig injects the
   container through Bochs' loadfile path (`BX_LOADFILE`, surfaced via fw_cfg).
   With `-rc` active the log says:

   ```
   debugger using rc file '...bp3.rc'
   loadfile: env=[...lb_dbg2.bin]
   loadfile: parsing failed
   ```

   and the fw_cfg log shows no user file.  So the rc-scripted runs never had a
   kernel in them: the "breakpoints at paging_init/free_area_init were never
   hit" result is **invalid** - the guest never got past firmware because there
   was nothing to boot.

## What to change before trusting a breakpoint result

* Give the debugger path a payload source that survives: either
  * build the emulator with the loadfile plugin *and* the debugger in the same
    binary (the current rebuild has the debugger but has lost loadfile, which the
    previous release binary had), or
  * put the container on a raw disk image and teach the loader to read it from
    there - then the debugger run needs no plugin at all.
* Verify the payload arrived before interpreting any breakpoint: the loader
  prints `[SELFTEST] entry` and `container: hv=... kernel=...` on the serial
  line.  If those are missing, the run is meaningless - that check would have
  caught this immediately.

## Next steps, in order

1. Fix/replace the rebuilt image (or use the original for behaviour and the new
   map for symbols, accepting a small mismatch risk).
2. Re-establish payload loading in the debugger build.
3. Then the breakpoint walk (`paging_init`, `free_area_init`, and successors)
   becomes meaningful, and with `vmlinux` the debugger can also single-step
   source lines.
