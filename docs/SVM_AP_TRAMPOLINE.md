# The AP trampoline address: per-boot constant, and findable at the INIT exit?

> **Outcome:** both operating systems keep one trampoline per boot at a constant
> address, it is discoverable at the `#VMEXIT(INIT)` by inspection, and the
> product mechanism is the one-capture cache inside the cascade
> **scan -> cache -> capture -> pin** ([`docs/SVM_AP_CASCADE.md`](SVM_AP_CASCADE.md)),
> proved in Bochs (three CPUs, one ICR read and one capture in the whole run).
> One image carries both back-ends and the CPU gate selects one at runtime from
> the CPUID vendor string; current status: [`docs/CAPABILITIES.md`](CAPABILITIES.md).

The 18-build Windows survey in §4 and a second, independent Windows/Linux
survey underpin this page.  Linux source: kernel 6.10.14 files fetched from
`gregkh/linux v6.10.14` into `G:\ap-trampoline\linux`.
Windows: `ntoskrnl.exe` and `hal.dll` from the WinPE `BOOT.WIM`
(`work\duet\winpe\SOURCES\BOOT.WIM`), SHA256 equal to
`symbols/manifest.json`: ntoskrnl `1cc3b103...a102b`, hal
`6f8ec8f2...a5bb`; PDB `symbols/ntkrnlmp.pdb/B6CDAA3A...1`.  Those binaries
and the 18 survey builds were analysed offline; none is committed, copied into
the repo, or retained as an asset — only hashes and conclusions are recorded
(§4).  Bochs: the
16-patch local build `G:\dr7-icr\bochs-build\bochs-src\bochs\obj-release\bochs.exe`,
2,686,464 B, SHA256 `2A2B63534AE9B41FECEEA608D77AD40F3A1D6E0391BF8530B14D0741B53C3264`,
`BX_SUPPORT_SVM=1`, `turion64_tyler`, 3 CPUs, `ips=1e9`.  No product code was
changed; the refusal is untouched, and the Bochs series is the 17 patches
including patch 0017.

**One-line answer.**  Both operating systems keep **one** trampoline in
reserved physical memory per boot (normally below 1 MiB) and never move it:
Linux `real_mode_header`/`real_mode_header->trampoline_start` (the task's old
name `trampoline_base`); Windows `HalpLowStub` /
`HalpLowStubPhysicalAddress`.  The address is therefore constant across every
AP of a boot, and it is **discoverable at our `#VMEXIT(INIT)` by inspection**:
Windows' stub page is *self-describing* (it stores the page's **kernel virtual
address** at `+0x78` — not its physical address — and the two block addresses
at `+0x60`/`+0x66`), and Linux's header page is self-consistent
(`text_start == trampoline_start == T == P+0x1000`; `u16[T+4] == (T-P)+8` and
`u16[T+6] == P>>4` in the `ljmpw`) plus a fixed 16-bit trampoline prologue.  A
scan is safe only under a
strict **exactly-one-match** rule and a full structural match; because the
exact layout is build-specific, the **Windows scan is a gated fast path for
validated x64 desktop 19041–26100 builds only** (§4.6), the Linux signature
must be validated separately, and the **production mechanism remains the
one-capture cache**: capture `VV` once at the first opportunistic exit that
sees the STARTUP in the ICR, reuse it for every later AP, fail closed on any
disagreement, and never guess.  The Bochs proof below is that cache design
(three CPUs, one ICR read and one capture in the whole run; AP1 and AP2 both
start at `VV<<12`, AP2 from the cache).

**Status.**  Both mechanisms are in the product:
[`docs/SVM_AP_CASCADE.md`](SVM_AP_CASCADE.md) implements the cascade
**scan -> cache -> capture -> pin** (the scan is the gated fast path described
here, the cache is the version-independent tier it falls back to), the OS
build gate, the S3/resume invalidation, the `[AP-VV] source=Scan|Cache` /
`[AP-ICR-CAPTURE] source=Icr` markers, and the four Bochs proofs.  The product
change is `hw/svm/` only and `hw/blobs`
is untouched.  This document's surveys and caveats remain the evidence behind
the predicates; the residual "layout drift / forged page" risk of §4.6 is
unchanged and is why the scan refuses on anything but exactly one match.

---

## 1. Linux: the variable, where it is written, and why it is constant

### 1.1 Names, in 6.10.14

In 6.10 `trampoline_base` is not a kernel variable.  The per-boot
object is the **real-mode blob**, and the one global pointer to it is
`real_mode_header`:

* `arch/x86/realmode/init.c:14` — `struct real_mode_header *real_mode_header;`
* `arch/x86/include/asm/realmode.h:18-41` — the structure.  Only the first
  three u32 fields — `text_start` at `+0`, `ro_end` at `+4`,
  `trampoline_start` at `+8` — are configuration-independent.  Everything
  after `+0xC` is conditional: `trampoline_header`, then
  `sev_es_trampoline_start` (5.15+, `CONFIG_AMD_MEM_ENCRYPT`),
  `trampoline_start64` (6.1+), `trampoline_pgd`, and the S3/reboot fields
  (`status` existed until 4.19).  A later field shifting by 4–8 bytes is
  normal; never index `start64`/`pgd` at a fixed offset.
* `arch/x86/include/asm/realmode.h:89-92` — `set_real_mode_mem()`:
  `real_mode_header = (struct real_mode_header *) __va(mem);`.

The blob is one **header page at `P`** followed by the code page:
`text_start == trampoline_start == P+0x1000` on a real 6.18.35 image.
`trampoline_start` is page-aligned (`arch/x86/realmode/rm/trampoline_64.S:60`,
`.balign PAGE_SIZE` then `SYM_CODE_START(trampoline_start)`), and the blob
base `P` is page-aligned (`memblock_phys_alloc_range(..., PAGE_SIZE, ...)`).
`trampoline_start64` is **not** page-aligned (it is `P+0x2100` on that image)
and is not a SIPI target (see §1.3).

### 1.2 Where it is written

* `reserve_real_mode()` (`init.c:46-68`) allocates
  `real_mode_size_needed()` bytes, page-aligned, in `[0, 1 MiB)`:
  `memblock_phys_alloc_range(size, PAGE_SIZE, 0, 1<<20)`; on success
  `set_real_mode_mem(mem)` stores `real_mode_header = __va(mem)`.  The comment
  in the source is explicit: *"Has to be under 1M so we can execute real-mode
  AP code."*  **7.3.8+ exception:** the hard-coded ceiling became
  `x86_init.resources.realmode_limit` (default 1M); wakeup-mailbox/VTL/TDX
  platforms can set 4G, and those platforms do not use a SIPI.  So
  `P < 1 MiB` is the normal case, not a universal guarantee.
* `setup_real_mode()` (`init.c:89-175`) is the only writer of the blob
  contents: `memcpy(base, real_mode_blob, size)` (`init.c:114`), the 16-bit
  segment relocations and 32-bit linear relocations
  (`init.c:119-133`), then `trampoline_header` fields (`start`, `efer`, `cr4`,
  `flags`, `lock`) and `trampoline_pgd` (`init.c:136-172`).  The 32-bit
  relocations are what turn the header's `trampoline_start` / `text_start` /
  `trampoline_start64` / `trampoline_pgd` link-time offsets into **physical
  addresses**.
* `init_real_mode()` (`init.c:206-213`) calls `setup_real_mode()` once, from
  the `do_init_real_mode` early initcall (`init.c:215-220`).

There is **no writer after `setup_real_mode()`**.  `reserve_real_mode()` runs
once from `setup_arch()`; `setup_real_mode()` runs once at the early initcall;
the AP bring-up reads `real_mode_header->trampoline_start` (or
`trampoline_start64` only for the separate mailbox wake-up path).

### 1.3 What the AP path does with it

`arch/x86/kernel/smpboot.c:880`:

```c
unsigned long start_ip = real_mode_header->trampoline_start;
...
if (apic->wakeup_secondary_cpu_64)
    start_ip = real_mode_header->trampoline_start64;
```

and `wakeup_secondary_cpu_via_init()` (`smpboot.c:731-...`) writes
`apic_icr_write(APIC_DM_STARTUP | (start_eip >> 12), phys_apicid)`.  So on the
native SIPI path the vector is

```
VV = trampoline_start >> 12 = (P + 0x1000) >> 12 = (P >> 12) + 1
```

— one page **past** the header page, not `P >> 12`.  The
`if (apic->wakeup_secondary_cpu_64)` branch above is a different wake-up
mechanism: the driver's callback receives `trampoline_start64` (the
ACPI/firmware wakeup-mailbox entry, at `P+0x2100` on 6.18.35), not a SIPI
vector, and `trampoline_start64` is not page-aligned.  `num_starts` is 2 for an
integrated APIC (`smpboot.c:749`), so the native path sends **two** STARTUPs
per AP; the ICR holds the same vector across both.

**Constant across APs:** the same `real_mode_header->trampoline_start` is read
for every `do_boot_cpu()`; nothing in `native_kick_ap`/`do_boot_cpu` writes it.
**Not relocated:** no code after `setup_real_mode()` copies or moves the blob.

**Across boots:** on the default 1 MiB limit, `memblock_phys_alloc_range` is
first-fit from the bottom of the range, so with the same kernel, firmware
memory map and command line it will usually return the same address.  That is
a property of
the allocator, **not an architectural guarantee**: a different memory map,
crashkernel reservation, initrd placement or firmware can change it.  The
mechanism must not depend on cross-boot stability, and the cache is per boot.

---

## 2. Windows: `HalpLowStub` / `HalpLowStubPhysicalAddress`

Symbols (ntkrnlmp.pdb publics, RVAs into the 12,543,280-byte
`ntoskrnl.exe`, image base `0x140000000`):

| symbol | RVA | VA |
|---|---|---|
| `HalpLowStubPhysicalAddress` | `0xfbf998` | `0x140fbf998` |
| `HalpLowStub` | `0xfbf9a0` | `0x140fbf9a0` |

Both are 8 bytes, zero in the file (BSS/runtime-initialized).

### 2.1 Where they are written

The whole-image scan (all executable sections, every instruction, RIP-relative
displacement resolved) finds **only two writers**:

1. **`HalpSetupAcpiPhase0`** (`0xbae2ec`, section INIT — discarded after boot),
   called once by `HalpAcpiInitDiscard+0x20` (`0xbaa164`).  At `0xbae490`:
   `cmp qword ptr [HalpLowStubPhysicalAddress], 0`; when zero it calls
   `HalpAllocPhysicalMemoryEx` (`0xc0149c`) with a
   **highest-acceptable-address of `0x100000`** (`0xbae4a5..0xbae4bc`,
   `mov qword [rsp+0x48], 0x100000`), stores the returned physical address to
   `HalpLowStubPhysicalAddress` (`0xbae4c1`), maps one page with `HalpMap`
   (`0x2e287c`, `0xbae4e2`) and stores the VA to `HalpLowStub`
   (`0xbae4e7`).
2. **`HalpInterruptBuildGlobalStartupStub`** (`0x4ce06c`), called once by
   `HalpInterruptInitSystem+0x126` (`0x140ae90f6`).  Its allocation branch is
   guarded by `HalpHvVpStartEnabled()` (`0x4d8158`): when that returns false
   (normal hardware, no Hyper-V VP-start) the branch at `0x4ce0e7` is taken
   and **no allocation happens**; it goes straight to
   `HalpInterruptBuildStartupStub` with the `HalpSetupAcpiPhase0` page.  If it
   ever does allocate (VP-start path, `HalpLowStub == 0`), it uses
   `MmAllocateContiguousNodeMemory(0x1000, 0, -1, 0, 4, ANY)` and again stores
   both globals once (`0x4ce0ca`, `0x4ce0de`).

**There is no writer on any per-AP path.**  The only other references are
readers: `HaliAcpiSleep`, `HalpMmBuildTiledMemoryMap`,
`HalpCheckLowMemoryPostSleep`, `HalpBlkInitializeVirtualAddressSpace`,
`HalpSetupAcpiPhase0`.

### 2.2 What the per-AP path does

`HalpInterruptStartProcessor` (`0xae7dc0`, section PAGELK):

* reads the cached stub VA `[0x140fc1bb8]` and PA `[0x140fc1b80]`;
* calls `HalpInterruptSetProcessorStartContext` (`0x4ce6c0`), which copies the
  OS's 0x5C0-byte per-AP start context to **`HalpLowStub + 0x90`**;
* calls the non-VP path through `HalDispatchTable`; the routine that performs
  the APIC start is `HalpApicStartProcessor` (`0x4f3900`; inferred link through
  the dispatch entry, since it has no direct callers), which sends:
  `INIT 0xC500` (`0x4f3961`), `INIT deassert 0x8500` (`0x4f397e`), then
  `vector = (start_eip & 0xFF000) >> 12` (`0x4f3985..0x4f3993`) and
  `STARTUP 0x600000 | vector` **twice** (`0x4f3998`, `0x4f39c8`).
* `start_eip` is `[0x140fc1b80]`, which `HalpInterruptBuildStartupStub`
  (`0x4e57ec`) set at boot from `MmGetPhysicalAddress([0x140fc1bb8])`
  (`0x4e5800..0x4e580c`, stored at `0x4e59d4`).  So the SIPI vector is
  **`HalpLowStubPhysicalAddress >> 12`**.

### 2.3 The low page is self-describing

`HalpInterruptBuildStartupStub` (`0x4e57ec`) builds the page once at boot in
26100.1:

* `memmove(base, 0x140023520, 0x67C)` (`0x4e5813..0x4e5826`) — the template
  copy length follows the build's block-1 offset (`0x67C` in 26100.1, `0x679`
  in 22000.556, §4.4);
* `memmove(base+0x6DA, HalpLMIdentityStub, 0x13)` (`0x4e58be`);
* patches the LGDT pseudo-descriptor base and the physical block pointers:
  `[base+0x0E] = PA + 0x18` (the LGDT base; limit `0x3F` at `+0x0C`),
  `[base+0x60] = PA + block1` (`0x4e58bb`), `[base+0x64] = 0x30`
  (`0x4e58ac`), `[base+0x66] = PA + block2` (`0x4e58fd`),
  `[base+0x6A] = 0x10` (`0x4e58ec`), `[base+0x70] = HalpLMStub` VA
  (`0x4e5912`), and **`[base+0x78] = HalpLowStub` VA, not PA** (`0x4e5907`:
  `mov [rax+0x78], rax` with `rax = [HalpLowStub]`, the kernel VA returned by
  `HalpMap`; §4.4);
* builds the page tables at `base+0x18`, `base+0x28`, `base+0x38`
  (`0x4e5921..0x4e5963`).

At the SIPI entry the CPU is in 16-bit real mode, so the five bytes
`E9 4D 06 00 00` are the **3-byte `jmp rel16`** `E9 4D 06` with displacement
`0x064D`: the target is **`+0x650`**, and the `00 00` at `+3`/`+4` is padding.
The stub at `+0x650` begins `FA 66 ...` (`cli;` then `sub eax,eax`); the CPU
executes `cli` first.  A 32-bit decode of the same five bytes gives `jmp rel32`
to `+0x652`, which reads the padding as displacement and is not what the
real-mode CPU executes.  In 26100.1 the stub at `+0x650` is:

```
FA 66 2B C0 8C C8 8E D8 66 C1 E0 04 66 8B F8 66 67 0F 01 15 0C 00 00 00
0F 20 C0 66 83 C8 11 0F 22 C0 B8 20 00 8E D8 66 67 FF 6F 60
```

(`cli; sub eax,eax; mov ax,cs; mov ds,ax; shl eax,4; mov edi,eax;
lgdt [0xc]; mov eax,cr0; or eax,0x11; mov cr0,eax; mov ax,0x20; mov ds,ax;
jmp [edi+0x60]` in 16-bit).  The next block at `+0x67C` (0x5E bytes) is the
32-bit protected/long-mode transition, and `+0x6DA` is `HalpLMIdentityStub`
(`mov edi,edi; mov rcx,[rdi+0x70]; mov rax,[rdi+0xa0]; mov rdi,[rdi+0x78];
jmp rcx`).  `HalpLMIdentityStub` is a **second, independent proof that `+0x78`
is a VA**: it loads `[rdi+0x78]` into `RDI` and jumps through `RCX`, so `+0x78`
is the kernel entry target, not a physical address.  The `+0x67C`/`+0x6DA`
block offsets are the 26100.1/19041/22621 layout; 22000.556 uses a 41-byte stub
and block offsets `+0x679`/`+0x6D7` shifted by
−3 (§4.4).  Checks must use the in-page pointer fields, never the absolute
offsets.

**Constant across APs — but "written once" is version-dependent.**  The page
and its globals are written only on boot paths in all five surveyed builds, and
no per-AP path writes `HalpLowStubPhysicalAddress`/`HalpLowStub`.  However:

* 22000.556, 22621.1105 and 26100.1 call `HalpInterruptBuildStartupStub`
  **once** (from `HalpInterruptBuildGlobalStartupStub`); the per-AP path
  copies only the 0x5C0-byte start context to `+0x90..+0x64F`, so the
  structural fields are untouched by AP starts;
* 19041.1 and 19041.2965 also call the builder from the **AP-start path** (it
  copies the 0x5C0 context itself), so its structural stores are re-executed
  per AP — with **identical PA/VA-derived values**.  The values are constant
  across APs in all five builds; that constancy, not a single execution, is
  what the cache depends on (§4.7).

**Not relocated:** no code writes `HalpLowStubPhysicalAddress` after boot; the
per-AP code recomputes only its cached copy from the same VA.

**Across boots:** `HalpAllocPhysicalMemoryEx` is a first-fit below 1 MiB, so
the same boot configuration will usually produce the same PA, but it is not an
architectural guarantee.  The cache is per boot.

---

## 3. Discoverable by inspection at the INIT exit?

The variable itself is not directly readable by the VMM: Linux's
`real_mode_header` pointer lives in kernel `.data` (reachable only through the
guest's direct map) and Windows' `HalpLowStubPhysicalAddress` lives in
ntoskrnl `.data` at `0x140fbf998` plus the KASLR slide.  What *is* directly
readable is the low-memory page they point at, and both pages carry enough
structure to be found without a capture; for Windows that claim is now limited
to validated 19041–26100 builds and gated as §4.6 describes.

### 3.1 Linux signature

The blob is a **header page at `P`**; the code page starts at
`text_start == trampoline_start == T == P + 0x1000` (32-bit **physical**
addresses after the boot relocation).  A candidate base `P` (page-aligned;
normally `P < 1 MiB`, see the caveats below) is checked as:

1. `u32[P+0] == u32[P+8] == T` and `T == P + 0x1000`; `u32[P+4]` (`ro_end`)
   is inside `[T, P+64K)`;
2. `T` is page-aligned (it is a separate page from the header);
3. the bytes at `T` begin `FA 0F 09 EA` (`cli; wbinvd; ljmpw`); its 4-byte
   far-jump operand follows, then at `T+8` the bytes
   `8C C8 8E D8 8E C0 8E D0` (`mov %cs,%ax; mov %ax,%ds; mov %ax,%es;
   mov %ax,%ss`) from `trampoline_64.S:60-70`;
4. the `ljmpw` operand is **self-referential**: `u16[T+4] == (T-P)+8` and
   `u16[T+6] == P>>4`.  This is the strongest Linux invariant found: it holds
   for every 64-bit version inspected from 3.10 to 7.4-rc6, because the boot
   relocation rewrites exactly that one 16-bit relocation at `+0x1006` on the
   real image.  It is far better than a byte-pattern match;
5. exactly one candidate, else refuse.

`VV = T >> 12 = (P >> 12) + 1` — the code page, **not** the header page.

**Caveats.**  `wbinvd` is still present in every released version inspected
(3.10 → 7.4-rc6); a removal series exists (Pasha Tatashin, Oct 2026) but is
**not merged**.  If it lands, the exact prologue breaks **safely** — zero
matches → refuse.  7.3.8+ can raise `realmode_limit` to 4G on
wakeup-mailbox/VTL/TDX platforms, so `P < 1 MiB` is not universal there (those
platforms do not use a SIPI); the Linux scan must be disabled there rather than
extended to 4G.  32-bit kernels have no `cli` in the prologue
(`0F 09 EA …`), so a `FA`-keyed scan finds zero — a safe refusal, but it should
be stated.  Only header fields `+0/+4/+8` are configuration-independent;
`trampoline_start64`/`trampoline_pgd` move with config/version (§1.1), and
`trampoline_start64` is not a SIPI target.  Any of these deviations produces
zero matches (or an out-of-range candidate) — a **refusal**, not a reason to
relax the invariant.

### 3.2 Windows signature

A candidate `P` (page-aligned, `P < 0xA0000`, the RAM part below the VGA/ROM
hole) is checked against the invariant table in §4.5.  The ranked rule for a
validated 19041–26100 build is:

1. `u32[P+0x0E] == P + 0x18` (the LGDT base; the exact self-PA derivative);
2. `u8[P+0] == 0xE9`, `u16[P+1] == 0x064D` (a **16-bit `jmp rel16`** to
   `P+0x650`; the `00 00` at `P+3` is padding), and the stub at `P+0x650`
   begins `FA 66 2B C0 8C C8 8E D8`;
3. `u16[P+0x64] == 0x30` and `u16[P+0x6A] == 0x10`;
4. `u32[P+0x60]` and `u32[P+0x66]` lie in `(P, P+0x1000)` and are `0x5E`
   apart (never compare them to absolute `P+0x67C`/`P+0x6DA`);
5. `u64[P+0x78]` is a canonical kernel VA (the page's mapped VA, **not** `P`);
6. `u64[P+0x70]` is a canonical kernel VA (`HalpLMStub`), corroborating;
7. exactly one candidate in the range, else refuse.

`VV = P >> 12`.

These are **structural** checks, but the only exact self-PA derivative is
`+0x0E == P+0x18`; `+0x60`/`+0x66` are `P`-plus-block-offset values whose block
offsets drift, and `+0x78` is a kernel VA unrelated to `P`.  The old rule
(`u64[P+0x78] == P`, an exact 44-byte stub, absolute `+0x67C`/`+0x6DA`) is
**forbidden**: it matches 0/5 surveyed builds (§4.4, §4.5).  Decoding the jump
as a 5-byte `jmp rel32` is also wrong: the real-mode CPU executes the 3-byte
`rel16` to `+0x650`.  The gate in §4.6 decides whether the scan may run at
all; it is a fast path, never the primary
source.

### 3.3 The scan test in the rig — synthetic page, plumbing only

The rig's host code scans `0 .. 0xA0000` in 4 KiB steps and prints
`count/first-PA`.  At boot, before any page is planted, it finds **0**; with one
Windows-shaped page at `0x9E000` it finds **1** at `0x9E000`; with a second,
fully valid decoy at `0x9D000` it finds **2**; after breaking the decoy's
`+0x78` "self-pointer" it finds **1** again:

```
scan0=00000000/00000000
scan1=00000001/0009E000
scan2=00000002/0009D000
scan1b=00000001/0009E000
```

**This test used a synthetic page, not a real Windows page.**  The page was
built to the layout this document asserted in its first revision — 44-byte stub
and `u64[P+0x78] == P` — and **no surveyed real build has that layout** (§4.4):
the real page stores `HalpLowStub`, a kernel VA, at `+0x78`, so it scores **0**
under the rig's `+0x78 == P` check; 22000.556 also fails the exact 44-byte stub
check.  The 0/1/2/1 result therefore proves the scanner's enumeration and
counting, the exactly-one rule, and the fallback plumbing.  It does **not**
prove that any real Windows build matches, and it must not be cited as a
compatibility test.  A mechanism test intended to validate a real layout must
be rebuilt with the corrected fields (`+0x0E`, `+0x60`, `+0x66`, the 16-bit
`jmp rel16` target `+0x650`, `+0x78` as a VA).

### 3.4 How safe is it, honestly?

* **Exactly one, or refuse.**  The OS's own page must be present in low memory
  at INIT (it is the SIPI target).  If the invariant is exact for that build,
  the real page is a match.  Any decoy then makes the count at least two, and
  the rule says **do not start any AP**.  A unique match therefore cannot be a
  wrong page *only if* the real page is one of the matches; that premise is
  exactly what layout drift breaks (§4.6).
* **Layout drift is the real risk.**  The Windows offsets are build-specific:
  22000.556 has a 41-byte stub and block offsets `+0x679`/`+0x6D7`; the
  exact-44-byte and absolute-`0x67C`/`0x6DA` rules fail there (§4.4).  A wrong
  invariant can yield zero candidates (safe: refuse/fall back), but the
  dangerous case is a real page yielding **0** while a single stale or forged
  page yields **1** — then "exactly one" returns the wrong page.  The invariant
  must be validated per build and the scan gated (§4.5, §4.6).
* **The guest can forge the page.**  A malicious guest that knows the
  hypervisor's invariant can plant a second valid page; the exactly-one rule
  turns that into a refusal, not a wrong start.  A guest that can *replace* the
  real page before its own AP bring-up can leave one forged match — the same
  drift/forgery hole; it is still a guest-integrity/availability failure, not a
  host escape.
* **Present/executable.**  The Windows page is mapped executable by the HAL
  (`HalpMap`) and the Linux trampoline is marked executable by
  `set_real_mode_permissions()` (`init.c:185-204`, `set_memory_x`); a scan that
  also walks the guest page tables and requires the candidate to be present,
  user/supervisor as appropriate, and executable is strictly stronger.  The
  rig reads physical memory directly and does not do this.
* **Never scan-and-jump on a partial match.**  A failed or multiple match must
  fall back to the cache (or the one-CPU pin), never to a guess.

**Verdict.**  The address is *discoverable* at the INIT exit in principle for
both OSes, and a full structural match plus the exactly-one rule is a sound
*fast path* **only for a validated build in 19041–26100**; the gate is §4.6.
It is **not** a version-independent mechanism, it cannot be used on pre-19041
(the low-stub code is not even in `ntoskrnl.exe` there), and it is not what I
would ship as the only source on an unknown target OS.  The cache below is
version-independent, needs no low-memory layout, and is what the Bochs proof
exercises.

---

## 4. Windows low-stub build survey (18 x64 builds)

This section is the evidence behind §2.3 and §3.2–§3.4, and the gate in §4.6.
Seventeen x64 `ntoskrnl.exe` builds were downloaded from
`gmh5225/ntoskrnl_file_collection` (GitHub, branch `main`); the eighteenth is
the local WinPE 26100.1 anchor whose PDB provides the symbols.  The binaries
were analysed offline and then deleted: **none is committed, copied into this
repo, or retained as an asset** — only sizes, SHA-256 hashes and conclusions
are recorded here.  All sizes/hashes were verified against the GitHub API
`size` field; the downloaded total was 158,781,688 B (151.4 MiB), under the
2 GiB cap.

### 4.1 Coverage boundary: pre-19041 is not analysable this way

The low-stub code — the real-mode stub, the 0x5E transition block, the
`HalpLMIdentityStub` bytes and the page-fill code — is **absent from
`ntoskrnl.exe` in every one of the 13 builds from 6.0.6001 through 18362**
(all sections searched, including `.rdata` and `.text`).  It appears first in
19041.1.  This is consistent with the HAL being merged into the kernel in
Windows 10 20H1; `hal.dll` is not in the collection, so the pre-19041 layout
could not be surveyed from this resource and is reported as **not analysable**,
not guessed.  Consequently the scan rule below is validated on the five
analysed builds 19041.1, 19041.2965, 22000.556, 22621.1105 and 26100.1, and
confirmed on four more (next paragraph).  The collection contains no
26100/26120/26200 file and no `hal.dll`; the 26100 anchors are local, not a
surveyed range.

A second, independent check used four x64 builds already on disk — 19041.3803,
22621.2861, 26100.1 and 26100.9457 — with public PDBs.  The low-stub layout is
**identical across all four**.  That is confirmation, not range coverage:
there is **no evidence** here for Windows 7/8.1, 32-bit x86, ARM64, Server
builds (for example 20348, whose build number lies inside the 19041–26100
numeric range), or post-26100 builds.  On these builds `hal.dll` is a
**forwarder stub** (`SizeOfCode = 0`; every export forwards to `ntoskrnl.*`),
which is why the kernel, not `hal.dll`, carries the low-stub code.

### 4.2 The 18 builds

| build | bytes | SHA-256 | source | low-stub code |
|---|---:|---|---|---|
| 6.0.6001.18000 | 4,694,072 | `ded8aec14cd227e577d119ca965a7038992022636d93eb00b55ebdd61729cf74` | collection | **absent** |
| 6.1.7601.17514 | 5,563,776 | `7fba129db114e8808a2ee5ae597f66176b7eb3c4077e0b5e9a3be3f74aa2e6a6` | collection | **absent** |
| 6.2.9200.16384 | 6,969,584 | `309d04e864809f20f23c1fbc77cd10de0d581b078b132281cdb6a1b7bdeb475a` | collection | **absent** |
| 6.3.9600.16384 | 7,416,160 | `6bc00d981b2931e5571e001aa30f1349104127d9f9888d834280f8edd44cc31a` | collection | **absent** |
| 10.0.10240.17443 | 8,011,616 | `01874987b02621824876a41fb3d3646f83ef8b66183b11413aa279da74fd015a` | collection | **absent** |
| 10.0.10586.0 | 7,477,600 | `bbbb647ad2f73cb0e968597e527e6334a8ee4c53e9845ca941bbbccc7d113699` | collection | **absent** |
| 10.0.14393.693 | 7,816,032 | `d4bc16b546838dd59d00f4c8fe87ce5d2ada41b10d57487628f909272ca360f5` | collection | **absent** |
| 10.0.14393.3686 | 7,785,720 | `7e50d19b89b4b29259625b58f5eb4696b37eef69820c2227ab2a19457187f836` | collection | **absent** |
| 10.0.15063.483 | 8,318,880 | `81e40fd0674ed4efe02ec2e6d596c50afd0326757bdad6b4884e0e03bbc4bc20` | collection | **absent** |
| 10.0.16299.15 | 8,592,280 | `fdf3472d58ddb404e91ced547ca96f872a8cd719db6ab5e00ef7715dff113cf6` | collection | **absent** |
| 10.0.17134.1 | 9,159,072 | `804e60c6dfa0591037b73cfacf7e2cd8eedfffa047ceffc050181289195fd352` | collection | **absent** |
| 10.0.17763.1 | 9,697,080 | `1bb29ea42923e145d74a74c802a46f5debcfcba218166e75503cf0f041760acb` | collection | **absent** |
| 10.0.18362.10000 | 9,917,752 | `ef5c9fe9790100663f22e2b14bd2cf564dc136d3a89258ab822cec586f378b02` | collection | **absent** |
| 10.0.19041.1 | 10,218,296 | `25b2a0d539085e598692fdb9deb52fd2e5877ebd702d638098c1194b087194aa` | collection | **present** |
| 10.0.19041.2965 | 10,865,536 | `eace65a06bab6b67461ed29783cde9367c3ddd2a31b2594c59d22d77460d4f4b` | collection | **present** |
| 10.0.22000.556 | 11,740,504 | `b8b5725dfc472528f9c003328d2320da03ad7f0eb409d53a8bcec1ceca969aa8` | collection | **present** |
| 10.0.22621.1105 | 11,994,448 | `2104395fbf7e239a881ae89cc39884424976772e0d389644a063f84e7e9d04d0` | collection | **present** |
| 10.0.26100.1 | 12,543,280 | `1cc3b103b25333ee2b79363bb898832a93576befd2e3a29817bd34cf7a3a102b` | local WinPE `BOOT.WIM` (anchor) | **present** |

Version strings are from the PE `VS_VERSIONINFO` resource.  "Present" means the
whole-image byte scan found the low-stub template/code; "absent" means zero hits
for every searched pattern (8-byte stub prefix, 44-byte stub, CR0 sequence,
`8C C8 8E D8`, `B8 20 00 8E D8`, `66 67 0F 01 15`, and the 19-byte
`HalpLMIdentityStub`).  All hashes are SHA-256.

### 4.3 Allocation, globals and writers (the five analysable builds)

RVAs into the image base `0x140000000`.  `P` = the low page's physical address.
"Writers" counts **store instructions** to the named global anywhere in the
image; all are boot-time.

| build | setup RVA | `HalpLowStubPhysicalAddress` | `HalpLowStub` | writers PA / VA | writer RVAs (PA; VA) |
|---|---|---|---|---|---|
| 19041.1 | `0x9be87c` | `0xc49db0` | `0xc49f10` | **1 / 1** | `0x9be9c0`; `0x9be9e0` |
| 19041.2965 | `0xa62700` | `0xc49e50` | `0xc49fb8` | **1 / 1** | `0xa62844`; `0xa62864` |
| 22000.556 | `0xb0d1b8` | `0xc4c098` | `0xc4c0a0` | **2 / 2** | `0x4e0180`, `0xb0d2fb`; `0x4e016c`, `0xb0d31b` |
| 22621.1105 | `0xb551c8` | `0xc61b98` | `0xc61ba0` | **2 / 2** | `0x4e8b1c`, `0xb5530c`; `0x4e8b08`, `0xb5532c` |
| 26100.1 | `0xbae2ec` | `0xfbf998` | `0xfbf9a0` | **2 / 2** | `0x4ce0de`, `0xbae4c1`; `0x4ce0ca`, `0xbae4e7` |

The allocation shape is identical in all five: a `cmp qword ptr [G], 0` guard,
one page requested (`r8d = 1`), highest acceptable address `0x100000`,
`HalpAllocPhysicalMemoryEx`, then a one-page `HalpMap`; `VV = PA >> 12` because
the AP path passes `start_eip` = PA to the SIPI routine, which computes
`(PA & 0xFF000 | 0x600000) >> 12` after rejecting an unaligned value.  19041.1
and 19041.2965 have **one** writer each; 22000.556, 22621.1105 and 26100.1 have
**two**, the second being the boot-time Hyper-V VP-start fallback in
`HalpInterruptBuildGlobalStartupStub` (guarded by `HalpHvVpStartEnabled()` and
`HalpLowStub == 0`; it does not execute on ordinary hardware).  No per-AP path
writes either global.

### 4.4 The page ABI (five analysable builds) and the two drifts

| field | 19041.1 | 19041.2965 | 22000.556 | 22621.1105 | 26100.1 |
|---|---|---|---|---|---|
| `E9` at 0 (16-bit `jmp rel16`), target | `+0x650` | `+0x650` | `+0x650` | `+0x650` | `+0x650` |
| real-mode stub start | `+0x650` | `+0x650` | `+0x650` | `+0x650` | `+0x650` |
| real-mode stub length | 44 | 44 | **41** | 44 | 44 |
| entry bytes at `+0x650` | `FA 66 2B C0 8C C8 8E D8` | same | same | same | same |
| block1 (32-bit block) | `+0x67C` | `+0x67C` | **`+0x679`** | `+0x67C` | `+0x67C` |
| block2 (identity stub) | `+0x6DA` | `+0x6DA` | **`+0x6D7`** | `+0x6DA` | `+0x6DA` |
| `u32` at `+0x0E` | `P+0x18` | `P+0x18` | `P+0x18` | `P+0x18` | `P+0x18` |
| `u32` at `+0x60` | `P+0x67C` | `P+0x67C` | `P+0x679` | `P+0x67C` | `P+0x67C` |
| `u16` at `+0x64` | `0x0030` | `0x0030` | `0x0030` | `0x0030` | `0x0030` |
| `u32` at `+0x66` | `P+0x6DA` | `P+0x6DA` | `P+0x6D7` | `P+0x6DA` | `P+0x6DA` |
| `u16` at `+0x6A` | `0x0010` | `0x0010` | `0x0010` | `0x0010` | `0x0010` |
| `u64` at `+0x70` | `HalpLMStub` VA | same | same | same | same |
| `u64` at `+0x78` | **page VA** | **page VA** | **page VA** | **page VA** | **page VA** |
| word exactly `== P` | **none** | **none** | **none** | **none** | **none** |
| max byte written | `0x6ED` | `0x6ED` | `0x6EA` | `0x6ED` | `0x6ED` |

The five bytes at `+0` are `E9 4D 06 00 00`.  Because the SIPI context is
16-bit real mode, this is the 3-byte `jmp rel16` `E9 4D 06` to `+0x650`; the
`00 00` at `+3`/`+4` is padding, and the `cli` at `+0x650` is executed.  A
32-bit decode (`jmp rel32` to `+0x652`) reads the padding as displacement and
is not the real-mode instruction.  `+0x0E` is the LGDT base (`P+0x18`, limit
`0x3F` at `+0x0C`).  None of the values the builder stores is exactly `P` in
any of the five; the page-table PFNs are `P`-derived but carry flag bits, so
they are not a bare `P` either.

**Drift 1 — 22000.556's real-mode stub is 41 bytes, and both block offsets
shift by −3.**  Its stub is

```
FA 66 2B C0 8C C8 8E D8 66 C1 E0 04 66 8B F8 66 0F 01 16 0C 00
0F 20 C0 66 83 C8 11 0F 22 C0 B8 20 00 8E D8 66 67 FF 6F 60
```

(`lgdt [0xc]` with a 16-bit operand) whereas 19041.1, 19041.2965, 22621.1105
and 26100.1 use `... 66 67 0F 01 15 0C 00 00 00 ...` (`lgdt [0xc]` with a
32-bit address override, 44 bytes).  The 3-byte difference is exactly the block
shift: block1 `+0x679` (not `+0x67C`), block2 `+0x6D7` (not `+0x6DA`),
`u32[P+0x60] = P+0x679`, `u32[P+0x66] = P+0x6D7`.  The 0x5E gap between the two
blocks is unchanged.  This is an encoding change, not a decode artifact.

**Drift 2 — the document's `+0x78` interpretation (and a 32-bit decode
artifact at offset 0).**  `+0x78` receives `HalpLowStub`, the page's **kernel
VA**, not its PA.  The store in 26100.1 is

```
0x1404e5900  48 8B 05 B1 C2 AD 00   mov rax, [0x140fc1bb8]
0x1404e5907  48 89 40 78            mov [rax+0x78], rax
0x1404ce0f9  48 8B 0D A0 18 AF 00   mov rcx, [0x140fbf9a0]   ; HalpLowStub
0x1404ce100  48 89 0D B1 3A AF 00   mov [0x140fc1bb8], rcx   ; cached copy
0x140bae4db  48 8B C8               mov rcx, rax             ; PA from alloc
0x140bae4e2  E8 95 43 73 FF         call HalpMap
0x140bae4e7  48 89 05 B2 14 41 00   mov [0x140fbf9a0], rax   ; VA, not PA
```

`0x140fbf9a0` is `HalpLowStub` (PDB), the return of `HalpMap`; `+0x78` is a
copy of it.  The same `mov [reg+0x78], reg` with the VA register appears in all
five builders (19041.1 `0x343469`, 19041.2965 `0x3a0df9`, 22000.556 `0x3b8a3f`,
22621.1105 `0x3dd8ef`, 26100.1 `0x4e5907`).  `u64[P+0x78] == P` therefore
matches **0 of 5** builds.  The first survey also reported the offset-0 jump as
a 5-byte `jmp rel32` to `+0x652`; the real-mode instruction is the 3-byte
`jmp rel16` to `+0x650` (see above), so a scanner that decodes five bytes is
off by two and includes the padding.  That is a decode error in the first
survey, not a layout drift; the document's original `jmp 0x650` was right.

The survey read static binaries and disassembly, not a live Windows boot;
runtime values and page-table presence were not observed (§8).

### 4.5 Invariants ranked by coverage; forbidden checks

"Coverage" is the five analysable builds.  A high rank means a stronger
identifier on those builds, not a licence to run the scan outside the gate.

| # | invariant | coverage | accidental false positive requires / note |
|---|---|---|---|
| 1 | `u32[P+0x0E] == P + 0x18` | **5/5** | the only exact self-PA derivative; a page would need its own address+0x18 at `+0x0E`; best single test |
| 2 | `u8[P] == 0xE9`, `u16[P+1] == 0x064D` (**16-bit `jmp rel16`** to `P+0x650`), `FA 66 2B C0 8C C8 8E D8` at `P+0x650` | **5/5** | the 3-byte jump plus the stub entry; guest-forgeable |
| 3 | `u16[P+0x64] == 0x30` and `u16[P+0x6A] == 0x10` | **5/5** | two exact unaligned constants (far-jump ABI); guest-forgeable |
| 4 | `u32[P+0x60]`, `u32[P+0x66]` in `(P, P+0x1000)` and `0x5E` apart | **5/5** | two in-page physical pointers with the exact block gap; absolute offsets drift, the gap does not |
| 5 | `u64[P+0x78]` is a canonical kernel VA | **5/5** | corroborating; it is the page's mapped VA, **not** tied to `P` |
| 6 | `u64[P+0x70]` is a canonical kernel VA (`HalpLMStub`) | **5/5** | corroborating |
| 7 | page present + executable in the current guest page tables | **not proved** | needs a page-table walk; `HalpMap` maps it, but the BSP's CR4/CR3 at INIT was not inspected |
| 8 | a word exactly equal to `P` | **0/5** | never matches a real build; forbidden |

**Forbidden checks — must not appear in any scan implementation:**

* **`u64[P+0x78] == P`**, or any rule that says the page stores its own
  physical address at `+0x78`.  0/5: `+0x78` is the kernel VA returned by
  `HalpMap`, so the real 26100.1 page scores 0 on this test.
* **An exact 44-byte stub match at `+0x650`.**  Fails 22000.556 (a 41-byte
  stub); check only the 3-byte jump at `+0` and the stub entry bytes at
  `+0x650`.
* **Absolute `u32[P+0x60] == P+0x67C` or `u32[P+0x66] == P+0x6DA`.**  Fails
  22000.556 (`P+0x679`/`P+0x6D7`); use "in `(P, P+0x1000)`, `0x5E` apart".
* **A 5-byte `jmp rel32` decode to `+0x652`.**  The SIPI context is 16-bit;
  the instruction is `E9 4D 06` (`jmp rel16`) to `+0x650`, and `00 00` at
  `+3` is padding.

Ranked recommendation for a gated fast path on a validated 19041–26100 build:

1. `P` page-aligned, `P < 0xA0000`;
2. `u32[P+0x0E] == P+0x18`;
3. `u8[P] == 0xE9`, `u16[P+1] == 0x064D` (→ `P+0x650`), and the stub entry
   `FA 66 2B C0 8C C8 8E D8` there;
4. `u16[P+0x64] == 0x30`, `u16[P+0x6A] == 0x10`;
5. `u32[P+0x60]`, `u32[P+0x66]` in-page and `0x5E` apart;
6. `u64[P+0x78]` is a canonical kernel VA;
7. exactly one candidate, else refuse.

That is a strong rule, but it is only validated on the five analysed builds
plus the four confirmations, and only once the gate below admits the build.

### 4.6 The gate: 19041–26100 fast path only, cache primary

The scan may run **only** when all of these hold; otherwise it must not run:

1. the guest is **x64 Windows desktop, build 19041 through 26100**.  Pre-19041,
   32-bit x86, ARM64, Windows 7/8.1 and post-26100 builds refuse.  A Server
   build such as 20348 also refuses even though its number is inside that
   range — it is not one of the validated desktop builds;
2. that exact build is known and validated against §4.5 — an unknown or
   unvalidated build refuses even inside the range;
3. the exit is **not** an S3 resume/rebuild boundary (invalidate the cache and
   refuse the scan there);
4. the scan returns **exactly one** candidate and every §4.5 check holds.

If any condition fails — pre-19041, unknown build, S3 resume, zero matches,
multiple matches, partial match — the scan **refuses** and control falls back
to the **one-capture cache** (§5), or to the one-CPU pin if no capture is
available.  The scan must never start an AP at a guessed address.  The
one-capture cache is the **primary, version-independent mechanism**; the scan
is a latency optimisation for a validated build only.

**Residual risk: "exactly one else refuse" does not cover layout drift.**
Exactly-one closes the accidental or guest-planted duplicate (count 2 → refuse)
and the zero-match case (refuse), but not the case that matters: **the real
page matches zero and a stale or forged page matches one**, so the scan returns
the wrong page.  It also does not cover builds outside the validated set,
where the rule was never checked, nor a guest that can suppress or alter the
real page before its own AP bring-up.  A wrong start is a guest AP executing
guest bytes in the guest's own VM (guest integrity/availability, not a host
escape), but it violates the never-guess rule and must be refused.  The Linux
signature (§3.1) is a separate fast path for Linux, with its own coverage
caveats; the Windows 19041–26100 gate above does not validate it, and it still
needs per-version validation and the same zero/multiple refusal.

### 4.7 "Written once" is version-dependent; what the cache depends on

The globals are boot-only in all five, and no per-AP path writes them.  But the
*builder's placement* differs:

* 22000.556, 22621.1105 and 26100.1 call the builder **once**, from
  `HalpInterruptBuildGlobalStartupStub`; the per-AP path copies only the
  0x5C0-byte context to `+0x90..+0x64F`, so the structural fields are written
  once and never touched again.
* 19041.1 and 19041.2965 also call the builder from the **AP-start path**; it
  copies the 0x5C0 context itself, so its structural stores are re-executed per
  AP — with **identical PA/VA-derived values**.

"The page is built exactly once" is therefore true only for 22000+/26100.  What
the cache depends on is weaker and true in all five: the structural values the
AP path needs (`HalpLowStubPhysicalAddress`, the page VA and the `P+block`
fields) are **constant across all APs of a boot**.  That is why a single
capture (or a single scan) suffices; it does not require that the builder
execute once.

---

## 5. The cache design (the production mechanism)

**Capture once.**  The BSP is a guest; at any exit we can read the physical
ICR (`0xFEE00300`) in the host.  Capture `VV` at the first exit that satisfies
all of:

* an AP of this boot has taken `#VMEXIT(INIT 0x63)` and is parked
  (`InitSeen`, our Phase A state), and
* the ICR delivery mode is STARTUP (`bits 10:8 == 101b`, level bit 14 set),
  and
* the vector (`bits 7:0`) is not zero and not 0xFF.

Store `VV` once, with the low page's first bytes/hash as a guard.

**Reuse for every later AP.**  At each later AP's `#VMEXIT(INIT)`, mark the AP
waiting; at the next BSP exit start it at `cached_VV << 12` (R_INIT, clear the
INIT intercept, `CS.base = VV<<12`, `RIP = 0`, VMRUN; the pending INIT becomes
`#SX` and the `#SX` gate lands at `VV<<12`).  This is the Phase A tail; only
the source of `VV` changes.

**Assumptions, and why they hold.**

1. *Same address for all APs in the boot.*  Proved above: one Linux blob, one
   Windows page, one `trampoline_start`/`HalpLowStubPhysicalAddress` read per
   AP.
2. *The value is still valid when a later AP starts.*  The page is not
   relocated and not freed; Linux's blob is in the reserved low memory and
   Windows' page is a HAL allocation.  S3 resume is the one exception: the OS
   re-runs AP bring-up and may rebuild the structures; the cache must be
   invalidated at an S3/resume boundary (the existing Phase A launch is at
   `ExitBootServices`; S3 has its own path).
3. *An exit arrives after the SIPI.*  This is the real-time assumption.  Linux
   sends `num_starts = 2` STARTUPs (`smpboot.c:749`) and Windows sends two
   (`HalpApicStartProcessor`), and both then wait for the AP; the ICR holds
   `VV` until the next ICR write.  A timer/IPI/HLT/IO/CPUID exit in that
   window is enough.  "One lucky exit covers the machine" is exactly this: the
   OS sends two SIPIs per AP and the capture is per boot, not per AP.
4. *No second capture is required.*  A later ICR read is a **check**, not a
   source: if it disagrees with the cache, fail closed (do not start an AP).
   A design that never reads again is possible (the rig does that for AP2) but
   the check is cheap and is the recommended mismatch detector.

**Failure detection.**

* Capture exit without a STARTUP in the ICR → do not latch; keep waiting for
  the next exit; the APs stay parked.
* Later STARTUP disagrees with the cache → fail closed (`[AP-FAIL]`, no AP
  started at a wrong address); never overwrite the cache silently.
* No capture at all before the OS times out → keep the APs parked and fall
  back to the one-CPU pin (the shipped behaviour) or, if the exact-one scan
  is available and validated, use it; **never** start at a guess.

**Cost.**  One ICR read per boot in the common case; zero added exits (the
capture rides an exit that already happened), versus the DR7 route's 3 `#DB`
per AP and the NMI doorbell's extra `#VMEXIT`.

---

## 6. Bochs proof of the cache design

### 6.1 Rig

The rig uses three CPUs because the task asks for the 2-CPU AP#1 start *and*
the second-AP cache reuse; the AP1 half alone is the 2-CPU proof, and CPU2 is
added only to show the cached start with no second capture.

`tools/ap-trampoline/apcache.asm` (5,341 B stage 2, loaded at `0x8000` by the
same 16-sector boot sector as the DR7 rig), 1.44 MiB image
`tmp\ap-trampoline\rig\apcache.img` SHA256
`8B4076E42B80CD130EBFC880E2AC0E1E823F98AC0224607F34F9224BC19F9B20`,
Bochs as above.  The image and its log stay under the workspace's `tmp\` on
`C:`: Bochs is a child process and cannot open a path outside the workspace
(`AGENTS.md`, "Environment traps"), even though the build tree itself belongs on
`G:`.  Three CPUs:

* CPU0: the OS, a 32-bit flat SVM guest (VMCB0, HLT intercepted only);
* CPU1/CPU2: parked APs in real-mode VMCBs (INIT+HLT intercepted), entered by
  the boot SIPIs `0x07` / `0x0B`, each waiting on its own `VV` flag;
* the `#SX` gate is an IVT[30] handler that far-returns to `VV<<8:0`, so the
  AP lands at `VV<<12`.

The guest sequence is the two-AP OS: INIT AP1 → wait for AP1's
`#VMEXIT(INIT)` → STARTUP `0x68F` → HLT; the BSP host captures the ICR and
resumes; then INIT AP2 → wait → STARTUP `0x68F` → HLT; the BSP host uses the
cache and **does not read the ICR**; AP2 starts at the cached `VV`; the guest
waits for both AP HLT exits and writes its final marker.

### 6.2 The measured exit sequence

From `docs/logs/svm-ap-trampoline-cache.txt`:

```
scan0=00000000/00000000
scan1=00000001/0009E000
scan2=00000002/0009D000
scan1b=00000001/0009E000
APs parked in their VMCBs
entering the OS guest
  exit=0x00000078  capture icr=0x0000068F
X
  exit=0x00000078 X cache hit vv=0x0000008F
  exit=0x00000078  seq=0x00000063,00000078,00000078,00000063,00000078,00000078,00000078
  icr1=0x0000068F  icr_reads=0x00000001  captures=0x00000001
  vv1=0x0000008F  vv2=0x0000008F  ap_exits=0x00000063/00000078/0x00000063/0x00000078
  marker=0x5A5A5A5A  appmark=0x000000A5  done=0x00000001/00000001
PASS - one ICR capture, AP1 and AP2 at VV<<12, AP2 from cache
```

The `seq` is read left to right as: AP1 `#VMEXIT(INIT 0x63)`; BSP HLT exit
`0x78` (capture); AP1 HLT exit `0x78`; AP2 `#VMEXIT(INIT 0x63)`; BSP HLT exit
`0x78` (cache hit, no ICR read); AP2 HLT exit `0x78`; BSP final HLT exit
`0x78`.  `X` is the `#SX` gate on each AP (the pending INIT redirect), printed
by the gate itself.  `icr_reads=1`, `captures=1`: the second AP's start used
the cached `0x8F` and never touched the ICR.

The model timeline (`docs/logs/svm-ap-trampoline-timeline.txt`) corroborates
it:

```
03599232836i[APIC1 ] Deliver INIT IPI
03603766152i[APIC1 ] Deliver Start Up IPI
03603766152i[CPU1  ] CPU 1 started up at 0700:00000000 by APIC
03603766217i[APIC2 ] Deliver INIT IPI
03606299540i[APIC2 ] Deliver Start Up IPI
03606299540i[CPU2  ] CPU 2 started up at 0B00:00000000 by APIC
03606299881i[APIC1 ] Deliver INIT IPI
03606299886i[APIC1 ] Deliver Start Up IPI
03606299886i[CPU1  ] CPU 1 started up by APIC, but was not halted at that time
03606300272i[CPU1  ] SVM INIT Redirect to #SX
03606300291i[APIC2 ] Deliver INIT IPI
03606300307i[APIC2 ] Deliver Start Up IPI
03606300307i[CPU2  ] CPU 2 started up by APIC, but was not halted at that time
03606300913i[CPU2  ] SVM INIT Redirect to #SX
```

The first two SIPIs are the rig parking the APs.  The OS's SIPIs are the ones
immediately followed by "not halted at that time" (the AP was already in our
host start path, not in architectural INIT) and then `SVM INIT Redirect to
#SX`.  The APs' HLT exits (`0x78`) are the two `done` flags.

### 6.3 What this proves, and what it does not

**Proved in Bochs.**  A STARTUP already in the ICR is captured at an ordinary
HLT exit of the BSP (no ICR trap, no DR7, no NMI); `VV = 0x8F`; the parked AP
starts at `0x8F000`, writes its marker and HLTs; the second AP starts at the
same `0x8F000` from the cache with `icr_reads` still 1 and `captures` still 1;
the one-capture-per-boot sequence has the expected `0x63/0x78/0x78` order.

**Not proved.**  No K8/K10 board; Bochs' SVM and APIC models are not silicon.
The capture exit is a HLT chosen by the rig; a production OS will usually
provide a timer/IPI/other exit instead, and the window is the OS's own
INIT-to-SIPI wait.  The scan test used a synthetic page built to this
document's old layout (`+0x78 == P`, 44-byte stub), not a real Windows
quiescent low memory; no surveyed build has that layout (§4.4), so it proves
the scanner plumbing only.

---

## 7. What a K8/K10 board must confirm

1. The Windows HAL really allocates the low stub below 1 MiB on that board and
   `HalpLowStubPhysicalAddress` really equals that page's PA (the
   `HalpAllocPhysicalMemoryEx` highest `0x100000` path); the SIPI vector really
   is `PA >> 12` on the board's HAL build.
2. The Linux trampoline really lands below 1 MiB (or within the 7.3.8+
   `realmode_limit` on a non-SIPI platform) and `real_mode_header` is
   reachable at `__va(mem)`; `trampoline_start` is `P+0x1000` and page-aligned,
   and the native SIPI vector is `(P>>12)+1`.  `trampoline_start64` is the
   wakeup-mailbox entry, not a SIPI target, and is not page-aligned.
3. Nothing rewrites/reallocates the page between the first and last AP of a
   boot (including after an S3 resume, where the OS re-runs AP bring-up; the
   cache must be invalidated there).
4. The capture exit actually occurs after the SIPI in a real boot (timer,
   IPI, HLT, IO or CPUID exit) and the ICR still holds the STARTUP at that
   exit; measure the window on the board.
5. A later AP's ICR read either agrees (cache hit) or the path fails closed;
   the first capture never arriving leaves the APs parked and the OS's own
   timeout is the symptom to measure.
6. If the scan fast path is enabled: the board's OS is an x64 desktop build in
   19041–26100 that has been validated, every §4.5 invariant (including the
   16-bit jump decode) matches, the exactly-one rule is enforced, S3 refuses,
   and a planted decoy yields a refusal (not a start).

---

## 8. Proved vs inferred

| claim | state |
|---|---|
| Linux `real_mode_header` is set once in `reserve_real_mode()` and the blob is copied once in `setup_real_mode()` | **proved by source** (6.10.14 `init.c`, `realmode.h`) |
| Linux blob is a header page at `P` with code at `T=P+0x1000`; native SIPI `VV=(P>>12)+1`; two STARTUPs | **proved by source** (`smpboot.c:749,880,936`) **and a real 6.18.35 image** |
| Linux prologue is self-referential: `u16[T+4] == (T-P)+8`, `u16[T+6] == P>>4` | **proved by real-image inspection**, every 64-bit version 3.10–7.4-rc6; strongest Linux invariant |
| Linux `trampoline_start64` is the wakeup-mailbox entry — not page-aligned, not a SIPI target | **proved by the 6.18.35 image + `smpboot.c:885,931`** |
| `wbinvd` still in the prologue; 7.3.8+ `realmode_limit` can be 4G; 32-bit has no `cli` | **proved by source/series**; each makes the scan refuse safely (zero match) |
| Windows `HalpLowStubPhysicalAddress` has one or two writers, all boot-time | **proved by disassembly** (whole-image RIP-relative scan + callers) |
| Windows SIPI vector = `HalpLowStubPhysicalAddress >> 12`, two STARTUPs | **proved by disassembly** (`HalpApicStartProcessor`, `HalpInterruptStartProcessor`) |
| Windows page: `+0x78` is `HalpLowStub` **VA** (not PA), `+0x60`/`+0x66` are block PAs, `+0x0E = P+0x18` | **proved by disassembly 5/5** plus the identity stub's `[rdi+0x78] → RDI` |
| Windows offset-0 jump is a 3-byte 16-bit `jmp rel16` to `+0x650`; `00 00` is padding | **proved by the encoding in the real-mode SIPI context, 5/5** |
| 18-build survey: low-stub code absent 6.0–18362, present 19041+ | **proved by whole-image scan**; the pre-19041 location in `hal.dll` is inferred |
| 22000.556 has a 41-byte stub and block offsets shifted by −3 | **proved by disassembly** |
| Four extra builds (19041.3803, 22621.2861, 26100.1, 26100.9457) have identical layout | **proved by independent inspection**; no evidence beyond x64 desktop |
| The rig's 0/1/2/1 scan test | **synthetic page**; proves scanner plumbing, not any real-build match |
| A full structural scan plus exactly-one is safe | **inferred**; gated fast path only, with the drift/forgery residual risk of §4.6 |
| The cache works and needs one capture per boot | **proved in Bochs** (above); not silicon |
| Cross-boot address stability | **not proved**; likely deterministic first-fit, not an architectural guarantee |

---

## 9. Reproduction

```powershell
# stage 1 (boot.asm) + stage 2 (apcache.asm) -> 1.44 MiB floppy image in the
# workspace tmp\ (on C:, where Bochs can open it)
powershell -NoProfile -ExecutionPolicy Bypass -File tools\ap-trampoline\build.ps1 `
    -Nasm <copy of tools\nasm-3.02\nasm.exe> `
    -OutDir <workspace>\tmp\ap-trampoline\rig
# reproduces apcache.img
#   SHA256 8B4076E42B80CD130EBFC880E2AC0E1E823F98AC0224607F34F9224BC19F9B20
# and apcache.bin
#   SHA256 64794605B9FD6ACEC7E6F29B7AD5D03411025D3829802F8DD7BCCB055529AF74
# bochsrc: cpu count=3 model=turion64_tyler ips=1e9, floppy, nogui,
# port_e9_hack=1, panic/error=report, log=<file>
G:\ri2\bochs-svm\bochs\obj-release\bochs.exe -q -f tools\ap-trampoline\apcache.bochsrc
```

The rig's own source is `tools/ap-trampoline/apcache.asm`; the log is
`docs/logs/svm-ap-trampoline-cache.txt`; the Bochs timeline is
`docs/logs/svm-ap-trampoline-timeline.txt`.

## History notes

* This investigation is dated 2026-12-10.  It ran on branch
  `task/ap-trampoline` at `7b78d5b`, based on `origin/master` `624ded3` (the
  merge of `task/ap-park-phase-a`).
* At the time the Bochs series was the 16 patches; patch 0017 (2026-12-12)
  made it 17.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 97dac2c | docs: the Bochs series is seventeen patches everywhere, and NVMe is proved in the model |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-11 | 4ba351b | svm: resolve a parked AP's VV by scan, then cache, then capture, then pin |
| 2026-12-11 | 2c28355 | docs: correct the eight stale claims AGENTS.md points a new agent at |
| 2026-12-10 | b1e12ad | docs(svm): correct three factual errors in AP trampoline analysis |
| 2026-12-10 | 7b78d5b | docs(svm): the AP trampoline is a per-boot constant; cache VV once |
