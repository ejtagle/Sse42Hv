# The AP trampoline address: per-boot constant, and findable at the INIT exit?

Date: 2026-12-10.  Worktree `tmp/ap-trampoline/repo` (detached at `origin/master`
`624ded3`, the merge of `task/ap-park-phase-a`).  Linux source: kernel 6.10.14
files fetched from `gregkh/linux v6.10.14` into `E:\ap-trampoline\linux`.
Windows: `ntoskrnl.exe` and `hal.dll` from the WinPE `BOOT.WIM`
(`work\duet\winpe\SOURCES\BOOT.WIM`), SHA256 equal to
`symbols/manifest.json`: ntoskrnl `1cc3b103...a102b`, hal
`6f8ec8f2...a5bb`; PDB `symbols/ntkrnlmp.pdb/B6CDAA3A...1`.  Bochs: the
16-patch local build `E:\dr7-icr\bochs-build\bochs-src\bochs\obj-release\bochs.exe`,
2,686,464 B, SHA256 `2A2B63534AE9B41FECEEA608D77AD40F3A1D6E0391BF8530B14D0741B53C3264`,
`BX_SUPPORT_SVM=1`, `turion64_tyler`, 3 CPUs, `ips=1e9`.  No product code was
changed; `SSE42HV_SVM_BACKEND` remains 0, the refusal is untouched, the shipped
image remains 0 SVM instructions and the launch image 8 (the merged baseline,
`docs/SVM_AP_PHASE_A.md` §4), and the Bochs series remains the 16 patches.

**One-line answer.**  Both operating systems place **one** trampoline in low
memory per boot and never move it: Linux `real_mode_header`/
`real_mode_header->trampoline_start` (the task's old name `trampoline_base`);
Windows `HalpLowStub` / `HalpLowStubPhysicalAddress`.  The address is therefore
constant across every AP of a boot, and it is **discoverable at our
`#VMEXIT(INIT)` by inspection**: Windows' stub page is *self-describing* (it
stores its own physical address at `+0x78`, and the two block addresses at
`+0x60`/`+0x66`), and Linux's header page is self-consistent (its `text_start`,
`trampoline_start`, `trampoline_start64` and `trampoline_pgd` fields are
physical addresses inside the same sub-1 MiB allocation) plus a fixed 16-bit
trampoline prologue.  A scan is safe only under a strict **exactly-one-match**
rule and a full structural match; because the exact layout is build-specific
and the target OS build is not pinned here, the **production mechanism remains
the one-capture cache**: capture `VV` once at the first opportunistic exit that
sees the STARTUP in the ICR, reuse it for every later AP, fail closed on any
disagreement, and never guess.  The Bochs proof below is that cache design
(three CPUs, one ICR read and one capture in the whole run; AP1 and AP2 both
start at `VV<<12`, AP2 from the cache).

---

## 1. Linux: the variable, where it is written, and why it is constant

### 1.1 Names, in 6.10.14

`trampoline_base` no longer exists as a kernel variable in 6.10.  The per-boot
object is the **real-mode blob**, and the one global pointer to it is
`real_mode_header`:

* `arch/x86/realmode/init.c:14` — `struct real_mode_header *real_mode_header;`
* `arch/x86/include/asm/realmode.h:18-41` — the structure.  The SMP fields are
  `u32 text_start; u32 ro_end; u32 trampoline_start; u32 trampoline_header;
  u32 trampoline_start64; u32 trampoline_pgd;`.
* `arch/x86/include/asm/realmode.h:89-92` — `set_real_mode_mem()`:
  `real_mode_header = (struct real_mode_header *) __va(mem);`.

`trampoline_start` is a **page-aligned symbol inside that blob**
(`arch/x86/realmode/rm/trampoline_64.S:60-61`, `.balign PAGE_SIZE` then
`SYM_CODE_START(trampoline_start)`), and the blob base is page-aligned
(`memblock_phys_alloc_range(..., PAGE_SIZE, ...)`), so
`real_mode_header->trampoline_start` is a page-aligned physical address.

### 1.2 Where it is written

* `reserve_real_mode()` (`init.c:46-68`) allocates
  `real_mode_size_needed()` bytes, page-aligned, in `[0, 1 MiB)`:
  `memblock_phys_alloc_range(size, PAGE_SIZE, 0, 1<<20)`; on success
  `set_real_mode_mem(mem)` stores `real_mode_header = __va(mem)`.  The comment
  in the source is explicit: *"Has to be under 1M so we can execute real-mode
  AP code."*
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
the AP bring-up only reads `real_mode_header->trampoline_start`.

### 1.3 What the AP path does with it

`arch/x86/kernel/smpboot.c:880`:

```c
unsigned long start_ip = real_mode_header->trampoline_start;
...
if (apic->wakeup_secondary_cpu_64)
    start_ip = real_mode_header->trampoline_start64;
```

and `wakeup_secondary_cpu_via_init()` (`smpboot.c:731-...`) writes
`apic_icr_write(APIC_DM_STARTUP | (start_eip >> 12), phys_apicid)`.  So the
SIPI vector is `trampoline_start >> 12` (or `trampoline_start64 >> 12` on an
APIC driver with the 64-bit wakeup).  `num_starts` is 2 for an integrated APIC
(`smpboot.c:749`), so Linux sends **two** STARTUPs per AP; the ICR holds the
same vector across both.

**Constant across APs:** the same `real_mode_header->trampoline_start` is read
for every `do_boot_cpu()`; nothing in `native_kick_ap`/`do_boot_cpu` writes it.
**Not relocated:** no code after `setup_real_mode()` copies or moves the blob.

**Across boots:** `memblock_phys_alloc_range` is first-fit from the bottom of
the `[0, 1 MiB)` range, so with the same kernel, firmware memory map and
command line it will usually return the same address.  That is a property of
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

`HalpInterruptBuildStartupStub` (`0x4e57ec`) builds the page once at boot:

* `memmove(base, 0x140023520, 0x67C)` (`0x4e5813..0x4e5826`);
* `memmove(base+0x6DA, HalpLMIdentityStub, 0x13)` (`0x4e58be`);
* patches the physical pointers:
  `[base+0x60] = PA + 0x67C` (`0x4e58bb`), `[base+0x64] = 0x30`
  (`0x4e58ac`), `[base+0x66] = PA + 0x6DA` (`0x4e58fd`),
  `[base+0x6A] = 0x10` (`0x4e58ec`), `[base+0x70] = HalpLMStub` VA
  (`0x4e5912`), **`[base+0x78] = PA`** (`0x4e5907`);
* builds the page tables at `base+0x18`, `base+0x28`, `base+0x38`
  (`0x4e5921..0x4e5963`).

The first five bytes of the template are `E9 4D 06 00 00` (`jmp 0x650`).
The 44-byte real-mode stub at `+0x650` is exactly:

```
FA 66 2B C0 8C C8 8E D8 66 C1 E0 04 66 8B F8 66 67 0F 01 15 0C 00 00 00
0F 20 C0 66 83 C8 11 0F 22 C0 B8 20 00 8E D8 66 67 FF 6F 60
```

(`cli; sub eax,eax; mov ax,cs; mov ds,ax; shl eax,4; mov edi,eax;
lgdt [0xc]; mov eax,cr0; or eax,0x11; mov cr0,eax; mov ax,0x20; mov ds,ax;
jmp [edi+0x60]` in 16-bit).  The next block at `+0x67C` (0x5E bytes) is the
32-bit protected/long-mode transition, and `+0x6DA` is `HalpLMIdentityStub`
(`mov edi,edi; mov rcx,[rdi+0x70]; mov rax,[rdi+0xa0]; mov rdi,[rdi+0x78];
jmp rcx`).  The per-AP path overwrites only `+0x90..+0x64F` (the 0x5C0-byte
start context), so the self-describing fields survive every AP start.

**Constant across APs:** the page is allocated once, its self-PA and block-PA
fields are written once, and every AP's `start_eip` is that same PA.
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
structure to be found without a capture.

### 3.1 Linux signature

The blob starts with `struct real_mode_header` at the allocation base; the
fields are 32-bit **physical** addresses after the boot relocation.  A
candidate base `P` (page-aligned, `P < 1 MiB`, so `real_mode_header`,
`trampoline_start`, `trampoline_start64` and `trampoline_pgd` are all directly
readable) is checked as:

1. `u32[P+0]` (`text_start`) is page-aligned and lies in `[P, P+64K)`;
2. `u32[P+4]` (`ro_end`) is inside the same range and `>= text_start`;
3. `u32[P+8]` (`trampoline_start`) is page-aligned and in `[text_start, P+64K)`;
4. `u32[P+0x10]` (`trampoline_start64`) and `u32[P+0x14]`
   (`trampoline_pgd`) are page-aligned and in the same range;
5. the bytes at `trampoline_start` begin with the fixed 16-bit prologue
   `FA 0F 09 EA` (`cli; wbinvd; ljmpw`), the far jump's operand, and then
   `8C C8 8E D8 8E C0 8E D0` (`mov %cs,%ax; mov %ax,%ds; mov %ax,%es;
   mov %ax,%ss`) from the `trampoline_start` source
   (`trampoline_64.S:60-70`).

`VV = trampoline_start >> 12`.

### 3.2 Windows signature

A candidate `P` (page-aligned, `P < 0xA0000`, the RAM part below the VGA/ROM
hole) is checked as:

1. `[P+0] == E9 4D 06 00 00`;
2. `u32[P+0x60] == P + 0x67C`;
3. `u16[P+0x64] == 0x0030`;
4. `u32[P+0x66] == P + 0x6DA`;
5. `u16[P+0x6A] == 0x0010`;
6. `u64[P+0x78] == P` (the page's own physical address);
7. the 44-byte code at `+0x650` matches the expected stub prologue (or, for a
   version-tolerant check, a `near jmp` at `+0` whose target is `+0x650` and a
   canonical kernel VA in `[P+0x70]`).

`VV = P >> 12`.

Both signatures are **structural**, not byte-pattern heuristics: the value the
page stores at `+0x78` is its own physical address, and at `+0x60`/`+0x66` the
physical addresses of its own blocks.  A page of ordinary low memory cannot
satisfy that by accident.

### 3.3 The scan test in the rig

The rig's host code scans `0 .. 0xA0000` in 4 KiB steps with the checks above
and prints `count/first-PA`.  At boot, before any page is planted, it finds
**0**; with one Windows-shaped page at `0x9E000` it finds **1** at `0x9E000`;
with a second, fully valid decoy at `0x9D000` it finds **2**; after breaking
the decoy's `+0x78` self-pointer it finds **1** again:

```
scan0=00000000/00000000
scan1=00000001/0009E000
scan2=00000002/0009D000
scan1b=00000001/0009E000
```

This is a **mechanism test**: the page is built to the layout recovered from
`ntoskrnl` (and the code page is a copy of the real 44-byte prologue), not a
capture of a real Windows boot.  It proves the scanner and the exactly-one
rule; it does not prove that a particular Windows build's page matches.

### 3.4 How safe is it, honestly?

* **Exactly one, or refuse.**  The OS's own page must be present in low memory
  at INIT (it is the SIPI target).  If the invariant is exact for that build,
  the real page is a match.  Any decoy then makes the count at least two, and
  the rule says **do not start any AP**.  A unique match therefore cannot be a
  wrong page unless the real page failed to match *and* a decoy did — i.e. the
  layout drifted.
* **Layout drift is the real risk.**  The Windows offsets and the Linux header
  fields are version-specific.  A wrong invariant yields zero candidates
  (safe: fall back), but a partially matching layout could in principle yield a
  single wrong candidate.  The invariant must be validated per OS build.
* **The guest can forge the page.**  A malicious guest that knows the
  hypervisor's invariant can plant a second valid page; the exactly-one rule
  turns that into a refusal, not a wrong start.  A guest that can *replace* the
  real page before its own AP bring-up is already the guest we are protecting;
  it does not gain code execution outside its own VM.
* **Present/executable.**  The Windows page is mapped executable by the HAL
  (`HalpMap`) and the Linux trampoline is marked executable by
  `set_real_mode_permissions()` (`init.c:185-204`, `set_memory_x`); a scan that
  also walks the guest page tables and requires the candidate to be present,
  user/supervisor as appropriate, and executable is strictly stronger.  The
  rig reads physical memory directly and does not do this.
* **Never scan-and-jump on a partial match.**  A failed or multiple match must
  fall back to the cache (or the one-CPU pin), never to a guess.

**Verdict.**  The address is *discoverable* at the INIT exit for both OSes,
and a full self-describing match plus the exactly-one rule is a sound
*fast path* for a validated build.  It is **not** a version-independent
mechanism, and it is not what I would ship as the only source on an unknown
target OS.  The cache below is version-independent, needs no low-memory
layout, and is what the Bochs proof exercises.

---

## 4. The cache design (the production mechanism)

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

## 5. Bochs proof of the cache design

### 5.1 Rig

The rig uses three CPUs because the task asks for the 2-CPU AP#1 start *and*
the second-AP cache reuse; the AP1 half alone is the 2-CPU proof, and CPU2 is
added only to show the cached start with no second capture.

`tools/ap-trampoline/apcache.asm` (5,341 B stage 2, loaded at `0x8000` by the
same 16-sector boot sector as the DR7 rig), 1.44 MiB image
`E:\ap-trampoline\rig\apcache.img` SHA256
`8B4076E42B80CD130EBFC880E2AC0E1E823F98AC0224607F34F9224BC19F9B20`,
Bochs as above.  Three CPUs:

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

### 5.2 The measured exit sequence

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

### 5.3 What this proves, and what it does not

**Proved in Bochs.**  A STARTUP already in the ICR is captured at an ordinary
HLT exit of the BSP (no ICR trap, no DR7, no NMI); `VV = 0x8F`; the parked AP
starts at `0x8F000`, writes its marker and HLTs; the second AP starts at the
same `0x8F000` from the cache with `icr_reads` still 1 and `captures` still 1;
the one-capture-per-boot sequence has the expected `0x63/0x78/0x78` order.

**Not proved.**  No K8/K10 board; Bochs' SVM and APIC models are not silicon.
The capture exit is a HLT chosen by the rig; a production OS will usually
provide a timer/IPI/other exit instead, and the window is the OS's own
INIT-to-SIPI wait.  The scan test uses a page built to the disassembly's
layout, not a real Windows quiescent low memory.

---

## 6. What a K8/K10 board must confirm

1. The Windows HAL really allocates the low stub below 1 MiB on that board and
   `HalpLowStubPhysicalAddress` really equals that page's PA (the
   `HalpAllocPhysicalMemoryEx` highest `0x100000` path); the SIPI vector really
   is `PA >> 12` on the board's HAL build.
2. The Linux trampoline really lands below 1 MiB and `real_mode_header` is
   reachable at `__va(mem)`; `trampoline_start` is page-aligned and the SIPI
   vector is `trampoline_start >> 12` (including the 64-bit wakeup driver
   variant, which uses `trampoline_start64`).
3. Nothing rewrites/reallocates the page between the first and last AP of a
   boot (including after an S3 resume, where the OS re-runs AP bring-up; the
   cache must be invalidated there).
4. The capture exit actually occurs after the SIPI in a real boot (timer,
   IPI, HLT, IO or CPUID exit) and the ICR still holds the STARTUP at that
   exit; measure the window on the board.
5. A later AP's ICR read either agrees (cache hit) or the path fails closed;
   the first capture never arriving leaves the APs parked and the OS's own
   timeout is the symptom to measure.
6. If the scan fast path is enabled: the board's OS build matches the
   invariant, the exactly-one rule is enforced, and a planted decoy yields a
   refusal (not a start).

---

## 7. Proved vs inferred

| claim | state |
|---|---|
| Linux `real_mode_header` is set once in `reserve_real_mode()` and the blob is copied once in `setup_real_mode()` | **proved by source** (6.10.14 `init.c`, `realmode.h`) |
| Linux SIPI vector = `trampoline_start >> 12`, two STARTUPs | **proved by source** (`smpboot.c:749,880`, `wakeup_secondary_cpu_via_init`) |
| Windows `HalpLowStubPhysicalAddress` has only two writers, both boot-time | **proved by disassembly** (whole-image RIP-relative scan + callers) |
| Windows SIPI vector = `HalpLowStubPhysicalAddress >> 12`, two STARTUPs | **proved by disassembly** (`HalpApicStartProcessor`, `HalpInterruptStartProcessor`) |
| The Windows low page stores its own PA at `+0x78` and block PAs at `+0x60`/`+0x66` | **proved by disassembly + the template bytes** |
| The Linux header page is self-consistent and the code page has the fixed prologue | **proved by source/layout**; no real Linux low-memory dump here |
| A full structural scan plus exactly-one is safe for a validated build | **inferred** (uniqueness argument + the rig's 0/1/2/1 test); not silicon, not a proof over all builds |
| The cache works and needs one capture per boot | **proved in Bochs** (above); not silicon |
| Cross-boot address stability | **not proved**; likely deterministic first-fit, not an architectural guarantee |

---

## 8. Reproduction

```powershell
# stage 1 (boot.asm) + stage 2 (apcache.asm) -> 1.44 MiB floppy image
powershell -NoProfile -ExecutionPolicy Bypass -File tools\ap-trampoline\build.ps1 `
    -Nasm E:\dr7-icr\nasm\nasm.exe
# reproduces apcache.img
#   SHA256 8B4076E42B80CD130EBFC880E2AC0E1E823F98AC0224607F34F9224BC19F9B20
# and apcache.bin
#   SHA256 64794605B9FD6ACEC7E6F29B7AD5D03411025D3829802F8DD7BCCB055529AF74
# bochsrc: cpu count=3 model=turion64_tyler ips=1e9, floppy, nogui,
# port_e9_hack=1, panic/error=report, log=<file>
E:\dr7-icr\bochs-build\bochs-src\bochs\obj-release\bochs.exe -q -f tools\ap-trampoline\apcache.bochsrc
```

The rig's own source is `tools/ap-trampoline/apcache.asm`; the log is
`docs/logs/svm-ap-trampoline-cache.txt`; the Bochs timeline is
`docs/logs/svm-ap-trampoline-timeline.txt`.
