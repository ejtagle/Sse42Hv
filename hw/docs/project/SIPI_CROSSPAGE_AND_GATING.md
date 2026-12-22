# SIPI cross-page accesses and interpreter gating (v20 audit, final note)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


Closes the last v20 audit note: `SipiRun`'s linear accessors translated only
the *starting* linear address and then read/wrote `Size` bytes contiguously
from the resulting physical address.  The audit's "fine while SP is aligned"
caveat is true only because an aligned 2/4-byte access cannot cross 4 KiB -
nothing in the interpreter enforces that alignment.

## Fix 1 - split every linear access at page boundaries

`Sipi.c`, inside the `#if !SSE42HV_SIPI_VM86` guard:

* `SipiReadLinearBlock` / `SipiWriteLinearBlock` walk an access in 4 KiB page
  chunks, translate **each chunk's** linear base through `SipiTranslate`, and
  copy only the in-page part.  `SipiReadLinearWord/Dword` and
  `SipiWriteLinearWord/Dword` are now thin wrappers over them, so every
  mem/operand path is correct by construction.
* The instruction fetch no longer translates once and dereferences a host
  pointer: it reads its 16-byte window through `SipiReadLinearBlock`, so a
  fetch window straddling a page boundary takes each page from its own PTE.
  (The old fetch also called `SipiIsHostAddrSafe(...,16,...)`, which rejects
  anything wider than 8 bytes, so it could never have succeeded; the block
  reader checks in <=8-byte pieces.)
* `SipiStackAddr` became `SipiStackLinear`: it returns the **linear** address
  after the 64 KiB segment-limit check, and all 22 stack users (PUSH/POP,
  PUSHA/POPA, CALL near/far, RET/RETF, IRET, INT, ENTER, LEAVE, segment
  pushes) perform the access through the linear helpers.  The old helper's
  start-address-only translate + host-map check is gone.
* `SipiWriteLinearBlock` validates every page before writing, so a failing
  second page cannot leave half an operand written in the first.
* Read/write failures are `EFI_DEVICE_ERROR` (interpreter halts) instead of
  silently using the wrong frame.  Unsafe single-byte writes keep the
  long-standing "hardware would drop it" behaviour; multi-byte writes now
  fail loudly like the old stack-write check did.

Removed because unused after the rewrite: `SipiReadByte`/`WriteByte` stay
(block helpers), `SipiReadWord`, `SipiWriteWord`, `SipiWriteDword` were deleted
and `SipiReadDword` remains for the descriptor/page-table walkers.

## Fix 2 - gate the dead interpreter

`SSE42HV_SIPI_VM86` is 1: `SipiEmulateAndLaunch()` returns right after
`SipiSetupVm86Guest()`, so `SipiRun` only runs in a VM86-off build or under
`PcdSse42HvVerbose` (default FALSE).  Everything reachable only from it is now
compiled only when the VM86 path is disabled:

* interpreter + helpers + all three self-tests (`Sipi.c` guarded region),
* the GDT/TSS decode and protected-mode launch tail that consumes `SipiRun`'s
  result (`SipiDecodeSegment`, `SipiFindFlatStackSegment`, `SipiWriteSegment`,
  `SipiValidateRetainedTr`, `SipiReconstructTr`, and the tail of
  `SipiEmulateAndLaunch`),
* the `SipiRunSelfTest*` prototypes (`Sipi.h`) and calls (`DxeMain.c`).

`SipiLinear()` stays unconditional (the VM86 path logs CS:IP).  The VM86-off
configuration still compiles, self-tests included (verified with a private
build of `SSE42HV_SIPI_VM86=0`).

## Evidence

| build (RELEASE, CLANGPDB) | size | sha256 |
|---|---|---|
| before, unmodified 2be37be (Linux rig PCDs) | 276,800 B | `FB34880174CFF68B...` |
| after, Linux rig PCDs | 270,592 B | `D73E1FC7C438A5434B645C03BEF3C180D8D614B610C62504A4E9D37E15038B2F` |
| after, production PCDs | 270,592 B | `6A91A908E4579C9D71E43397BCB9B510EBAEFDE79D645AC1CB5A6796BC0859E9` |

`llvm-readobj --sections`: `.text` raw 158,688 -> 154,560 (-4,128),
`.data` raw 117,440 -> 115,360 (-2,080) = **-6,208 B**.  Interpreter-only
strings ("CS:IP fetch out of bounds", "segment-limit violation") are absent
from the new image; every VM86-launch string remains.

Host harness (`tests/sipi_build`, runs the real `Sipi.c` through
`mk_sipi.py` with a 16 MiB flat-memory shim and guest page tables):
235 distinct opcodes, 0 encoding-length errors, 0 memory violations,
692 semantic cases 0 mismatch, and **7/7 cross-page KAT**: word read,
dword read, dword write, unmapped-second-page refusal, `mov eax,imm32`
fetch across the boundary, `push eax` (stack) across the boundary, plus a
negative control proving the old translate-once algorithm reads
`0x0078` where the fixed code reads `0x5678`.

Rigs (all with KAT 73/73, S3 ARMED, 0 resets, 0 VM-entry failures,
0 triple faults): OVMF 2 CPU `/init` + x2apic, 103.6 s; Clover 2 CPU
`/init`, 120.6 s; Clover 1 CPU S3 `S3INIT: WAKE-OK`, 201.4 s.

## Reproduce

```
python tests\sipi_build\mk_sipi.py work\Sse42HvDxe-pages\Sipi.c
clang -O1 -o tests\sipi_build\sipi_harness.exe tests\sipi_build\sipi_harness.c tests\sipi_build\sipi_shim.c
tests\sipi_build\sipi_harness.exe
powershell -File bochstest\pages_build.ps1 -Tag pages            # Linux rig PCDs
powershell -File bochstest\pages_build.ps1 -Tag pagesprod -LinuxDropIoApic off
powershell -File bochstest\pages_build.ps1 -Tag x -Vm86 off -NoContainer   # alt config compiles
```
