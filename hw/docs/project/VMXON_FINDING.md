# VMX initialisation now runs; VMXON fails inside Bochs' VMX page handling

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## What changed to get here

`VmxHostPrepare` previously stopped right after relocating the image.  The cause
was the **second** instance of the same bug family as the DRBG deadlock: a local
`InterlockedExchange32` wrapper in `VmxHost.c` built from

```c
while (InterlockedCompareExchange32 (Value, New, Old) != Old);
```

but EDK2's signature is `(Value, CompareValue, NewValue)`.  The comparison value
was wrong, so the CAS never fired and "exchange" became a no-op.  The arena lock
is *acquired* with a correct CAS but *released* with this broken helper, so the
lock stayed set and the next allocation spun forever.

Fixed by correcting both wrappers (32-bit exchange and the 64-bit OR):

```c
while (InterlockedCompareExchange32 (Value, Old, New) != Old);
```

Result: VmxHostPrepare completes.

```
[Sse42Hv] VmxHost: image relocated orig=0x3EF82000 new=0x3FDE5000 arena=0x3FC76000 size=0x57000
[Sse42Hv] VmxHost: identity PT ok / GDT/TSS ok / private IDT ok
[Sse42Hv] VmxHost: IA32_VMX_MISC=0x401E0 bit8 (WAIT_FOR_SIPI) = 1
[Sse42Hv] VmxHost: identity PML4=0x3FC76000 GDT=0x3FCB8000 TSS=0x3FCB9000
[Sse42Hv] S3ResumeInit: PcdSse42HvS3Enable runtime value = 1
[Sse42Hv] S3 ARMED: dispatch hook registered at 0x3FDFADDC, park page 0xF000, 0 AP slot(s), 1 CPU(s)
```

With `PcdSse42HvDeferVmxonToExitBootServices = FALSE` the VMX path now executes:

```
[Sse42Hv] VMX: IA32_FEATURE_CONTROL=0x0 (lock=0 vmxon=0)
[Sse42Hv] VMX: after write, IA32_FEATURE_CONTROL=0x5
[Sse42Hv] VMX: VMXON region phys=0x3FCBB000 aligned=1 RevId=0x2B (IA32_VMX_BASIC=0xD810000000002B) readback=0x2B
[Sse42Hv] VMXON err=1 (cpu0)          <- VMfailInvalid
```

and Bochs logs:

```
VMXON: not expected (0 != 43) VMCS revision id !
```

## The contradiction, narrowed down

Bochs reads **0** where the driver just wrote `0x2B`:

* the driver writes `0x2B` then immediately reads it back through the same
  pointer: `readback=0x2B`;
* a page-table walk (`VmxHostVaToPa`) confirms the mapping is identity:
  `cr3=0x3F601000`, PML4 entry `0x3F602023` -> PDPT at `0x3F602000`, and the
  translated address equals the virtual one;
* Bochs' `VMXReadRevisionID()` reads `read_physical_dword (pAddr + 0, MEMTYPE(...), BX_VMCS_ACCESS)`
  and the revision field offset is `0x0000`, so it addresses the same bytes.

Two side observations support "the write never reached that physical page":

* a physical dump of `0x3FCBB000` taken at t=60 s shows the EDK2 pool fill
  pattern `0xAF` - but that dump is *after* the driver failed and returned, so
  EDK2 may have reused the page; it is not proof of the state at VMXON time.
* Bochs' VMX accessor may be reading through its VMCS page cache rather than the
  backing store, which would explain reading 0 for a page the guest wrote with a
  plain store.

## Next step

Instrument Bochs' VMX page path: print `pAddr` and the value inside
`VMXReadRevisionID`, and check whether `BX_VMCS_ACCESS` reads bypass the plain
store (i.e. whether the VMXON page must be registered in the VMX page map
first).  That distinguishes "driver wrote the wrong address" from "emulator
reads a stale page", and only the second is a Bochs limitation to work around.
