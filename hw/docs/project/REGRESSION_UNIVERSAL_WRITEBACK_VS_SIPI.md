# The universal write-back broke the SIPI launch - found by the second review, fixed

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


## The finding

`SipiEmulateAndLaunch` programmed the AP's launch state directly into the VMCS:

```c
EFI_ERROR (VmxWrite (VMCS_GUEST_RIP,     (UINTN)S.Eip))           ||   // Sipi.c:5363
EFI_ERROR (VmxWrite (VMCS_GUEST_RSP,     (UINTN)S.Esp))           ||   // Sipi.c:5364
EFI_ERROR (VmxWrite (VMCS_GUEST_RFLAGS,  (UINTN)(S.Flags | BIT1)))     // Sipi.c:5412
```

...and never touched `gGuestCurrent->Orig{Rip,Rsp,Rflags}`.  With the new
single write-back point at the end of the dispatcher - which writes
RIP/RFLAGS/RSP from the shadow on *every* `ExitActionResume` - the SIPI path
returns Resume and the write-back immediately overwrites the AP's fresh
real-mode/protected-mode launch state with the stale values the AP's shadow
still held from before the INIT.  The AP would have resumed somewhere else
entirely, and only on real hardware or under a guest that actually sends
INIT-SIPI (which is why the rig never showed it).

The review that caught this was right, and the mechanism is exactly as
described: the write-back is only sound if the shadow is authoritative.

## The fix

`SipiEmulateAndLaunch` now syncs the shadow before returning:

```c
gGuestCurrent->OrigRip    = (UINTN)S.Eip;
gGuestCurrent->OrigRsp    = (UINTN)S.Esp;
gGuestCurrent->OrigRflags = (UINTN)(S.Flags | BIT1);
```

with a comment stating the invariant: the shadow is the single source of truth
for those three fields, so any handler that programs them from elsewhere must
copy its values into the shadow before returning Resume.

## Audit of every other write (is anything else affected?)

Every `VmxWrite (VMCS_GUEST_{RIP,RSP,RFLAGS})` in the tree, classified by where
its value comes from:

| file | writes | source | verdict |
|---|---|---|---|
| VmxExit.c | 38 sites | `gGuestCurrent->Orig*` in every case | consistent - the write-back is a no-op for them |
| Sipi.c | 3 sites | `S.*` | **was broken, now synced** |
| Vmx.c:811-813 | 3 sites | parameters of `VmxSetupVmcsGuest` | initial launch setup, not a dispatcher resume - the write-back never runs there |

No other handler writes these fields from a non-shadow source, so the SIPI path
was the only casualty.

## Verified after the fix

Driver rebuilt (151,104 bytes) and re-run in the rig:

* KAT harness: no failure, no "refusing to launch";
* APs launch into non-root, BSP launches;
* kernel `StartImage` reached;
* the pre-existing failure (exit reason 10 -> 2, the jump to
  0xFFFFFFFF...D869) is unchanged, i.e. this fix neither caused nor cured it.

## Lesson worth keeping

The single write-back removed a class of bug (handlers forgetting the VMWRITE)
and introduced an invariant that has to be honoured.  The invariant is now
documented at the write-back site and at the one handler that has to obey it
explicitly.  Any future handler that programs guest RIP/RSP/RFLAGS from
anywhere but the shadow must do the same.
