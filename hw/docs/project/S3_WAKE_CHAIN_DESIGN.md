# S3 wake chaining for `Sse42HvDxe` on firmware without a PI S3 stack

> **Historical record.** This document records the state of the project as of 2026-12-06 and is not a description of the current state.  For the current state see `README.md` (project status), `docs/CAPABILITIES.md` and `docs/CI.md`.


**Design only.** No code was written or changed for this document; no machine was run.
Everything below is derived from the sources in this workspace plus the pre-built
`vmlinux` / `System.map` in `C:\Users\ejtagle\Downloads`.

---

## 0. Evidence legend, scope, and the OS-agnostic mandate

Every claim about code carries a `file:line` citation. Because two of the three
sources of truth are binaries, three kinds of statement are used and labelled:

| Label | Meaning |
|---|---|
| **[src]** | Established by reading source in the workspace. |
| **[bin]** | Established by disassembling/reading the pre-built `vmlinux` (symbol addresses from `C:\Users\ejtagle\Downloads\System.map`, byte layout from the ELF section headers of `C:\Users\ejtagle\Downloads\vmlinux`). The kernel source for that function is **absent** from `tmp\lk`, so the binary is the only evidence. |
| **[inf]** | Inference from the above plus the ACPI specification / x86 architecture; not verified in this workspace. |
| **[unver]** | Could not be verified here; explicitly listed in §9 so it is not mistaken for fact. |

**Scope.** The deliverable is a *mechanism*, not Linux support. Per the project
requirement it must work for the Windows kernel too, so:

> **Design rule (binding):** the mechanism may depend only on (a) the ACPI FACS
> fields `FirmwareWakingVector`, `XFirmwareWakingVector`, `facs->length`,
> `facs->version`, `facs->flags`/`ospm_flags`; (b) the FADT FACS pointer; (c) the
> `PM1a_CNT` / `SLP_TYP` / `SLP_EN` sleep protocol; (d) the ACPI S3 context as the
> OS itself saves and restores it; (e) plain x86 real-mode/IVT conventions. It
> must **not** depend on any OS-internal structure, buffer, symbol or layout.

Linux 6.10.14 is used in §2 only as a *test vehicle* and as a source of concrete
values (which field is written, with what width, in what order). §6 states exactly
which parts of the design are OS-agnostic, which are Windows-specific, and what
had to be rejected because it was Linux-specific.

### 0.1 Verdict on the five proposed steps

| # | Proposed step | Verdict |
|---|---|---|
| 1 | OS writes its wake entry into the FACS before `SLP_EN` | **Confirmed for the test vehicle** [bin], and it is the ACPI contract [inf]. But the field written is the **32-bit** one, and Linux **zeroes** `XFirmwareWakingVector` — the 64-bit path is not exercised by this vehicle. |
| 2 | Driver already traps `PM1a_CNT` and already reads the FACS | **Half true.** The trap exists [src], but the FACS read exists only in the *test-only* `S3TestTriggerS3` [src]; there is no cached FACS address in the context and no FACS **writer** anywhere in the driver. Both must be added. |
| 3 | At the trap: read/save OS vector, replace with our own real-mode stub, then sleep | **Sound, with one rig-specific addition**: on the Bochs rig the emulated chipset *does not read the FACS at all* — the wake vector is latched from rig-private I/O ports `0x4FA..0x4FD` [src]. The trap must write **both** the FACS and those ports, or the rig will cold-reset. |
| 4 | Stub re-establishes 64-bit state, VMXON/VMLAUNCH, enters the OS vector as a guest | **Feasible with parts that already exist** (real-mode→long-mode trampoline, real-mode VMXON/VMLAUNCH stub, VMCS guest builders) — but **not** by reusing `AsmVmxLaunchTrampoline`, which captures *our* current environment as the guest state [src]. The stub needs an explicit guest-state build. |
| 5 | Existing VM86 machinery handles the OS's real→protected→long transitions | **Mostly, but there is a policy gap.** The existing leave-VM86 path restores a *snapshot of our own long-mode state* (`VmxLeaveVm86RealMode`) [src]; the OS wake code must instead **continue forward** in 32-bit protected mode. A third guest mode ("wake guest") with a forward-continuation policy is required. See §5.6 and finding F4. |

---

## 1. The contract: what may be relied on (standards only)

### 1.1 FACS layout (authoritative, from the kernel's own ACPI header)

`tmp\lk\linux-6.10.14\include\acpi\actbl.h:162-174` — `struct acpi_table_facs`
(ACPI 6.x, packed):

| Offset | Size | Field | Notes |
|---|---|---|---|
| `0x00` | 4 | `signature` = `"FACS"` | |
| `0x04` | 4 | `length` | structure length; used to decide whether the 64-bit field exists |
| `0x08` | 4 | `hardware_signature` | S4BIOS; the kernel compares it after hibernation (`sleep.c:185-200`) |
| **`0x0C`** | **4** | **`firmware_waking_vector`** | *"32-bit physical address of the Firmware Waking Vector"* (`actbl.h:166`) |
| `0x10` | 4 | `global_lock` | |
| `0x14` | 4 | `flags` | bit0 `ACPI_FACS_S4_BIOS_PRESENT`, **bit1 `ACPI_FACS_64BIT_WAKE`** (`actbl.h:183-184`) |
| **`0x18`** | **8** | **`xfirmware_waking_vector`** | *"64-bit version of the Firmware Waking Vector (ACPI 2.0+)"* (`actbl.h:169`) |
| `0x20` | 1 | `version` | 0 = ACPI 1.0 (32-bit only); ≥1 = ACPI 2.0+ (64-bit field valid) |
| `0x21` | 3 | reserved | |
| `0x24` | 4 | `ospm_flags` | bit0 `ACPI_FACS_64BIT_ENVIRONMENT` — *set by OSPM* to demand a 64-bit wake environment (`actbl.h:186-188`) |
| `0x28` | 24 | reserved | |

There is **no checksum** in the FACS — unlike every other ACPI table. Our writes
therefore need no fix-up pass (contrast `AcpiSleep.c:420-441`, which exists only
because the DSDT/SSDT *do* have checksums).

### 1.2 Where the FACS pointer lives (FADT), and the driver's existing offsets

`actbl.h:199-256`, with `sizeof(struct acpi_table_header) == 36 (0x24)`:

| FADT offset | Field | Note |
|---|---|---|
| `0x24` | `facs` (u32) | 32-bit FACS physical address — the one the driver already reads (`S3Resume.c:1388`) |
| `0x40` | `pm1a_control_block` (u32) | the port the driver traps (`AcpiSleep.c:84-85`, `S3Resume.c:1405`) |
| `0x84` | `Xfacs` (u64) | 64-bit FACS address — read first by the driver (`S3Resume.c:1386`) |
| `0x8C` | `Xdsdt` | |

The driver's hard-coded offsets are therefore **correct** against the ACPI layout
(0x24/0x40/0x84 all match `actbl.h`), and the FACS offsets it uses (12 and 24) are
`0x0C` and `0x18` — also correct. This is worth stating because those offsets are
byte arithmetic with no header (`AcpiSleep.c:66-85` explains why).

### 1.3 What each vector means for the platform (the part we code against)

* **32-bit `FirmwareWakingVector`** — a physical address below 1 MiB, entered in
  **16-bit real mode** with `CS = vector >> 4`, `IP = vector & 0xF`. This is the
  only wake path that a legacy BIOS boot can use. Confirmed *in the emulator*:
  `edkenv\Bochs\bochs\cpu\init.cc:1040-1056` implements exactly
  `prev_rip = RIP = (wv & 0x0F)`, `parse_selector((Bit16u)(wv >> 4))`,
  `CS.base = wv & 0xFFFF0`, `limit = 0xFFFF`, `D=0`, `L=0`.
  Because `CS` is 16 bits, **any address reaching the 32-bit field must be
  < 1 MiB** (this constrains our stub, §5.1).
* **64-bit `XFirmwareWakingVector`** — a physical address entered in a 64-bit
  environment. It exists only if `facs->length > 32 && facs->version >= 1`
  (that is the exact test the kernel compiles in — see §2.2), and the platform is
  asked for a 64-bit wake by `facs->flags` bit 1 / `ospm_flags` bit 0
  (`actbl.h:184,188`). **[inf]** The precise entry state (paging? stack? GDTR?)
  is *not* specified tightly enough to be safe; §6.4 lists this as the main
  Windows-side unknown.
* **Both zero** — the platform has nothing to jump to; the machine behaves as a
  cold reset. The rig says so in as many words:
  `edkenv\Bochs\bochs\iodev\acpi.cc:500-502`
  *"ACPI: no firmware waking vector reported - S3 behaves as a cold reset"*.

### 1.4 The sleep protocol and what the trap sees

The OS writes `SLP_TYP` into `PM1a_CNT` and then writes the same value with
`SLP_EN` (bit 13) set. The hypervisor already decodes exactly this
(`VmxExit.c:4827-4831`: `SlpTypField = (Value16 >> 10) & 7`, `SLP_EN = BIT13`).

Consequence for the design: at the moment of the intercepting write, the
`SLP_TYP` bits are **already programmed** by the previous (non-`SLP_EN`) write,
which the hypervisor forwarded to real hardware (`VmxExit.c:4902-4916`). We
therefore never need to synthesise the `SLP_TYP` write ourselves; we only need to
issue the final `OUT` — which is what `S3PerformArmedSleep` does today
(`S3Resume.c:1299`).

---

## 2. The test vehicle: Linux 6.10.14's S3 wake path, precisely

Config (established): `C:\Users\ejtagle\Downloads\config-lifeboat-linux-6.10.14`
has `CONFIG_X86_64=y`, `CONFIG_SMP=y`, `CONFIG_SUSPEND=y`,
`CONFIG_HIBERNATION=y`, `CONFIG_ACPI_SLEEP=y`, `CONFIG_X86_5LEVEL=y`,
`CONFIG_RANDOMIZE_BASE=y`, `CONFIG_PHYSICAL_ALIGN=0x200000`,
`# CONFIG_KASAN is not set`.

> **Warning for the reader:** the source tree under `tmp\lk\linux-6.10.14` is
> *partial*. `arch/x86/kernel/acpi/*`, `arch/x86/realmode/*` and
> `include/acpi/actbl.h` are present, but **`drivers/acpi/sleep.c` and the whole
> of `drivers/acpi/acpica/*` are absent**. Everything about `acpi_suspend_enter`,
> `acpi_pm_prepare` and `acpi_set_firmware_waking_vector` below is therefore
> **[bin]**, not [src]. Where the two could disagree, the binary wins.

### 2.1 Where the wake vector's value comes from

```
acpi_get_wakeup_address()                     arch/x86/kernel/acpi/sleep.c:37-40   [src]
    return (unsigned long)(real_mode_header->wakeup_start);
```

`real_mode_header` is the header of the pre-copied real-mode blob
(`arch/x86/include/asm/realmode.h:18-41`: `u32 wakeup_start; u32 wakeup_header;`
— `wakeup_start` is a **u32 physical address**). The blob itself is assembled by
`arch/x86/realmode/rm/header.S:17-40` and `.../wakeup_asm.S`.

So the OS's published wake entry is `wakeup_start`, a **16-bit real-mode entry
point inside the realmode blob**, and the value written to the FACS is that
physical address (`arch/x86/include/asm/realmode.h:33`; corroborated by
`arch/x86/kernel/tboot.c:210-211`, which copies the same field into the tboot
structure as `kernel_s3_resume_vector`).

### 2.2 Who writes the FACS, with which width, in what order

**[bin]** `acpi_set_firmware_waking_vector` at `0xffffffff815f6350`
(`System.map`), disassembled:

```
movq  acpi_gbl_FACS(%rip),%rax      ; if (acpi_gbl_FACS == NULL) return;
testq %rax,%rax ; je  ret
cmpl  $0x20,0x4(%rax)               ; facs->length
movl  %edi,0xc(%rax)                ; firmware_waking_vector = arg0   (ALWAYS)
jbe   ret                           ; if (length <= 32) done
cmpb  $0x0,0x20(%rax)               ; facs->version
je    clear64                       ; if (version == 0) -> xfirmware = 0
movq  %rsi,0x18(%rax)               ; else xfirmware_waking_vector = arg1
... clear64: movq $0x0,0x18(%rax)
```

Three facts fall out, all of them load-bearing for this design:

1. The 32-bit field at **`FACS+0x0C`** is written **unconditionally**.
2. The 64-bit field at **`FACS+0x18`** is written **only** when
   `length > 32 && version >= 1`; otherwise it is explicitly **zeroed**.
3. The caller supplies the 64-bit argument. In this image **the callers pass 0**:

   ```
   acpi_pm_prepare          @ 0xffffffff815c7c10                       [bin]
     if (acpi_target_sleep_state != 3) goto common;
     rax = acpi_get_wakeup_address();
     if (!rax) { acpi_target_sleep_state = 0; return -EFAULT; }
     edi = (u32)rax ; esi = 0 ;
     call acpi_set_firmware_waking_vector
     jmp common  ; -> acpi_sleep_prepare.part.0 (printk, enable wakeup devs, _PTS)
   ```

   `acpi_suspend_begin_old` (`0xffffffff815c8010`) has the identical sequence and
   is only selected when `old_suspend_ordering` is set — see the ops tables below.
   `acpi_pm_finish.cold` (`0xffffffff81d53ce2`) calls the same function with
   `(0,0)` **after** `acpi_leave_sleep_state`, i.e. the OS clears both vectors on
   the resume side.

**[bin]** Which ops are registered by default —
`acpi_sleep_init` at `0xffffffff830137c0`:
`suspend_set_ops(&acpi_suspend_ops /*0xffffffff82071ee0*/)` when
`old_suspend_ordering == 0` (`System.map`: `old_suspend_ordering` @
`0xffffffff849c9e9e`, BSS → 0 unless a DMI quirk fires), else
`&acpi_suspend_ops_old /*0xffffffff82071e80*/`.

Reading the two `platform_suspend_ops` structs out of `.rodata`:

| field | `acpi_suspend_ops` (default) | `acpi_suspend_ops_old` |
|---|---|---|
| `valid` | `acpi_suspend_state_valid` | same |
| `begin` | `acpi_suspend_begin` (`0xffffffff815c7f70`) | `acpi_suspend_begin_old` |
| `prepare_late` | **`acpi_pm_prepare`** | `acpi_pm_pre_suspend` |
| `enter` | `acpi_suspend_enter` | same |
| `wake` | `acpi_pm_finish` | same |

**So on this rig the FACS vector is programmed in `.prepare_late`, by
`acpi_pm_prepare`, only when `acpi_target_sleep_state == 3`.** Ordering relative
to the sleep is therefore: `prepare_late` (FACS written) → `acpi_suspend_enter` →
`acpi_suspend_lowlevel()` (indirect call at `0x815c7d75`) →
`x86_acpi_suspend_lowlevel` → `do_suspend_lowlevel` → `x86_acpi_enter_sleep_state(3)`
→ `acpi_enter_sleep_state` → the `PM1a_CNT` write. The vector is in place
**before** `SLP_EN`. `acpi_suspend_enter`'s own S3 branch is
`if (acpi_state == 3) { if (!acpi_suspend_lowlevel) return -ENOSYS; if (call()==0)
goto .cold /* printk "waking up", set pm_suspend_global_flags */ }` — i.e. the
`.cold` block is the *post-wake* path, not an error path.

### 2.3 The wake entry's own code path (what our VM86 guest will execute)

This part **is** in the tree and is the best documented contract we have — treat
it as the *specimen*, not as the contract (§6 explains why).

1. `wakeup_start` — `arch/x86/realmode/rm/wakeup_asm.S:40-138` — **16-bit real
   mode**, entered at `CS.base = vector & ~0xF`, `IP = vector & 0xF`:
   `cli; cld;` then `LJMPW_RM(3f)`; builds a *big-real-mode* GDT
   (`wakeup_gdt`, lines 156-168: 16-bit code/data with limit 0xFFFF and `G=1`
   → 4 GiB), enters PM to reload `DS/ES/SS/FS/GS`, returns to real mode, sets
   `SS = CS`, `ESP = rm_stack_end`, `LIDT` to a 0/0xFFFF table, `pushl $0/popfl`
   (**clears EFLAGS, including IF**), checks `wakeup_header.signature ==
   0x51ee1111` and `end_signature`, then `calll main`.
2. `main` — `arch/x86/realmode/rm/wakemain.c:67-87`: dies unless
   `wakeup_header.real_magic == 0x12345678`; optional `s3_bios` / `s3_mode` /
   `s3_beep`.
3. back in `wakeup_start`: restores `MISC_ENABLE` if flagged, then for 64-bit
   kernels `jmp trampoline_start` (line 136).
4. `trampoline_start` — `arch/x86/realmode/rm/trampoline_64.S:61-101`: `cli;
   wbinvd`, real-mode stack, `verify_cpu`, `lgdtl tr_gdt`, `CR0 = CR0_STATE &
   ~PG`, `ljmpl $__KERNEL32_CS, $pa_startup_32`.
5. `startup_32` — same file, 126-191: `CR4 = tr_cr4` (PAE), `CR3 =
   pa_trampoline_pgd`, `EFER = tr_efer`, `CR0 = CR0_STATE` (paging on → LMA),
   `ljmpl $__KERNEL_CS, $pa_startup_64`.
6. `startup_64` — same file, 209-212: `jmpq *tr_start(%rip)`, where
   `tr_start` was set to `initial_code` = `wakeup_long64`
   (`arch/x86/kernel/acpi/sleep.c:139`).
7. `wakeup_long64` — `arch/x86/kernel/acpi/wakeup_64.S:19-46`: checks
   `saved_magic == 0x123456789abcdef0` (set at `sleep.c:140`), loads
   `SS/DS/ES/FS/GS = __KERNEL_DS`, `rsp = saved_rsp`, `rbx/rdi/rsi/rbp` from
   `saved_*`, then `jmp *saved_rip` → `.Lresume_point`
   (`wakeup_64.S:89-130`), which restores `CR4, CR3, CR2, CR0`, `RFLAGS`, all GPRs
   and jumps to `restore_processor_state`.

**State the entry expects on arrival** (32-bit path):
`CR0.PE=0`, `CR0.PG=0`, `EFLAGS.IF=0`, a 16-bit `CS` whose base is the vector's
page, `DS/ES/SS` arbitrary-but-repairable (the entry explicitly repairs them),
`A20` on, the low 1 MiB identity-mapped, and **its own data structures intact in
RAM** (the realmode blob, `wakeup_header`, and the kernel's static
`saved_context`/`saved_*` variables — all in preserved RAM).

Nothing in that list is Linux-specific in *kind*: every OS's real-mode wake entry
expects "reset-like real mode, low memory identity-mapped, interrupts off, my own
state intact" — which is what the ACPI 32-bit contract is for.

### 2.4 The ACPI S3 context on this vehicle

* Saved by the OS: `do_suspend_lowlevel` (`wakeup_64.S:48-86`) fills
  `saved_context` (`CR0/CR2/CR3/CR4`), `pt_regs_*`, and `saved_rip = .Lresume_point`,
  `saved_rsp`, `saved_rbp/bx/di/si`; `x86_acpi_suspend_lowlevel`
  (`sleep.c:93-107`) additionally stores `pmode_cr0`, `pmode_cr4`,
  `pmode_behavior`, `MISC_ENABLE`, `real_magic = 0x12345678`.
* Where: ordinary kernel `.data` (`saved_magic` @ `0xffffffff8283af30`,
  `initial_code` @ `0xffffffff82a70b68` — `System.map`), i.e. **preserved RAM**.
* What it needs back from the platform: only that RAM survive and that control
  arrive at `wakeup_start` in the mode of §2.3. It rebuilds everything else
  itself (`trampoline_pgd`, `tr_gdt`, CR3/CR4/EFER/CR0, then the kernel CR3 from
  `saved_context`).
* `acpi_get_wakeup_address` returns 0 if the blob is not set up; `acpi_pm_prepare`
  then *aborts the suspend* with `-EFAULT` and `acpi_target_sleep_state = 0`
  [bin]. Our design must tolerate "the OS decided not to publish a vector": in
  that case there is nothing to chain to (§6.5).

### 2.5 What could not be verified from the tree

`drivers/acpi/sleep.c` and `drivers/acpi/acpica/*` are absent, so:
the source of `acpi_pm_prepare`, `acpi_pm_finish`, `acpi_suspend_enter`,
`acpi_set_firmware_waking_vector`; the `_PTS`/`_WAK` call sites; the exact
NVS save/restore ordering (`suspend_nvs_save` is called from
`acpi_pm_pre_suspend` (`0xffffffff815c7be0`) [bin]; in the default ordering the
call site is not in the disassembled window, so **[unver]** — see risk R6).

---

## 3. FACS mechanics for the driver

### 3.1 What the driver has today

* FADT discovery: `S3FindFadt` (`S3Resume.c:1319-1365`) walks
  `gST->ConfigurationTable` → `gEfiAcpi20TableGuid` → XSDT/RSDT → `"FACP"`.
  A second, independent FADT walker exists in `Sse42HvAcpiScanAndPatch`
  (`AcpiSleep.c:658-679`) and a third table locator in
  `AcpiLocateTable` (`MadtX2Apic.c:291-324`). All three are ReadyToBoot-time code
  paths; none is safe to call from the S3-entry path (see 3.4).
* FACS read: only in `S3TestTriggerS3` (`S3Resume.c:1386-1395`):
  `X_FIRMWARE_CTRL` (`FADT+0x84`) first, else `FIRMWARE_CTRL` (`FADT+0x24`);
  then `FACS+12`, else `FACS+24` — and reported as
  `"[Sse42Hv] S3 test: FADT=%p FACS=0x%lx waking=0x%x ..."` (`S3Resume.c:1412-1414`),
  which is the log line quoted in the brief and in
  `docs\S3_TRIGGER_AND_GUEST_STATE.md:20`.
* **There is no FACS writer and no cached FACS address anywhere.** The context
  struct (`Internal.h:227-252`) has the PM1a port, the SLP_TYP values, `S3Armed`,
  and the park bookkeeping — nothing about the FACS.

### 3.2 Exact writes the design needs

All of these happen **in `S3PerformArmedSleep`, on the SLP_EN trap**, with no
UEFI services available:

| Field | Write | Gate |
|---|---|---|
| `FACS+0x0C` | our stub's physical address (must be < 1 MiB) | always |
| `FACS+0x18` | `0` — force the platform onto the 32-bit path | only if `length > 32 && version >= 1` (mirror the kernel's test exactly, §2.2) |
| `0x4FA..0x4FD` | the same 32-bit address, one byte per port | Bochs rig only (§3.5) |

Read-before-write, into the wake block (§4.5): `FACS+0x0C` and
`FACS+0x18` (the OS's values), `FACS+0x04` (length), `FACS+0x20` (version),
`FACS+0x14` (flags). No restore is needed on the success path: if the platform
really suspends, the OS's own resume code rewrites/clears the field
(`acpi_pm_finish` calls `acpi_set_firmware_waking_vector(0,0)` [bin] for Linux;
Windows does the equivalent [inf]). If the sleep *fails* (`S3PerformArmedSleep`
returns), the driver halts rather than continuing (`S3Resume.c:1301-1308`), so a
stale stub vector can never be left behind for a later, un-chained sleep.

### 3.3 FACS write ordering relative to everything else

The vector must be visible to the platform **before** the final `OUT`, and our own
copy of it must be readable by the stub **after** the reset. Those are two
different storages, and this is the single most important design correction to
the proposal:

> **Finding F1 — the FACS is a handoff to the platform, not our storage.**
> The FACS normally lives in ACPI NVS, which the OS *saves and restores across
> S3* (Linux: `suspend_nvs_save`/`suspend_nvs_restore`, both present in the image
> — `0xffffffff81d53a60` and called at `0x815c7d06` [bin]). A post-wake NVS
> restore can therefore *overwrite the FACS after our stub has started*. The stub
> must never re-read the FACS to find the OS vector; it must take it from the
> wake block in reserved memory (§4.5).

### 3.4 Timing constraint that forces a new context field

`S3PerformArmedSleep` runs after `ExitBootServices` from the **relocated image**
(`S3Resume.c:1184-1189`). `gST->ConfigurationTable` and `gBS` are not usable
there, so the FACS physical address, its `length`/`version`, and the stub's
physical address must all be **cached at ReadyToBoot** (the existing
`Sse42HvReadyToBootCallback`, `DxeMain.c:1463-1519`, is the natural place) and
published into `gVmxContext[]` / the wake block, exactly like `Pm1aCntPort` and
the SLP_TYP values are today (`AcpiSleep.c:521-540`, `VmxHost.c:1240-1326`
`VmxHostSyncState`).

### 3.5 The rig does not read the FACS (this is the gating detail)

`edkenv\Bochs\bochs\iodev\acpi.cc:483-511` — the whole S3 handling of this Bochs
build:

```
case 0x04:                                  // PM1_CNT
  if (value & SUS_EN) {
    sus_typ = (value >> 10) & 7;
    case 1:                                 // S3
      BX_INFO("ACPI control: suspend to ram");
      if (bx_s3_wake_vector != 0) BX_INFO("... will start at ... 0x%08x");
      else BX_INFO("ACPI: no firmware waking vector reported - S3 behaves as a cold reset");
      s.pmsts |= (RSM_STS | PWRBTN_STS);
      DEV_cmos_set_reg(0xF, 0xFE);
      bx_pc_system.Reset(BX_RESET_HARDWARE);
```

and `bx_s3_wake_vector` is written **only** by the rig's private port hook:

```
edkenv\Bochs\bochs\iodev\keyboard.cc:112-117
  if ((addr >= 0x4FA) && (addr <= 0x4FD)) { shift = (addr-0x4FA)*8;
      bx_s3_wake_vector = (bx_s3_wake_vector & ~(0xFFu<<shift)) | ((value&0xFF)<<shift); }
```

then consumed at CPU reset (`cpu/init.cc:1040-1056`, quoted in §1.3). This is the
same interface `S3TestTriggerS3` already uses (`S3Resume.c:1426-1429`) — and it is
why that test saw `waking=0x0` and still woke at the reset vector
(`docs\S3_TRIGGER_STATUS.md:33-35`).

**Consequences.**

1. On the rig, "the firmware jumps to the FACS waking vector" is only true if the
   driver *tells the emulator* the vector. The stub address must be written to
   `0x4FA..0x4FD` as well as into the FACS. This port write is **emulator
   scaffolding, not part of the production design**, and must be gated by the
   same PCD that gates the rest of the test rig (`PcdSse42HvTestTriggerS3`-style),
   never enabled on real firmware.
2. On real firmware the FACS write is the whole handoff — but **which** legacy
   firmware code reads it is **[unver]**: there is no SeaBIOS source in this
   workspace, so the claim "SeaBIOS re-inits and jumps to the FACS waking vector"
   cannot be checked here. It is consistent with the ACPI spec and with
   `docs\S3_TRIGGER_AND_GUEST_STATE.md`, but it is an assumption of the brief.
3. `Clover` is a *previous* owner of the same field and shows the chain-of-custody
   pattern: `clover_master\...\rEFIt_UEFI\Platform\LegacyBoot.c:689-704` copies a
   stub to `0x7F00`, sets `Facs->FirmwareWakingVector = 0x7F00`, then
   `ResetSystem(EfiResetWarm)`. Whoever wants to own the wake path overwrites the
   field last.

---

## 4. Where in the driver the interception belongs

### 4.1 The trap site (unchanged), and the two policy branches

`HandleIoInstruction` (`VmxExit.c:4712`) decodes the exit qualification
(`4738-4758`), resolves the trapped port (`4810`), and for an OUT to `PM1a_CNT`
(`4816`) computes `IsS3`/`IsS5` (`4827-4831`). Then:

* `IsS3 && Ctx->S3Armed` → `S3PerformArmedSleep (Pm1aPort, Value16)` (`4833-4850`).
* `IsS3 && !Ctx->S3Armed` → **drop the write, advance RIP, resume** (`4852-4870`).
  This is the safe "refuse" path and it is what runs on the legacy rig today,
  because arming requires the PI S3 save-state protocol (`S3Resume.c:721-734`).

The design adds a **third arming mode** rather than changing these branches:

| Mode | `S3Armed` | Wake route | Where |
|---|---|---|---|
| PI (OVMF) | TRUE | boot-script DISPATCH → `S3VmxReArm` | exists (`S3Resume.c:901-911`, `948-1152`) |
| **Vector chain (new)** | TRUE + `S3WakeChain` flag | FACS vector → our stub → VMXON/VMLAUNCH | this document |
| Unarmed | FALSE | S3 refused | exists (`4852-4870`) |

`S3ResumeInit` must therefore succeed on Clover in the new mode: it currently
returns early when `gEfiS3SaveStateProtocolGuid` is missing
(`S3Resume.c:721-734`), and its park-VMCS build is already skipped when VMXON has
not run yet (`S3Resume.c:794-798`). In the new mode the protocol lookup becomes
optional, the dispatch registration is skipped, and the arming condition becomes
"wake block + stub published and FACS cached".

### 4.2 `S3PerformArmedSleep` — the exact function, and what it has to work with

`S3Resume.c:1191-1309`. Current steps: park APs with INIT (+SIPI fallback)
`1217-1278`; `AsmVmxoff()` and clear `CR4.VMXE` `1285-1289`; real `OUT`
`1299`; `CpuDeadLoop()` if it returns `1301-1308`.

State available at that point (all `[src]`):

* `gVmxContext[0]` and per-CPU peers: `VmxOn`, `VmxonRegionPhys`, `VmcsPhys`,
  `HostStack`/`HostStackTop` (`Internal.h:196-204`), `S3NumCpus`, `ApicId`,
  `ParkVmcsPhys`, `ParkSlotAddr`, `ParkFlagAddr` (`Internal.h:241-252`),
  `Pm1aCntPort`, `S3SlpTyp`, `S5SlpTyp` (`Internal.h:227-239`).
* `gVmxHostBlock` (`Internal.h:850-874`): `Pml4Phys`, `Pdpt32Phys`,
  `GuestGdt`/`GuestGdtLimit`, `Tss`, `GuestTrSelector`, `Idt`/`IdtLimit`.
* Raw hardware only: port I/O (`IoWrite16`), `CR0/CR3/CR4` accessors, MSRs,
  local-APIC MMIO. **No UEFI boot services, no `gST` table walk, no allocator.**

**New work item in this function (in this order):**

```
1. read FACS+0x0C / +0x18 / +0x04 / +0x20 / +0x14        (cached PA, §3.4)
2. decide: is there an OS vector we can service?        (§6.5 refusal rules)
   - 32-bit vector == 0 and 64-bit vector != 0  -> refuse (leave SLP_EN dropped)
   - 32-bit vector == 0 and 64-bit == 0         -> refuse
   - vector >= 1 MiB                            -> refuse (cannot be a real-mode entry)
3. park APs                                                (existing, 1217-1278)
4. fill the wake block in reserved low memory              (§4.5)
5. write stub address -> FACS+0x0C, 0 -> FACS+0x18 (if length/version allow)
6. write stub address -> 0x4FA..0x4FD                      (rig PCD only)
7. WBINVD (the stub and the block must be in RAM before the platform resets)
8. VMXOFF + clear CR4.VMXE                                 (existing, 1285-1289)
9. IoWrite16 (Pm1aPort, SlpValue)                           (existing, 1299)
```

Notes: **parking (step 3) must precede publishing (5/6) and the teardown (8)** —
that is the ordering the current code already relies on (`S3Resume.c:1166-1172`:
no AP may take a VM exit while the BSP publishes and tears down). Step 7 is new and
matters because the stub page may have been written through a cacheable mapping
while the platform's reset does not flush caches on this emulator [inf] —
`WBINVD` is what the ACPI spec tells OSPM to do before `SLP_EN` anyway
(`ACPI_FLUSH_CPU_CACHE()` appears in `acpi_suspend_enter` [bin]).

### 4.3 Why the APs must be parked *before* the reset, and what happens to them after

Today's parking exists to stop an AP taking a VM exit while the BSP tears down VMX
(`S3Resume.c:1166-1172`). For the wake chain the reason is different and stronger:
after the platform reset **every CPU is reset**, so no AP state survives — whatever
the APs were doing is irrelevant to the wake, and only the *post-reset* AP policy
matters. Two viable policies:

* **P0 (recommended):** leave the APs INIT'd/halted and let the OS re-start them
  after resume through the normal INIT-SIPI-SIPI path. Those INIT/SIPI events are
  VM exits and are already handled (`Internal.h:206-218`, `Sipi.c`), so the APs
  come back **under the hypervisor** exactly as on a cold boot. This is also what
  the OS expects: it offlines the APs before S3 and re-onlines them on resume
  [inf].
* **P1:** pre-build park VMCSes and INIT-SIPI the APs into them from the stub
  (the same code `S3VmxReArm` already runs, `S3Resume.c:1010-1094`). Only needed
  if the OS resumes APs without an INIT (it does not, on x86).

### 4.4 What must survive the reset, and where it lives today

| Item | Where | Survives? |
|---|---|---|
| Relocated driver image (the code the stub calls) | `EfiReservedMemoryType`, `VmxHost.c:1018-1043` | yes — RAM is preserved and the region is not OS-reclaimable |
| Per-CPU arena: VMXON regions, VMCSes, host stacks, identity page tables, GDT/TSS/IDT | `EfiReservedMemoryType`, `VmxHost.c:1045-1082`, arena at `VmxHost.c:151-158`, allocator `638-673` | yes |
| Identity PML4 + 64 PDs + 32-bit PAE PDPT | `VmxHost.c:209-327` (`Pml4Phys`, `Pdpt32Phys`) | yes |
| VMCS *contents* | in the arena | **the CPU state is reset, but memory is not** — the VMCS is still there; its "launched" state is gone, hence `VMCLEAR` before `VMLAUNCH` (the pattern at `S3Resume.c:1105-1117`) |
| `gVmxContext` / `gVmxHostBlock` | arena + `.data` of the relocated image (synced by `VmxHostSyncState`, `VmxHost.c:1312-1326`) | yes, **provided** the pages are really reserved (see R1) |
| The stub itself | **does not exist yet** — must be a new < 1 MiB `EfiReservedMemoryType` page (§5.2) | yes |

**[unver] The reservation is an EFI concept.** If the legacy path really hands
control to a BIOS that rebuilds an E820 map from scratch, `EfiReservedMemoryType`
means nothing to the OS and the arena can be overwritten. This is listed as **R1**
and has a 5-minute check (§8, M0.2).

### 4.5 The wake block (new, in the low stub page)

A small fixed-offset structure inside the same < 1 MiB page as the stub, so the
16-bit code can reach it with `DS = CS` (the pattern used by
`S3Resume.c:86-92` and `190-201`):

| Offset | Size | Content |
|---|---|---|
| `0x000` | 3 | entry: `cli; jmp` into the stub body (the FACS vector points at `page+0`) |
| `0x040` | 8 | magic `'S','3','W','K','B','L','K','1'` (validated before anything else) |
| `0x048` | 4 | OS 32-bit wake vector (as read from `FACS+0x0C`) |
| `0x04C` | 4 | OS vector width: 0 = 32-bit real mode, 1 = 64-bit (refused in v1) |
| `0x050` | 8 | physical address of `VMX_HOST_BLOCK` |
| `0x058` | 8 | `Pml4Phys` (identity CR3 for long mode) |
| `0x060` | 8 | stack top for the 64-bit stage (inside the arena) |
| `0x068` | 8 | `VmxonRegionPhys` (BSP) |
| `0x070` | 8 | `VmcsPhys` (BSP) |
| `0x078` | 8 | FACS physical address (diagnostics only) |
| `0x080` | 8 | physical address of the C entry `S3WakeChainEntry` in the relocated image |
| `0x088` | 4 | CPU count |
| `0x08C` | 4 | serial port base (0x3F8) |
| `0x090` | 8 | `CR0` value to load in the real-mode trampoline (`PE \| PG \| NE` + mandatory FIXED0 bits) |
| `0x098` | 8 | relocated-image base (diagnostics / debug strings) |
| `0x0A0` | 16 | reserved for AP park slot addresses (P1 only) |

(The GDT copy, its `GDTR`, the zero `IDTR` and the 16:32 far pointer live at fixed
offsets outside this block, exactly like the AP self-start stub's
`0x110`/`0x140`/`0x148`/`0x0F0` layout at `S3Resume.c:190-201`.)

The block is written by the trap path (§4.2 step 3) and read by the stub. It is
the *only* channel between the pre-sleep and post-reset halves of the mechanism,
and it deliberately contains no OS-internal pointer other than the published wake
vector.

---

## 5. The stub: specification

### 5.1 Entry conditions (imposed by the platform, not by us)

For the 32-bit field the platform enters us in **16-bit real mode** with
`CS.base = v & 0xFFFF0`, `IP = v & 0xF`, `DS/ES/SS/FS/GS` = reset values
(selector 0, base 0, limit 0xFFFF), `CR0` at its reset value, `EFLAGS = 0x2`,
interrupts disabled, `A20` on, `GDTR/IDTR` at their reset values. Evidence: the
ACPI 32-bit contract plus the emulator's implementation
(`cpu/init.cc:1040-1056` reloads `CS` for the vector and then continues its normal
reset of `DS/ES/SS/FS/GS`). **Do not assume any segment is usable except `CS`.**

### 5.2 Placement

* One 4 KiB `EfiReservedMemoryType` page, allocated with
  `AllocateMaxAddress` below `0x100000` — exactly the trick already used for the
  AP park page (`S3Resume.c:749-761`, `LowPage = 0xFFFF`).
* Must be **below 1 MiB** and, because the platform truncates `CS` to 16 bits, the
  *whole page* must be below 1 MiB.
* Front of the page may be reused for the park slots; better to allocate a second
  page so the two mechanisms do not share a failure mode.

### 5.3 Stage 1 — 16-bit real mode (position-independent, `DS = CS`)

```
  cli
  movw %cs,%ax ; movw %ax,%ds ; movw %ax,%es ; movw %ax,%ss
  movl $stack_top,%esp                 ; own stack inside the page
  cmpl $magic,  0x040                  ; wake block present?
  jne  fatal
  cmpl $0x00100000, 0x048              ; sanity: OS vector < 1 MiB
  jae  fatal
  ; --- publish progress before touching anything ---
  call serial_puts  ("S3WKP1\n")
  lgdtl  gdtr                          ; 6-byte pointer inside the page
  lidtl  idtr0                         ; 0/0xFFFF: any fault = triple fault = honest reset
  movl %cr4,%eax ; orl $0x20,%eax ; movl %eax,%cr4      ; PAE
  movl 0x058,%eax ; movl %eax,%cr3                      ; identity PML4 (physical)
  movl $0xC0000080,%ecx ; rdmsr ; orl $0x100,%eax ; wrmsr   ; EFER.LME
  movl 0x090,%eax ; movl %eax,%cr0                      ; CR0 with PE|PG|NE (from block)
  data32 ljmp *farptr                                   ; 16:32 far pointer -> stage 2
```

This is a **verbatim application of the already-proven AP self-start trampoline**
(`S3Resume.c:203-261`: `lgdtl 0x140` / `lidtl 0x148` / `orl $0x20,%cr4` /
`movl 0xE0,%eax` / `wrmsr` EFER.LME / `movl 0xE8,%eax` / `data32 ljmp *0xF0`),
which is in production use on this rig for APs that firmware never started
(`S3Resume.c:156-176`). The only changes are the block offsets and the fact that
`CR0` comes from the block rather than from "the BSP's current CR0".

Design notes:

* `CR0` must keep `PG|PE|NE` and satisfy `IA32_VMX_CR0_FIXED0` (the same
  constraint documented at `S3Resume.c:290-296` and `VmxExit.c:3808-3811`).
* `CR4` must keep `PAE` and satisfy `IA32_VMX_CR4_FIXED0`; `VMXE` is set later by
  the 64-bit stage (`orl $0x2000`, as the park stub does at `S3Resume.c:134-136`).
* A fault before `VMXON` triple-faults, which on this platform is a clean reset —
  acceptable, but the serial breadcrumbs ("S3WKP1") make it distinguishable from
  "the stub never ran".

### 5.4 Stage 2 — 64-bit C entry

`data32 ljmp` lands in 64-bit code (CS.L=1 descriptor in the page's GDT — the park
stub's GDT has only 16-bit descriptors, so a **new 3-entry GDT** with a 64-bit
code segment is required; the AP stub's GDT copy at `S3Resume.c:252-257` is the
model). Then:

```
  movw $0x10,%ax ; movw %ax,%ds/%es/%ss
  movq 0x060,%rsp                    ; stack top from the block
  movq $wake_page,%rdi               ; physical == virtual (identity mapped)
  movq 0x080,%rax                    ; C entry, patched by the trap path
  call *%rax                         ; no return expected
  hlt / jmp $
```

The call target is a **new C function in the relocated image**, reached through an
absolute pointer stored in the block (same mechanism as
`S3ApStartEntry`/`S3ApStartCtx`, `S3Resume.c:232-235, 248-251`, and
`VmxHostCopyOf` at `VmxHost.c:617-624`). Because the identity map covers all of
RAM (`VmxHost.c:213-295`), the physical and virtual addresses coincide and no
relocation work is needed.

### 5.5 Stage 3 — C: re-arm the hypervisor and enter the OS vector as a guest

```
S3WakeChainEntry (WAKE_BLOCK *B):
  1. SerialPortInitialize();                     // the reset killed the UART (S3Resume.c:964-968)
  2. IA32_FEATURE_CONTROL: if unlocked, lock with VMX-outside-SMX;
     if locked without VMX -> report and halt     // same policy as S3Resume.c:980-991
  3. CR4 |= VMXE ; VMXON (B->VmxonPhys)           // S3Resume.c:1000-1007
  4. VMCLEAR (B->VmcsPhys) ; VMPTRLD (B->VmcsPhys) // S3Resume.c:1105-1117
  5. VmxSetupVmcsHost / VmxSetupVmcsControls (Ctx0) // reuse; controls include the
                                                    // PM1a_CNT I/O bitmap, so a second
                                                    // sleep request still traps
  6. build the *wake guest* state for the OS vector (5.6) and VMLAUNCH
  7. on VM-entry failure: serial dump of the VMCS error field, then halt
```

Differences from `S3VmxReArm` that must be respected:

* **Do not** use `AsmVmxLaunchTrampoline(0)`. That function "captures this
  callback's RIP/RSP/RFLAGS and rewrites the VMCS guest state from the CURRENT
  environment" (`S3Resume.c:1096-1104`). Here the guest entry is the *OS's*
  vector in the *OS's* mode — the opposite of "current environment".
* **Do** `VMCLEAR` first: the VMCS memory survived, but the CPU's launched state
  did not (the same reason spelled out at `S3Resume.c:996-998`).
* The AP path (P0) is a no-op: APs are in the firmware's INIT state and will
  re-enter through INIT/SIPI exits.

### 5.6 The guest state for a 32-bit real-mode OS wake entry (VM86)

The OS publishes "enter me in real mode". Virtualising that means entering the
guest in **VM86**: `RFLAGS.VM=1`, `CR0.PE=1` (fixed-1 on this CPU class),
`CR0.PG=1` (also fixed-1 on a Core 2 without unrestricted guest —
`S3Resume.c:270-277`), `EFER.LMA=0`, `CR3` = the **32-bit PAE PDPT**
(`gVmxHostBlock.Pdpt32Phys`), all six segments with access rights `0xF3`
(DPL 3) and bases `selector << 4`, `GDTR/IDTR = 0/0xFFFF`, `RIP = v & 0xF`,
`CS.base = v & 0xFFFF0`, `RSP` = a 16-bit stack in the low page.

This is *exactly* what `VmxEnterVm86RealMode` already builds
(`VmxExit.c:3788-3860`: `GuestCr0 = (saved|PE|BIT31|Fixed0)&Fixed1`,
`GuestCr4 = (saved|Fixed0|PAE|VME)&Fixed1`, entry controls with
`VM_ENTRY_LONG_MODE` cleared, `CR3 = Pdpt32Phys`, AR = `0x0000F3`), and what the
park guest builder demonstrates for a 16-bit guest with paging on
(`S3Resume.c:280-377`). Reusing those two code paths is the whole point of the
"VM86 machinery is the right vehicle" argument.

Two hard requirements that the existing code satisfies only for *firmware* code:

1. **`CR4.VME` must survive the `CR4_FIXED1` mask**, otherwise every `INT n` in
   the OS's wake code is a `#GP` instead of hardware-walked IVT vectoring. The
   code already verifies this by reading `CR4` back and records the answer for the
   `#GP` handler (`VmxExit.c:3834-3857`); the wake guest must inherit that flag.
2. **`EFER.LME` must be cleared before entry** (`VmxExit.c:3960-3967`) and the
   entry control set accordingly, or VM entry fails with "RFLAGS.VM with IA-32e".

### 5.7 The mode-continuation gap (finding F4) — the part that is *not* already built

The OS's real-mode entry will, within a few hundred instructions, do:

```
mov cr0, <PE=1>      ; -> 32-bit protected mode, its own GDT, CS.D=1, CPL 0
mov cr3, <its own>   ; (while CR0.PG is still 0 in its view)
mov cr0, <PG=1>      ; enables paging -> long mode later if it sets EFER.LME
```

Existing machinery and what it does:

| Event | Today | Needed for the wake guest |
|---|---|---|
| `mov cr0` with `PE=0` | enter VM86 (`VmxExit.c:1427-1456`) | n/a — we *start* in VM86 |
| `mov cr0` with `PE=1` while `GuestVm86Mode` | `VmxLeaveVm86RealMode` **restores the saved long-mode snapshot** (`VmxExit.c:3988-4065`), then resumes at the guest's RIP expecting an `EA`-encoded compat-mode far jump (`1474-1479`) | **must not restore anything**: continue as a plain 32-bit protected-mode VMX guest with the OS's own `CR0/CS/RIP`, because the OS is going somewhere new, not back to where it came from |
| `mov cr0` with `PG=0` | shadow paging: keep host `PG=1`, defer the guest `CR3` (`VmxExit.c:4241-4278`, `1536-1557`, fields `ShadowPaging`/`ShadowCr3` in `Internal.h:283-285`) | **reusable as is** — this is precisely the "deferred CR3 commit" the OS's paging bring-up needs |
| `mov cr3` | recorded while shadowing, committed when `PG` is set (`VmxExit.c:4368-4390`) | reusable |
| `EFER.LME` write | `VmxSetGuestEfer` shadow + `VmxPrepareGuestEntryMode` derives LMA/entry controls (`VmxExit.c:839`, `4949`, `VmxExit.c:3642-3646`) | reusable |
| `LGDT/LIDT` in VM86 | recorded in a shadow, hardware tables pinned to the IVT (`Internal.h:370-379`, `VmxExit.c:1176-1270`) | reusable, but the *delta* on leaving VM86 must install the OS's GDTR, not the saved one |
| `INT n`, `CLI/STI`, `HLT` in VM86 | `HandleVm86Privileged` (`VmxExit.c:672`), `CR4.VME` hardware vectoring | reusable |
| I/O from the wake guest | VM86 I/O `#GP`s are forwarded (`VmxExit.c:156-170`) | **policy decision**: the OS wake code may touch the chipset; forwarding is right, but it means the wake guest can drive hardware before the OS has re-initialised its drivers |

**Therefore the deliverable includes a fourth guest mode** — call it
`WakeVm86Guest` — with:

* entry: same builder as `VmxEnterVm86RealMode`, but with **no snapshot** (or a
  snapshot that is never restored), `Ctx->GuestVm86Mode` semantics replaced by
  `Ctx->WakeGuestMode`;
* leave: a new `VmxLeaveWakeGuest` that keeps the guest's own `CR0`, `CS`, `RIP`,
  `GDTR`, and simply clears `RFLAGS.VM`-derived constraints (it must *not* touch
  the saved snapshot);
* then the ordinary protected-mode → long-mode path (shadow paging + EFER
  derivation) continues as it does for any other guest.

This is the largest *new* code item in the whole design, and it is the one the
proposal under-estimated ("all already built and proven on firmware thunks" is
true for the transitions, false for the continuation policy).

### 5.8 The 64-bit vector case (v1: refuse)

If `FACS+0x18 != 0` at the trap, the platform may prefer the 64-bit path, and a
real-mode stub cannot be its target. v1 therefore **refuses to chain** (and
therefore refuses the sleep, §6.5) rather than risk a resume that lands on a
stale/foreign address. A later version can implement it as:

> a long-mode VMX guest with `LMA=1`, `CR0.PG=1`, `CR3 = Pml4Phys` (identity),
> `CS` = 64-bit code descriptor, `RIP` = the published address, `RSP` = a stack in
> reserved memory, and the OS's own code expected to install its own `CR3`.

That is technically feasible with `VmxHostBuildIdentityPageTables` (`VmxHost.c:209`)
and the long-mode half of the AP self-start stub, but it is **unverified** and its
entry-state contract is not tight enough in the spec to be confident (§6.4).

### 5.9 Failure policy (non-negotiable)

Every failure path in the stub and in `S3WakeChainEntry` ends in
`serial_puts(reason); cli; hlt; jmp $`. **Never** "fall through" to the OS vector
on bare metal: the OS image is only correct when virtualised by this driver (its
CPUID feature set, x2APIC-only APIC mode, MADT, etc. are all synthetic — see
`DxeMain.c:1471-1478`, `MadtX2Apic.c:272-324`). Running the OS wake code bare is
strictly worse than a hung machine, and the existing code already made this
choice for the sleep path (`S3Resume.c:1301-1308`).

---

## 6. Windows, and what "OS-agnostic" really costs

### 6.1 What is common to Linux and Windows (the parts we build on)

1. The OS writes a wake vector into the FACS before setting `SLP_EN`. This is
   required by the ACPI spec and is the *only* way a legacy BIOS resume can work,
   because the firmware has no other knowledge of the OS's resume entry [inf].
2. The `PM1a_CNT` / `SLP_TYP` / `SLP_EN` protocol and its two-write shape.
3. The 32-bit real-mode entry contract (`CS = v>>4`, `IP = v&0xF`,
   `v < 1 MiB`).
4. The OS saves its own S3 context in RAM and expects it intact; the platform's
   only jobs are "preserve RAM", "reset", "jump to the vector".
5. After resume the OS runs its own ACPI resume method (`_WAK` on Windows and on
   Linux via ACPICA) and re-initialises devices. **[inf]** for the ordering
   details; the *existence* of an ACPI resume method is spec-level.

Everything above is field-level or protocol-level, and that is exactly the set the
design is allowed to use.

### 6.2 What differs, as far as it can be established here

| Aspect | Legacy BIOS boot (the target of this design) | UEFI boot |
|---|---|---|
| Field used | **32-bit `FirmwareWakingVector`** (real mode). Windows on BIOS uses this; the Linux vehicle provably does (§2.2) [bin]. | may use **`XFirmwareWakingVector`** when the FACS advertises it (`length>32 && version>=1`) and the platform is asked for a 64-bit environment (`facs->flags` bit1 / `ospm_flags` bit0) [inf] |
| Entry mode | 16-bit real mode | 64-bit environment; exact entry state **[unver]** |
| Firmware's own S3 role | BIOS/CSM re-inits and jumps to the vector (asserted in the brief; SeaBIOS source absent → **[unver]**) | firmware's S3 resume path (PEI/boot script) does the transfer, and the EDK2 reference implementation reads **both** fields and dispatches 16/32/64-bit transfers (`clover_new\...\S3Resume2Pei\S3Resume.c:400-470`) |
| Who else owns the field | Clover sets it to `0x7F00` before the legacy handoff (`LegacyBoot.c:689-704`) — last writer wins | the OS is normally the last writer |

### 6.3 What the design must therefore handle explicitly

1. **Both fields must be inspected, and the decision recorded**, not assumed:
   `length`, `version`, `flags`, `ospm_flags`, `firmware_waking_vector`,
   `xfirmware_waking_vector` — read at the trap, stored in the wake block.
2. **The 32-bit path is the only one implemented in v1.** If the OS published a
   64-bit vector (and the platform may use it), the correct behaviour is to
   **refuse the S3 write** (drop it and resume, exactly like today's unarmed
   path, `VmxExit.c:4852-4870`) rather than chain to something we cannot service.
   Refusing is safe and visible to the OS; a wrong wake target is a hang.
3. **Never zero a vector we did not service.** On refusal, leave the FACS exactly
   as the OS wrote it — the platform will do whatever it would have done without
   us (typically a cold reset, which is what a legacy machine does when the
   vector is unusable).
4. **`facs->version`/`length` gating must mirror the OS-independent rule**, not
   Linux's code: write `0x18` only when the field is architecturally present
   (`length > 32 && version >= 1`), because writing a 64-bit field in a
   version-0 FACS corrupts the following reserved bytes.

### 6.4 Windows-specific unknowns (all **[unver]** here)

* Which field Windows writes on a legacy BIOS boot: expected 32-bit real mode
  [inf], but not verified in this workspace (no Windows image, no tracing done).
* Whether Windows' real-mode wake code calls BIOS/SMM services during wake. If it
  does, our VM86 guest must service `INT n` faithfully (`CR4.VME` path,
  §5.6) or emulate it (`HandleVm86Privileged`, `VmxExit.c:672`). This is the most
  likely place for a Windows-only failure.
* Whether Windows expects `_WAK` to run with a specific interpreter state, and how
  it reacts if the FACS vector is restored by the OS's NVS restore after wake
  (finding F1 says our design is immune, but the OS's own bookkeeping is not our
  business).
* Whether Windows requires the platform to preserve the PCI config space/ACPI
  register state across S3 (a full Bochs `BX_RESET_HARDWARE` resets devices; a
  real chipset preserves more). **[inf]** Windows normally re-initialises, but
  this is a real-hardware concern the rig cannot answer.

### 6.5 Where OS-agnosticism genuinely breaks down (honest findings)

* **F5 — there is nothing to chain to if the OS publishes no vector.** Then the
  only correct action is to refuse S3 (as today). The design cannot invent a
  resume entry: the OS's S3 context is opaque by construction.
* **F6 — the wake guest must be isolated from hypervisor memory.** The identity
  map gives **all of 0–4 GiB `U/S=1` and writable from CPL 3**, deliberately, for
  firmware thunks (`VmxHost.c:262-291`, the "N9 – ACCEPTED DESIGN CONSTRAINT" note).
  That note says in as many words that this stops being acceptable "the moment a
  *guest-supplied* blob can run in VM86". **The OS wake vector is exactly such a
  blob.** Therefore the wake guest needs its own page tables with `U/S=0` on every
  hypervisor page (VMXON regions, VMCSes, the arena, the relocated image, the wake
  page), or the hypervisor can be trivially overwritten by the OS it is hosting —
  which on a cooperative OS is an accident waiting to happen (a stray write at a
  physical address the OS *thinks* it owns). This is a *new* page-table variant
  (identity map with U/S=0 above the low 1 MiB, plus a policy for the low 1 MiB
  which the OS's real-mode code legitimately writes).
* **F7 — "run the OS's code as a guest" is unavoidable but bounded.** We never
  interpret the OS's structures (§6.1), but we *do* have to keep its real-mode
  assumptions true: IVT at 0, BDA, EBDA, A20, and the memory it expects to find
  unchanged. All of those are RAM-preservation properties, not OS knowledge.

### 6.6 Linux-specific things that were tempting, and how each is avoided

| Tempting dependency | Why it is Linux-specific | What the design does instead |
|---|---|---|
| `real_mode_header->wakeup_start`, the `acpi_realmode` blob, `wakeup_header.signature == 0x51ee1111` | kernel-internal layout | never read; the vector is opaque (§5.6) |
| `wakeup_long64` / `saved_magic` / `initial_code` | kernel-internal handshake | never referenced; the OS's own code checks its own magics |
| Patching the OS's wake code, or knowing where its page tables/stack are | kernel-internal | the guest state is built from the *published address only*; the OS rebuilds its own world |
| Linux's `.prepare_late` ordering as "the contract" | Linux PM internals | the design only assumes "vector written before `SLP_EN`", which is the ACPI rule; if an OS writes it later (it cannot, since `SLP_EN` is the last act) we would read 0 and refuse |
| `acpi_pm_finish` clearing the FACS on resume | Linux-specific | we do not rely on it: we carry the vector in the wake block (F1) and never re-read the FACS after the reset |
| The kernel's identity-map/CR3 expectations | kernel-internal | we enter in *real mode* — the mode the ACPI 32-bit contract names — and let the OS build paging |

---

## 7. Risks, ordered (gating first)

### R0 — **Gating:** does this platform actually resume at *our* vector, with RAM intact?

Split into the three sub-questions that can fail independently:

* **R0a — Does RAM survive the S3 reset on the rig?** *Evidence says yes, by
  construction*: `bx_pc_system_c::Reset(BX_RESET_HARDWARE)`
  (`edkenv\Bochs\bochs\pc_system.cc:191-209`) resets CPUs and devices but has no
  memory-reset path, and `edkenv\Bochs\bochs\memory\memory.cc` registers no reset
  callback and never clears RAM (its three `memset(data,0xff,len)` calls at
  237/321/348 are PCI-hole *reads*, not initialisation). Empirically the OVMF cycle
  already depends on RAM surviving (the boot script and `AcpiS3Context` are in
  RAM: `docs\S3_CYCLE_PASS.md:33-46`). **Low risk.**
* **R0b — Does the platform jump to the vector we publish?** On the rig: **only
  if we write ports `0x4FA..0x4FD`** (§3.5) — the FACS is not consulted by this
  Bochs build. On real firmware: it should, but **the legacy firmware's use of
  the FACS is [unver]** here (no SeaBIOS source). **This is the real gating
  experiment** (§8, M1).
* **R0c — Is a real-mode stub at `< 1 MiB` actually reachable and runnable in that
  state?** The AP self-start stub proves the *code shape* runs on this rig
  (`S3Resume.c:156-176`), but never from a platform reset. **Medium risk,
  cheap to test.**

### R1 — Is the hypervisor's memory still reserved after the legacy handoff?

`EfiReservedMemoryType` (`VmxHost.c:1033`, `1065`) is an EFI concept. If the
legacy path really re-enters a BIOS that builds a fresh E820 map, the arena, the
relocated image and the wake page are ordinary RAM to the OS and can be
overwritten. **Consequence: the stub's code, block, VMXON region and VMCS could be
garbage at wake.** Cheap check: M0.2. **High severity if it fails; unknown
likelihood.**

### R2 — Does the OS's wake entry tolerate being entered as a VMX guest, from its first instruction?

The guest starts in VM86 with `CR0.PG=1` under *our* page tables, `CR4.VME` (or
`#GP` emulation), a 20-bit address space, and `RFLAGS.VM=1`. The OS's entry code
expects *real mode* by the ACPI contract; VM86 is the closest legal
virtualisation of it, but the differences are real: `SMSW`/`SM SW` results,
`CR0` reads (shadowed, `VmxExit.c:1410-1425`), `SGDT/SIDT` (shadowed,
`Internal.h:370-379`), descriptor-table instructions, and `#GP` vs hardware
vectoring if `CR4.VME` does not survive. **Medium-high risk; this is where the
first real surprise will come from.**

### R3 — The mode-continuation gap (F4)

Without a new `WakeVm86Guest` policy, the first `mov cr0` with `PE=1` will restore
the *hypervisor's* saved long-mode snapshot in the middle of the OS's resume, and
the OS will continue with our `CS/RIP/CR3` — an immediate, confusing crash.
**Certain to bite if not implemented; medium effort to implement (§5.7).**

### R4 — Hypervisor memory is writable by the wake guest (F6)

`U/S=1` on all of 0–4 GiB (`VmxHost.c:282-284`). The OS's wake code is a
guest-supplied blob. **Severity: catastrophic (silent hypervisor corruption);
likelihood: moderate** (the OS writes low memory legitimately: IVT, BDA, its own
real-mode stack). Requires the segregated page-table variant (§6.5 F6) before this
can be called production-safe.

### R5 — The parked APs after the reset

A platform reset resets **all** CPUs. Any AP left in VMX non-root is gone; the
park flag/VMCS is stale. Policy P0 (§4.3) makes this a non-issue because the OS
re-starts APs with INIT-SIPI, which traps. **Low risk, provided the stub does not
try to "resume" APs from stale state.**

### R6 — The OS's own S3 context validity

The OS saved `CR3/CR4/CR0` and its resume bookkeeping in RAM. If the firmware's
post-reset initialisation (SeaBIOS/CSM) *writes* any of that memory (e.g. it uses
the same low pages, or it clears the ACPI NVS region), the OS resumes into a
corrupted context. Linux additionally saves/restores ACPI NVS
(`suspend_nvs_save`/`suspend_nvs_restore` [bin]) which could restore *old* FACS
contents — harmless for us (F1) but a reminder that NVS is not a safe scratch
area. **Medium risk; the cheapest mitigation is the wake block in reserved
memory.**

### R7 — 64-bit wake vector (unimplemented in v1)

Refusing is safe, but if a future Windows configuration publishes only a 64-bit
vector, S3 will never work there until the long-mode guest entry (§5.8) exists.
**Design limitation, not a bug.**

### R8 — Device state after a full hardware reset

Bochs resets devices (`DEV_reset_devices`, `pc_system.cc:204-206`), including the
interrupt controllers and the PCI config space of emulated devices. The OS is
expected to re-initialise, but anything the OS assumes is preserved (e.g. a legacy
ATA controller's mode) must be re-established by the OS itself. **Low risk on this
rig; a real-hardware difference to keep in mind.**

---

## 8. Test plan (cheapest decisive experiment first)

The milestones are ordered so that each one is *falsifiable by a serial log line*
and each one is cheaper than the next. All of them run on the existing Bochs rig
(COM1 capture), with the existing PCD style (`PcdSse42HvTestTriggerS3`,
`docs\S3_TRIGGER_AND_GUEST_STATE.md:5-6`).

### M0 — Preconditions (no S3 yet, ~1 hour)

* **M0.1** Cache the FACS address at ReadyToBoot and log
  `FACS=%p len=%u ver=%u flags=0x%x wake32=0x%x wake64=0x%lx`.
  **Accept:** a line with `len>32`, plausible `ver`, and `wake32` in the realmode
  range after boot. **Reject:** FACS not found → the FADT walker is looking at the
  wrong table set on Clover.
* **M0.2** Log the physical address and EFI memory type of the arena, the
  relocated image and the wake page, and (after boot) compare against the OS's
  view of memory (`/proc/iomem` on Linux; on Windows, a debug print of the PFN
  database or `!vm` is not available in this rig — use Linux for this check).
  **Accept:** the ranges appear as reserved/unusable. **Reject:** they appear as
  `System RAM` → **R1 is live** and must be solved (e.g. publish the range through
  the legacy E820/INT 15h map rather than EFI types) before anything else.

### M1 — **The gating experiment** (~half a day): a stub that only proves the wake path

Driver changes (test-only PCD): at the `SLP_EN` trap, instead of sleeping, write a
tiny stub's address into `FACS+0x0C`, into ports `0x4FA..0x4FD`, and a distinctive
marker (`0x5A5AA5A5`) to a fixed physical page `P` in the arena; then do the real
`OUT`.

Stub (≈30 bytes, all real mode, no VMX):

```
cli ; movw %cs,%ax ; movw %ax,%ds
movw $0x3F8,%dx ; movb $'S',%al ; outb %al,%dx   ; 'S'
... '3' 'W' 'K' '\n'
movl $0x5A5AA5A5, P     ; the RAM-preservation marker
hlt ; jmp $
```

**Accept (all three):**
1. COM1 shows `S3WK` *after* the "ACPI control: suspend to ram" line and after the
   platform reset — i.e. the platform started **our** stub in real mode;
2. the marker is at `P` when RAM is inspected afterwards (Bochs debugger
   `xp /1wx P`, or a second boot that reads `P` and prints it);
3. the machine does not cold-boot the firmware (no BIOS banner in between).

**Reject and what it means:**
* No `S3WK`, firmware banner appears → the vector was not honoured: `0x4FA` write
  missing/wrong width, or `SLP_TYP` mismatch, or `bx_s3_wake_vector` was consumed
  by an earlier reset. **R0b.**
* `S3WK` appears but the marker is wrong → RAM not preserved (contradicts the
  Bochs source; would indicate the reset path differs from the one read). **R0a.**
* Nothing at all, machine dead → the stub address was ≥ 1 MiB or the page is not
  where we think it is. **R0c.**

**This single experiment decides whether the rest is worth building.** It costs
one stub, one PCD and one log line, and it does not need VMX, VMCSes, or any of
§5.

### M2 — Stub reaches 64-bit and calls C (~1 day)

Add stage 1 (RM → LM trampoline, §5.3) and stage 2 (C entry) that only prints
`S3WKL` plus `CR0/CR3`, `IA32_FEATURE_CONTROL`, and `VMXON` result.
**Accept:** `S3WKL cr0=… cr3=… feat=… vmxon=0`.
**Reject:** triple fault (no output after `S3WKP1`) → GDT/CR0/PAE mistake; the
existing AP stub's bytes are the reference implementation.

### M3 — VMXON + VMLAUNCH into a *trivial* guest (~1–2 days)

`VMCLEAR`/`VMPTRLD` the BSP VMCS, reuse `VmxSetupVmcsParkGuest`'s shape
(`S3Resume.c:280-377`) to enter a 16-bit VM86 guest at a *test* address that
prints `S3WKG` and halts. **Accept:** `S3WKG` printed by guest code.
**Reject:** VM-entry failure → dump the VMCS error field and the 4 guest-state
consistency values from the stub (the driver already has this diagnostic pattern,
`VmxResumeFailure` in `Internal.h:408-416`).

### M4 — VM86 guest enters the *OS's* vector (~2–4 days, plus the F4 work)

Point the guest at the real published vector. Instrument the first N VM exits
(CR0 writes, CR3 writes, EFER writes, `INT n`, I/O) with a one-line summary each.
**Accept:** the OS's own resume messages appear (Linux: `PM: Waking up from system
sleep state S3` — the `.cold` printk at `0xffffffff81d53d81` [bin]; the driver's
own `S3 resume: …` lines stop being relevant because there is no PI path here).
**Reject:** a `#GP`/`#UD` storm in the first few instructions → **R2**; a jump into
hypervisor memory → **R4**; the guest "continuing" at our snapshot address →
**R3** (F4 not implemented).

### M5 — Full Linux resume on the legacy rig (~1 week)

Accept: the guest returns to `/init`, the serial console is alive, and a second
suspend/resume cycle works (proves the state was not one-shot).
Reject: works once, fails the second time → the wake block or the VMCS was not
re-initialised for a second round.

### M6 — Windows legacy boot

Same sequence with the Windows image. The interesting new failure modes are the
`INT`-heavy real-mode entry (**R2**) and `_WAK` (OS-internal, out of scope).
Accept: Windows returns to the desktop and the session survives. 
**Do not start M6 before M5 passes** — Windows gives far less diagnostic
information per failure.

### Instrumentation that pays for itself immediately

* Serial breadcrumbs at every stub stage (`S3WKP1`, `S3WKL`, `S3WKG`), because
  there is no other channel before the hypervisor is back.
* A one-shot "wake block dump" over serial from the C stage.
* Exit counters for the first 64 exits of the wake guest, printed on demand (the
  driver already has this habit: `SSE42HV_VM86_HALT_DETAILS`,
  `VmxExit.c:146-154`).

---

## 9. Open questions and things that could not be verified here

1. **[unver] Does the legacy firmware read the FACS?** No SeaBIOS source in the
   workspace. The claim in the brief ("SeaBIOS re-inits and jumps to the FACS
   waking vector") is consistent with the ACPI spec and with the EDK2 reference
   implementation (`S3Resume2Pei`), but not verified here.
2. **[unver] The exact legacy memory map** after the Clover → legacy handoff
   (risk R1). The rig's Bochs does not model this; real hardware/CSM might.
3. **[unver] Windows' field choice and entry expectations** (§6.4).
4. **[unver] Whether an OS's NVS restore can run *before* our stub reads its own
   state.** Mitigated by design (F1: the stub never re-reads the FACS), but the
   ordering of the OS's own restore vs. the platform's jump is OS-specific.
5. **Source gaps that limit citation:** `drivers/acpi/sleep.c`,
   `drivers/acpi/acpica/*` (kernel) and the whole SeaBIOS tree are absent.
   `arch/x86/kernel/acpi/sleep.c`, `arch/x86/kernel/acpi/wakeup_64.S`,
   `arch/x86/realmode/rm/*`, `include/acpi/actbl.h`, `arch/x86/kernel/tboot.c`
   and `arch/x86/include/asm/realmode.h` *are* present and were used.
6. **A methodological caveat about the Bochs evidence:** the files under
   `edkenv\Bochs\bochs\` are a *modified* Bochs (the "Sse42Hv test rig" comment at
   `cpu/init.cc:1034-1039` and the private port block at `keyboard.cc:104-117` are
   not upstream). The rig's S3 behaviour therefore says nothing about upstream
   Bochs, and everything about *this* rig. That is the right thing to reason
   about, but it must not be generalised to real hardware.

---

## 10. Appendix — evidence index

### 10.1 Driver (`work\Sse42HvDxe`)

| What | Where |
|---|---|
| `PM1a_CNT` trap, SLP_TYP/SLP_EN decode, armed/disarmed/S5 branches | `VmxExit.c:4712-4900` (decode 4738-4758, port 4810-4816, S3 4827-4850, refuse 4852-4870) |
| Armed-sleep teardown (AP park, VMXOFF, real OUT, halt) | `S3Resume.c:1191-1309` |
| PI re-arm callback (VMXON, AP park, VMCLEAR/VMPTRLD, trampoline) | `S3Resume.c:948-1152` |
| Arming, and the Clover/legacy refusal (no `EFI_S3_SAVE_STATE_PROTOCOL`) | `S3Resume.c:662-935` (721-734, 901-921) |
| FADT discovery / FACS read (test path only) | `S3Resume.c:1319-1365`, `1367-1439` |
| Park slot layout + real-mode VMXON/VMLAUNCH stub template | `S3Resume.c:86-153` |
| AP self-start stub (RM → LM → C), the pattern the wake stub reuses | `S3Resume.c:156-261`, `473-651` |
| Park VMCS 16-bit guest builder (identity CR3, AR 0x09B/0x093) | `S3Resume.c:268-377` |
| ACPI sleep-state scan (PM1a port, SLP_TYP, DSDT walk, `_S3` rename) | `AcpiSleep.c:66-99`, `579-738`, `748-812`, `814-935` |
| Context fields (ACPI, S3 bookkeeping, VM86 snapshots, shadow paging) | `Internal.h:196-252`, `283-404` |
| Host block (PML4, PDPT32, GDT, TSS, IDT) | `Internal.h:844-874` |
| Identity page tables (2 MiB pages, 64 GiB, U/S note N9) | `VmxHost.c:198-327` |
| Arena allocator, `VaToPa`, runtime/reserved allocations | `VmxHost.c:638-735`, `1018-1082` |
| VM86 entry / leave / privileged-instruction handling | `VmxExit.c:3788-3860`, `3960-4065`, `672-…`, `104-136` |
| CR0/CR3 shadow paging and EFER derivation | `VmxExit.c:1427-1480`, `1536-1557`, `4241-4278`, `4368-4390`, `4949` |
| ReadyToBoot ordering (arm, MADT, ACPI policy, test trigger) | `DxeMain.c:1446-1519` |

### 10.2 Kernel (`tmp\lk\linux-6.10.14`, partial)

`arch/x86/kernel/acpi/sleep.c:37-40, 59-151`; `arch/x86/kernel/acpi/sleep.h:9,19`;
`arch/x86/kernel/acpi/wakeup_64.S:19-46, 48-131, 134-143`;
`arch/x86/kernel/acpi/wakeup_32.S:12-41`;
`arch/x86/realmode/rm/wakeup_asm.S:20-34, 40-138, 156-168, 175-179`;
`arch/x86/realmode/rm/wakemain.c:67-87`; `arch/x86/realmode/rm/wakeup.h:14-30, 36-41`;
`arch/x86/realmode/rm/trampoline_64.S:61-101, 126-191, 209-212`;
`arch/x86/include/asm/realmode.h:18-41, 62`; `arch/x86/kernel/acpi/boot.c:766`;
`arch/x86/kernel/tboot.c:196-214, 259-280, 282-307`;
`include/acpi/actbl.h:120-188, 199-256`; `arch/x86/include/asm/acpi.h:72`.

### 10.3 Binary evidence (`C:\Users\ejtagle\Downloads\vmlinux`, `System.map`)

| Symbol | Address | Fact established |
|---|---|---|
| `acpi_set_firmware_waking_vector` | `0xffffffff815f6350` | writes `FACS+0x0C` always; `FACS+0x18` only if `len>32 && ver>=1`, else zeroes it |
| `acpi_pm_prepare` | `0xffffffff815c7c10` | S3 only: `acpi_get_wakeup_address()` then `acpi_set_firmware_waking_vector(low32, 0)` |
| `acpi_suspend_begin_old` | `0xffffffff815c8010` | same sequence, old ordering only |
| `acpi_pm_finish(.cold)` | `0xffffffff815c7ba0` / `0xffffffff81d53ce2` | clears both vectors after `acpi_leave_sleep_state` |
| `acpi_suspend_enter` | `0xffffffff815c7c70` | S3 → indirect `acpi_suspend_lowlevel()`; success → `.cold` printk (post-wake) |
| `acpi_suspend_ops` / `_old` | `0xffffffff82071ee0` / `0xffffffff82071e80` | `prepare_late` = `acpi_pm_prepare` / `acpi_pm_pre_suspend`; `begin` = `acpi_suspend_begin` / `_old` |
| `acpi_sleep_init` | `0xffffffff830137c0` | default ops selected unless `old_suspend_ordering`; FACS fetched for the S4 signature check |
| `acpi_pm_pre_suspend` | `0xffffffff815c7be0` | `suspend_nvs_save` is called from here |
| `acpi_get_wakeup_address` | `0xffffffff81059f30` | returns `real_mode_header->wakeup_start` |
| `x86_acpi_suspend_lowlevel` | `0xffffffff81059f80` | matches `sleep.c:59-151` |
| `wakeup_long64` / `do_suspend_lowlevel` | `0xffffffff8105a0e0` / `0xffffffff8105a150` | present as in `wakeup_64.S` |
| `saved_magic` / `initial_code` | `0xffffffff8283af30` / `0xffffffff82a70b68` | OS context lives in ordinary preserved RAM |

### 10.4 Emulator (rig-modified Bochs, `edkenv\Bochs\bochs`)

`iodev\acpi.cc:483-511` (S3 → `Reset(BX_RESET_HARDWARE)`; the two log strings);
`pc_system.cc:191-209` (CPU+device reset, no memory reset);
`memory\memory.cc` (no RAM reset callback; the only `memset`s, at 237/321/348, are
PCI-hole reads);
`cpu\init.cc:50, 1034-1056` (`bx_s3_wake_vector` → real-mode entry at
`CS=v>>4, IP=v&0xF`);
`iodev\keyboard.cc:104-117` (the rig-private ports `0x4F0-0x4F8`, `0x4FA-0x4FD`).
