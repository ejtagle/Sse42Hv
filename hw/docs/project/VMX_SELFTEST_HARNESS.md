# VMX self-test harness (OVMF, production-like driver loading)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## Why this exists

The Clover BIOS chain was characterised completely (`BOCHS_TEST_RIG.md`):
boot0af -> boot1f32 -> boot6 all work, a 450,048-byte payload is loaded and
entered, boot6 switches to long mode and clears the screen - and then
CloverEFI's own DXE spins in a `memcpy`-heavy loop without ever loading
`CLOVERX64.EFI`. That is closed stage-2 code and cannot be debugged further
without a Clover build we cannot produce here.

So the hypervisor is exercised the way Clover would load it, but on a firmware
we control:

* `Sse42Hv/SelfTest` - a DXE driver carrying the hypervisor `.efi` as a byte blob
  (`tools/efi2c.py`). At dispatch it calls `LoadImage()` on the blob,
  `StartImage()`, then runs instructions the Penryn model lacks (POPCNT).
  The driver is **not** dispatched by the firmware; it is loaded at runtime,
  exactly as Clover loads it from `drivers/UEFI`.
* Built into the OVMF firmware volume (`OvmfPkgX64.dsc` [Components],
  `OvmfPkgX64.fdf` [FV.DXEFV]) so no disk is needed - the OVMF disk stack is
  still unusable on Bochs' PIIX3 IDE.
* `bochstest/bc_st.txt`: OVMF, `fw_cfg: enabled=0` (Bochs' fw_cfg deadlocks
  OVMF), CPU model `core2_penryn_t9600` (SSE4.1, no SSE4.2/POPCNT), COM1 to file.

Run:

```
tools\build_efi.ps1                     # driver -> out\Sse42HvDxe_RELEASE.efi
python tools\efi2c.py out\Sse42HvDxe_RELEASE.efi <edk2>\Sse42Hv\SelfTest\Sse42HvBlob.h gSse42HvDxeImage
build -p OvmfPkg\OvmfPkgX64.dsc ... -D DEBUG_ON_SERIAL_PORT=TRUE
bochs -q -unlock -f bochstest\bc_st.txt
```

## Result (out/selftest_serial.log)

```
[Sse42Hv] Core 2 class model 0x7, no SSE4.2 - installing
[Sse42Hv] raw CPUID.1: eax=0x1067A ... (VMX=1 SSE4.1=1 SSE4.2=0 POPCNT=0)
[Sse42Hv] self-test POPCNT OK: 0x10
[Sse42Hv] self-test CRC32 -> 0x1E923211
[Sse42Hv] self-test AESENC OK / PCLMULQDQ OK / RDRAND OK / MOVBE OK
[Sse42Hv] self-test CPUID OK (SSE4.1|SSE4.2|POPCNT|HYPERVISOR set; VMX hidden)
[Sse42Hv] self-test XGETBV OK / XSETBV rejects AVX mask / XSETBV x87+SSE OK
[Sse42Hv] self-test XSAVE FAIL status=Device Error        <-- root-mode VMCS read
[Sse42Hv] self-test XRSTOR FAIL status=Device Error       <-- same
[Sse42Hv] SIPI self-test OK (PE set, PG clear, gdt 0x80000)
[Sse42Hv] SIPI Win11 self-test OK (far jmp [edi+0x60])
[KAT] PASS ... x23, [KAT] FAIL x0
```

23/23 KATs pass, 8/10 self-tests pass, **zero exceptions** (previously two
`#UD` crashes).

## Three real driver bugs found by this harness

1. **`EmulatorGetPagingState()` used `VMREAD` unconditionally.** Emulating an
   instruction with a memory operand outside a VM exit (MOVBE KAT) raised `#UD`
   because `VMREAD` is only defined in VMX operation. Fixed: when
   `!gVmxContext[Cpu].VmxOn`, read CR0/CR3/CR4/EFER from the live
   registers/MSRs instead.
2. **FS/GS base in the address calculation** had the same problem; now falls
   back to `MSR_IA32_FS_BASE` / `MSR_IA32_GS_BASE` in root mode.
3. **`VmxRead()` / `VmxWrite()` executed the instruction without checking VMX
   state**, so any caller before `VMXON` (or after a failed bring-up) crashed
   the machine. Both now return `EFI_DEVICE_ERROR` when not in VMX operation,
   and `VmxExit.c` clears `VmxOn` after `VMXOFF`.

These are robustness fixes that matter in production too: a CPU where `VMXON`
fails can no longer take the firmware down with an unhandled `#UD`.

## What is left, in order

1. **The two XSAVE self-tests** now fail cleanly instead of crashing: the XSAVE
   emulation path still asks the VMCS for the exit-instruction length. It needs
   the same root-mode fallback (use the decoded length already held in
   `gGuestCurrent`).
2. **The driver stalls in `Sse42HvAcpiScanAndPatch()`** - the last log line is
   the final KAT, and neither "detected N logical CPU(s)" nor the VMX console
   banner is ever printed. `FindRsdp()` is bounded, so the next suspect is the
   per-table AML walk (bogus table length or an inner loop bound).
3. Once past those, VMXON runs and the real `#UD -> emulate -> resume` path is
   exercised end to end - which is the verdict this whole rig exists for.