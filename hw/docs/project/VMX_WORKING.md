# VMX is working end to end (12/12 guest tests)

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The three bugs that stood between the driver and a running guest

### 1. Arena spinlock never released (VmxHostPrepare hang)

`VmxHost.c` built its own `InterlockedExchange32` from

```c
while (InterlockedCompareExchange32 (Value, New, Old) != Old);
```

EDK2's signature is `(Value, CompareValue, NewValue)`.  With the comparison
value wrong the CAS never fires, so "exchange" is a silent no-op.  The arena
lock is acquired with a correct CAS and released with this helper, so the second
allocation in `VmxHostBuildIdentityPageTables` spun forever.  Fixed by using the
correct argument order (also in the 64-bit OR helper).

### 2. SysV register conventions in a Microsoft-ABI build  (VMXON got address 0)

Every VMX helper in `VmxAsm.S` took its first argument from `%rdi`, and the
trampoline documented `rdi/rsi/rdx/rcx` for its four arguments.  EDK2 on
CLANGPDB builds EFIAPI (and the default calling convention) as **Microsoft
x64**: arguments arrive in `%rcx`, `%rdx`, `%r8`, `%r9`.  So VMXON was reading a
garbage address - Bochs reported `pAddr=0x00000000` and rejected the VMXON
region's "revision id 0".

Fixed: `AsmVmxon`, `AsmVmptrld`, `AsmVmclear`, `AsmVmptrst`, `AsmVmread`,
`AsmVmwrite`, `AsmSetRflags` now use RCX/RDX (VMREAD/VMWRITE keep the value in
RDX and save RFLAGS in R8), and the trampoline passes
`VmxLaunchGuestForCpu(CpuIndex, Rip, Rsp, Rflags)` in RCX/RDX/R8/R9.
Confirmation from Bochs:

```
VMXReadRevisionID DEBUG: pAddr=0x3fcbb000 vmcs=0x2b plain=0x2b     <- VMXON
VMXReadRevisionID DEBUG: pAddr=0x3fcbc000 vmcs=0x2b plain=0x2b     <- VMPTRLD
```

### 3. Guest TR left null while claiming a busy TSS  (InvalidGuestState)

OVMF never loads a TSS, so `AsmReadTr()` returns 0 and the descriptor at
`GDTR+0` is the null descriptor.  The old code derived the guest TR from that
state and then set `TR_ACCESS_RIGHTS = 0x8B` (usable, busy 64-bit TSS) - a null
selector with usable access rights, which fails the VM-entry guest-state checks
(`VM-entry failure: basic=33 (InvalidGuestState) instr_error=0xC`).

The hypervisor already builds its own GDT with a proper busy-TSS descriptor at
selector `0x18`, and the guest GDTR points at that GDT, so TR is now taken from
the host block: selector `0x18`, base = the hypervisor TSS, limit `0x67`,
AR `0x8B`.

## Result

```
[Sse42Hv] S3 ARMED: dispatch hook registered at 0x3FDFA41C, park page 0xF000, 1 CPU(s)
[Sse42Hv] guest CPUID exit OK: ecx=0x80B8E39D (SSE4.1|SSE4.2|POPCNT|x2APIC|HYPERVISOR set, VMX/MOVBE hidden)
[Sse42Hv] guest CPUID hypervisor leaf OK
[Sse42Hv] guest CRC32B OK / POPCNT OK / PCMPEQQ OK / PMULLD OK
[Sse42Hv] guest PEXTRD+PINSRD OK / MOVBE OK / XGETBV OK / RDRAND OK
[Sse42Hv] guest PM1a_CNT I/O exit OK
[Sse42Hv] guest S3 probe skipped: S3 ARMED
[Sse42Hv] === GUEST SELF-TEST PASSED: 12 passed, 0 failed ===
```

That covers VMXON, VMCS setup, VMLAUNCH, `#UD` -> emulate -> `VMRESUME`, CPUID
virtualization (including the new x2APIC bit), and the I/O bitmap exit - all
observed from code running in VMX non-root.

## Notes for the next step

* One test expectation was stale, not the hypervisor: the guest CPUID check
  required MOVBE to be visible, but the driver deliberately hides
  MOVBE/AES/PCLMUL/XSAVE as a safety net.  Updated to require
  SSE4.1|SSE4.2|POPCNT|x2APIC|HYPERVISOR and MOVBE hidden.
* The EFER readback that looked wrong (`0x3F601000`) was my own instrumentation
  reusing a variable: Bochs rejects `GUEST_IA32_EFER` unless the EFER control is
  set, so the read failed and the buffer kept the previous field's value.  The
  local EFER (0xD00) and the live MSR agree.
* `PcdSse42HvDeferVmxonToExitBootServices` is currently FALSE so the rig enters
  VMX at driver entry.  Production keeps it TRUE (VMXON at ExitBootServices).
* `VmxHostVaToPa()` (page-table walk) was added while chasing VMXON; it is
  correct and worth keeping for the VMXON/VMCS physical addresses.
