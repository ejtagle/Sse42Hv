# The guest kernel triple-faults even with NO hypervisor

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The observation

With asserts disabled (`PcdDebugPropertyMask = 0x08`, your suggestion's spirit -
keep DEBUG printing, drop the ASSERT halts) the stub no longer stops at its
failed `SetVirtualAddressMap`.  It continues into the kernel.  The baseline run
(kernel only, `hv_size = 0`) then shows:

```
[SELFTEST] kernel StartImage (does not return if the kernel boots)
[SELFTEST] kernel StartImage (does not return if the kernel boots)
... 8 times ...
```

`StartImage` never returns, and the line repeats because the **machine rebooted**
eight times: the kernel triple-faulted, Bochs reset, the firmware booted, the
loader ran again, and so on.  No hypervisor was involved at any point.

## What this means (it reframes a lot)

1. The `VM-entry failed; previous exit reason 10, this one 2` we chased under the
   hypervisor is our dispatcher faithfully reporting **the guest's own triple
   fault**.  It is not (necessarily) a hypervisor defect.
2. On this platform the kernels themselves do not run natively.  The most likely
   reason is exactly your earlier hypothesis: these images are built for
   **x86-64-v2** (SSE4.2/POPCNT baseline), and the emulated Penryn has neither.
   Natively that is an immediate `#UD` -> triple fault, which is what we see.
3. That is precisely the problem this hypervisor exists to solve: advertise and
   emulate SSE4.2/POPCNT.  And under the hypervisor the runs show **no
   `#UD on unhandled insn`** - every instruction the kernel executed was trapped
   and emulated successfully.  So the emulation is keeping up; the guest still
   dies, and the reason is now a real question rather than "the rig can't boot".

## So the two configurations now tell different stories

| configuration | what happens |
|---|---|
| no hypervisor (Penryn natively) | kernel `#UD`s immediately -> triple fault -> reboot loop.  Expected for a v2-built kernel. |
| with hypervisor | CPUID advertises SSE4.1/4.2/POPCNT, instructions are emulated, no unhandled-insn ever logged - and the guest *still* triple-faults after ~1500 exits. |

The second row is the thing to chase, and the first row is no longer evidence
against it.

## Useful side effects of this turn

* **Serial console in OVMF** (`SerialDxe` added): `ConOut` now includes a serial
  terminal, so future guest output will actually be visible.
* **Assertions disabled, printing kept**: firmware ASSERTs no longer halt; they
  become log lines.  This is what let the stub continue into the kernel and
  revealed the reboot loop.
* The rig now reboots cleanly (the PEI MTRR assert is gone with asserts off).

## Next experiments, now meaningful again

1. **Capture the guest's own output**: with `ConOut` on serial and a bzImage that
   honours `earlycon`, look for kernel messages between `StartImage` and the
   reset.  The current baseline dies too fast to print, so this needs the
   hypervisor run (where the kernel executes 1500+ exits) plus a longer capture.
2. **Find the faulting instruction under the hypervisor**: enable `DEBUG_VERBOSE`
   and log every #UD emulation with the opcode bytes; the last one before the
   triple fault names the instruction that the kernel cannot survive.
3. Keep the baseline as a control: a v2 kernel *must* fail natively here, so any
   baseline "failure" is expected and only the hypervisor run is diagnostic.
