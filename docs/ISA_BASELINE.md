# ISA baseline: what the target CPU can execute, and what our binaries may contain

Status: audit record and machine-checked policy.  It exists because a CI-built
Linux guest was found to have been compiled for x86-64-v3 (BMI2) instead of the
Wolfdale/Penryn target; see `docs/CI.md`, "The Linux guest arms".

The point of this file is to answer one question with evidence, not with
assumptions:

> May any instruction in a binary we ship raise `#UD` on the target CPU before
> a human sees a screen or a serial line?

On the target, an unsupported instruction in **root-mode** code is not a
recoverable event.  The driver's `#UD` interception exists only for the
**guest** (VMX non-root); a `#UD` in the hypervisor's own code takes the
firmware's fault path, and the Linux incident showed the shape of the failure:
the first BMI2 instruction `#UD`ed, the `#UD` printk path itself contained
BMI2, and the stack was exhausted.  One instruction is enough.

## 1. The parts this project admits

`README.md` §6 defines the CPU gate (`hw/platform/CpuGate.h`, `ShouldRunHere()`):

* **Wolfdale/Penryn, 45 nm Core 2** (family 6, model `0x17`; the repository
  also names model `0x16`) - the target board.  The board-target arms execute
  Bochs `core2_penryn_t9600` (family 6, model `0x17`, stepping `0xA`), with
  SSE4.1 in hardware and no SSE4.2/POPCNT.  (Real Wolfdale has no XSAVE; the
  Bochs model enables it, but the driver keeps the guest's real
  `CR4.OSXSAVE` clear, so the guest's XSAVE path is emulated there too.)
  **On Penryn the SSE4.1 emulator is bypassed; the Penryn arm does not test
  it.**  These arms do not exercise the SSE4.1 emulator; the `boot-merom` arm
  is the one that does.
* **Merom/Conroe/Kentsfield, 65 nm Core 2** (family 6, model `0x0F`) - admitted;
  the driver emulates the whole SSE4.1 set for these parts.  The
  `boot-merom` arm runs Bochs `core2_duo_merom_t7700` (a model this repository
  adds; see `hw/bochs/README.md` §3.7), which has no SSE4.1, no SSE4.2, no
  POPCNT and no XSAVE, so every one of those features is emulated.
* **NetBurst** (family `0xF`, model <= 6: Prescott-2M, Cedar Mill, Presler,
  Pentium D 9xx) - admitted and capability-gated, never run on hardware.

The driver's own code runs on **all three**.  That is why the compiler target
for the DXE driver is not "Wolfdale" but the **intersection** of the three:
64-bit mode + SSE2 + VT-x, with no SSSE3/SSE4.1/SSE4.2 dependency.  The
guest-visible CPUID can be richer than that, because the guest's unsupported
instructions are emulated.

**The 65 nm claim is tested, in the emulator.**  `rig.yml`'s `boot-merom`
job boots the same launcher firmware and the same shipped boot-menu image on
the Merom model.  The KAT battery reports its full total
with `0 failed`, the guest self-test reports `15 passed, 0 failed`, the guest
CPUID overlay reads back identically to the Penryn run
(`ecx=0x84B8639D` with SSE4.1/SSE4.2/POPCNT/XSAVE set), and the
`ExitBootServices` exit summary records four more exception exits than Penryn
(`r0=11` vs `7`) - the SSE4.1 instructions that Penryn executed natively and
Merom had to emulate.  This is the end-to-end proof of the ISA baseline for
the **root code** as well: the firmware, the driver and the boot menu all ran
on a CPU with none of those instructions.  It is still emulated hardware, not
the board.

### 1.1 The AMD targets (K8 rev F and K10)

The AMD-V backend (`feat/svm-amd-v`, see `docs/SVM_DESIGN.md`) adds two target
classes, and they are subject to the same root-code contract, not a weaker
one:

| | K8 rev F (Windsor/Orleans/Brisbane/Tyler) | K10 (Phenom/Athlon II) |
|---|---|---|
| long mode + SSE2 | yes | yes |
| SSSE3 / SSE4.1 / SSE4.2 | no / no / no | no / no / no |
| POPCNT | **no** | yes |
| AVX / XSAVE / BMI / F16C / AES | no | no (AVX arrives with Bulldozer, family 0x15) |
| AMD-V (`CPUID.80000001H:ECX[2]`) | yes | yes |
| NPT / NRIP / decode assists | no / no / no | yes on K10 revisions that advertise it / no / no |

Three consequences:

* **The compiler target is unchanged.** The intersection of Intel and AMD
  targets is still x86-64 (SSE2) with no SSSE3/SSE4.x/POPCNT/AVX. K10's
  POPCNT does **not** license root-mode POPCNT, because the same image must
  run on K8 rev F. `-march=x86-64 -mtune=generic` and the existing
  `tools/isa_guard.py` deny-list apply to the AMD build byte-for-byte.
* **SVM instructions are a new allowed group, not a new baseline.** `VMRUN`,
  `VMMCALL`, `VMLOAD`, `VMSAVE`, `STGI` and `CLGI` are privileged
  instructions gated by `EFER.SVME` and the SVM CPUID bit. They are allowed
  by the guard for the same reason VMX instructions are allowed: the product
  is a hypervisor and the gate proves the CPU's virtualization extension is
  present before the instruction can run. **One image, both back-ends**: the
  shipped profile always assembles the SVM wrappers (the AMD-V back-end is
  compiled in unconditionally), so a prod image contains the six SVM mnemonics
  (measured: **8** instructions - three `vmrun`, `vmmcall`, `vmload`, `vmsave`,
  `stgi`, `clgi` - plus the VMX instructions).  What keeps them safe is the
  runtime selection, not their absence: on a GenuineIntel CPU the gate selects
  VT-x and `SvmEnable()` refuses by name if it is ever entered without that
  selection, and `rig.yml`'s `boot-amd` arm measures both directions.
* **AMD is fail-closed and runtime-selected.** One image carries both
  back-ends; the CPU gate selects SVM on an AuthenticAMD CPU with usable AMD-V
  and installs it, and every refusal (no SVM, SVM disabled by firmware, the
  probe or the arming failing) is a named record.  A build that drops either
  back-end is a compile-time `#error`, and a back-end entered without its
  selection refuses.  A CPU with neither (x86-64, no VT-x, no SVM) gets the
  named "no usable virtualization backend" refusal and boots natively.

## 2. Feature table for the Wolfdale target (and the driver floor)

"Gate" is the architectural CPUID bit that makes the instruction `#UD` when it
is zero; that is the SDM's own condition, so a cleared bit is proof the
instruction cannot execute.

| Feature / instruction group | CPUID gate | Wolfdale (45 nm) | Merom (65 nm) | NetBurst (admitted) | Driver root code may use? |
|---|---|---|---|---|---|
| Intel 64 / long mode, SSE2 | `CPUID.80000001H:EDX.LM[29]`; SSE2 `CPUID.01H:EDX.SSE2[26]` | **yes** | yes | yes (EM64T parts) | **yes** (baseline) |
| SSE3 | `CPUID.01H:ECX.SSE3[0]` | yes | yes | yes (Prescott+) | yes, but not needed |
| SSSE3 | `CPUID.01H:ECX.SSSE3[9]` | yes | yes | **no** | **no** (would break NetBurst) |
| `CMPXCHG16B` (CX16) | `CPUID.01H:ECX.CMPXCHG16B[13]` | **yes** | yes | yes (EM64T) | yes, but not required |
| SSE4.1 | `CPUID.01H:ECX.SSE4_1[19]` | **yes** | **no** | no | **no** (would break Merom/NetBurst) |
| SSE4.2 (`PCMP*STR*`, `CRC32`) | `CPUID.01H:ECX.SSE4_2[20]` | **no** | no | no | **no** - guest-only, emulated |
| POPCNT | `CPUID.01H:ECX.POPCNT[23]` | **no** | no | no | **no** - guest-only, emulated |
| MOVBE | `CPUID.01H:ECX.MOVBE[22]` | **no** | no | no | **no** - guest-only, emulated |
| AES-NI, PCLMULQDQ | `CPUID.01H:ECX.AESNI[25]`, `PCLMULQDQ[1]` | **no** | no | no | **no** - hidden from CPUID, emulated as a safety net |
| XSAVE/XRSTOR/XGETBV/XSETBV | `CPUID.01H:ECX.XSAVE[26]` (XGETBV also needs `OSXSAVE[27]` + `CR4.OSXSAVE`) | **no** | no | no | **no** - guest XSAVE is emulated |
| AVX (`VEX`-encoded instructions) | `CPUID.01H:ECX.AVX[28]` + XSAVE/OSXSAVE/XCR0 | **no** | no | no | **no** - VEX is never valid |
| FMA, F16C | `CPUID.01H:ECX.FMA[12]`, `F16C[29]` | **no** | no | no | **no** |
| AVX2 | `CPUID.07H:EBX.AVX2[5]` (leaf 7 absent on Core 2) | **no** | no | no | **no** |
| BMI1 / BMI2 (`ANDN`, `BEXTR`, `BLSI`, `BZHI`, `PDEP`, `PEXT`, `RORX`, `SARX`, `SHLX`, `SHRX`, `MULX`) | `CPUID.07H:EBX.BMI1[3]`, `BMI2[8]` | **no** | no | no | **no** |
| RDRAND / RDSEED | `CPUID.01H:ECX.RDRAND[30]`, `CPUID.07H:EBX.RDSEED[18]` | **no** | no | no | **no** - guest RDRAND is emulated, RDSEED hidden |
| RDTSCP | `CPUID.80000001H:EDX.RDTSCP[27]` | **no** | no | no | **no** - use RDTSC |
| INVPCID | `CPUID.07H:EBX.INVPCID[10]` | **no** | no | no | **no** |
| SHA | `CPUID.07H:EBX.SHA[29]` | **no** | no | no | **no** |
| x2APIC | `CPUID.01H:ECX.x2APIC[21]` | **no** (xAPIC only) | no | no | n/a - emulated to the guest |
| VT-x (`VMXON`, `VMCLEAR`, `VMPTRLD`, `VMREAD`, `VMWRITE`, `VMLAUNCH`, `VMRESUME`, `VMFUNC`, ...) | `CPUID.01H:ECX.VMX[5]` + `IA32_FEATURE_CONTROL` | **yes, required** | model/S-Spec dependent | S-Spec dependent | **yes** - this is the product |
| MONITOR/MWAIT | `CPUID.01H:ECX.MONITOR[3]` | yes | yes | yes | optional only |

The emulated POPCNT encoding contract - every accepted r16/r32/r64 register and
memory form, FS/GS and `67`, the redundant prefixes, and the encodings that
must raise `#UD` - is documented and KAT-pinned per encoding in
[`EMULATED_POPCNT.md`](EMULATED_POPCNT.md).  That file is about the guest-facing
emulation; the policy in this file is about what the driver's own root-mode
code may contain.

### Evidence

* **Wolfdale instruction set**: Intel ARK lists the Core 2 Duo E8400
  (Wolfdale, 3.00 GHz, 6 MB L2, 1333 MHz FSB) with *Instruction Set
  Extensions: Intel SSE4.1*; the page lists no SSE4.2, AVX, AVX2, FMA, BMI,
  AES-NI or SHA extension.  [Intel ARK - Core 2 Duo E8400 specifications][ark-e8400]
* **The gate is architectural, not a microarchitecture footnote**: the SDM
  gives `#UD` for each instruction when its CPUID bit is clear:
  `POPCNT` - `#UD if CPUID.01H:ECX.POPCNT[bit 23] = 0` ([SDM Vol. 2A,
  POPCNT][sdm-popcnt]); `MOVBE` - `#UD if CPUID.01H:ECX.MOVBE[bit 22] = 0`
  ([SDM Vol. 2A, MOVBE][sdm-movbe]); `CRC32` - `#UD if
  CPUID.01H:ECX.SSE4_2[bit 20] = 0` ([SDM Vol. 2A, CRC32][sdm-crc32]);
  `PCMPESTRI/PCMPESTRM/PCMPISTRI/PCMPISTRM` - same bit 20 ([SDM Vol. 2A,
  PCMP*STR*][sdm-pcmpstr]); `AESENC`/`AESDEC`/... - `#UD if
  CPUID.01H:ECX.AESNI[bit 25] = 0`; `PCLMULQDQ` - bit 1; `XSAVE`/`XRSTOR`/
  `XGETBV`/`XSETBV` - `#UD if CPUID.01H:ECX.XSAVE[bit 26] = 0` (and
  `XGETBV` also when `CR4.OSXSAVE = 0`); `RDRAND` - `#UD if
  CPUID.01H:ECX.RDRAND[bit 30] = 0`; `RDTSCP` - `#UD if
  CPUID.80000001H:EDX.RDTSCP[bit 27] = 0`; `INVPCID` - `#UD if
  CPUID.07H:EBX.INVPCID[bit 10] = 0`; `SHA1MSG1`/`SHA256MSG1` - `#UD if
  CPUID.07H:EBX.SHA[bit 29] = 0`.  BMI1/BMI2/FMA/F16C/AVX2 are, in the same
  way, predicated on their `CPUID.07H`/`CPUID.01H` bits.
* **AVX is not merely "a wider SSE"**: every VEX-encoded instruction requires
  the XSAVE state component infrastructure (`XCR0`, `XGETBV`, `XSAVE`), which
  Wolfdale does not have; the SDM's AVX chapter states the AVX/OSXSAVE/XCR0
  requirement.  A VEX prefix in our binary is therefore always fatal there.
* **Why `C4`/`C5` is a sound VEX signal in our X64 binaries**: `LES`/`LDS`
  are invalid in 64-bit mode (SDM Vol. 2B, LES/LDS: "not supported in 64-bit
  mode"), so those opcode bytes are decoded as VEX prefixes in every valid
  64-bit instruction stream.  The guard still decodes rather than pattern-
  matches, so a coincidental `C4` in a displacement is not a hit.
* **CPU identification**: Wolfdale is family 6 model `0x17` (23); the gate's
  `0x16`/`0x17` range and the Bochs `core2_penryn_t9600` model are documented
  in `README.md` §6 and exercised by `CPU_GATE_CORE2` in `hw/emu/EmulatorKAT.c`.

## 3. What the compiler is allowed to generate

The DXE driver's C code must be compiled for **x86-64** (the original AMD64
baseline: SSE2 only), *not* `-march=core2` or `-march=native`:

* `-march=core2` enables SSSE3 and CX16, which NetBurst does not have.
* `-march=penryn`/`-march=core2` also enable SSE4.1, which 65 nm Core 2 does
  not have - and the driver itself, not the guest, would be the code that
  faults.
* The driver is also compiled with `-mno-sse -mno-mmx` (see
  `Sse42HvDxe.dsc`, `[BuildOptions]`): root-mode C code must not touch XMM
  because the guest owns the SIMD register file.

`-march=x86-64 -mtune=generic` is the correct pin.  It is what upstream clang
already chooses by default for `-target x86_64-pc-windows-msvc`
(`-target-cpu x86-64`, `-tune-cpu generic`), but **nothing in EDK II's
`tools_def.txt` says so**: `RELEASE_CLANGPDB_X64_CC_FLAGS` passes
`-target x86_64-pc-windows-msvc` and **no `-march`/`-mcpu`/`-mtune`** (the
IA32 definitions do pin `-march=i586`; X64 does not).  A distro-patched or
future compiler whose default is x86-64-v3 would silently change the output.
The `[BuildOptions]` override in `Sse42HvDxe.dsc` and
`hw/release/bootmenu/Sse42HvBootMenu.dsc` therefore pins it explicitly, and
`tools/isa_guard.py` checks the result.

### 3.1 The flag chain, quoted

Pinned EDK II (`edk2-stable202611`), `Conf/tools_def.txt`:

```
DEFINE CLANGPDB_X64_TARGET           = -target x86_64-pc-windows-msvc
RELEASE_CLANGPDB_X64_CC_FLAGS        = DEF(CLANGPDB_ALL_CC_FLAGS) -m64
    "-DEFIAPI=__attribute__((ms_abi))" -mno-red-zone -mcmodel=small -Oz
    -flto DEF(CLANGPDB_X64_TARGET) -fno-unwind-tables
RELEASE_CLANGPDB_IA32_CC_FLAGS       = DEF(CLANGPDB_ALL_CC_FLAGS) -m32 -Oz
    -flto -march=i586 DEF(CLANGPDB_IA32_TARGET) -malign-double
DEFINE GCCNOLTO_X64_CC_FLAGS         = ... -m64 "-DEFIAPI=..." -m64 ...
    -mno-red-zone ... -mcmodel=small -fpie ...
DEFINE GCCNOLTO_IA32_CC_FLAGS        = ... -m32 -march=i586 ...
```

So **X64 is the one architecture EDK II leaves unpinned** (IA32 is pinned to
i586, ARM/AArch64 have their own `-march`).  The actual clang command line
from the same `build-profiles.ps1` the CI `build` job runs
(`out/ci-efi-final/build_prod.log`) ends:

```
... -m64 "-DEFIAPI=__attribute__((ms_abi))" -mno-red-zone -mcmodel=small
-Oz -flto -target x86_64-pc-windows-msvc -fno-unwind-tables -mno-red-zone
-mno-sse -mno-mmx -mcmodel=small -fno-stack-protector -fno-lto
-fno-asynchronous-unwind-tables -fno-unwind-tables -DSSE42HV_EXIT_BENCH=0
-DSSE42HV_DEBUG_CHECKS=0
```

i.e. the EDK II flags followed by the DSC's `[BuildOptions]`; there is no
`-march`.  What that defaults to is the compiler's answer, quoted from
`clang -### -target x86_64-pc-windows-msvc` (LLVM 22.1.2):

```
"-triple" "x86_64-pc-windows-msvc..." ...
"-target-cpu" "x86-64" ... "-target-feature" "-sse"
"-target-feature" "-mmx" ... "-tune-cpu" "generic"
```

and `clang -dM -E` for that target defines only `__SSE__`, `__SSE2__`,
`__SSE_MATH__`, `__SSE2_MATH__` - no `__SSE3__`, `__SSSE3__`, `__SSE4_1__`,
`__SSE4_2__`, `__AVX*`, `__BMI*`, `__POPCNT__`, `__MOVBE__`, `__AES__`,
`__PCLMUL__`, `__FMA__`, `__F16C__`, `__XSAVE__`, `__RDRND__`, `__RDSEED__`.
The boot menu uses the same toolchain and the same absence of `-march`
(`out/banner-bootmenu/build_bootmenu.log`); `hw/release/bootmenu/
Sse42HvBootMenu.dsc` is pinned the same way as the driver.

The historical **GCC** path is pinned identically in `Sse42HvDxe.dsc`
(GCC X64 also has no `-march` in `tools_def.txt`).  The **DUET** firmware and
`Sse42HvLauncher.efi` are built with **VS2015x86** (`hw/duet/README.md`,
"Build recipe"); MSVC x64 defaults to SSE2 and VS2015 has no automatic
BMI/AVX code generation, so the launcher blob was scanned as well (it is
clean), but the DUET firmware volume is not rebuilt here - see §7.


## 4. Instructions that are allowed by exception (guest mode only)

These have been reviewed and are **not** compiler output; they are deliberate
guest-mode probes or measurement instruments.  They must never execute in
root mode, and `tools/isa_guard.py` allows them only by exact encoding (or by
function) with the reasons below.

| Encoding | Instruction | Where | Why it is safe |
|---|---|---|---|
| `F2 0F 38 F0 C1` | `crc32 eax, cl` | `hw/platform/DxeMain.c`, `GuestModeSelfTest()` | runs after `AsmVmxLaunchTrampoline()` (VMX non-root); `#UD` -> exit -> `EmuCrc32` -> `VMRESUME` |
| `F3 0F B8 C3` | `popcnt eax, ebx` | same | same path, `EmuPopcnt` |
| `0F 38 F0 00` | `movbe eax, [rax]` | same | same path, `EmuMovbe` load |
| `0F 38 F1 03` | `movbe [rbx], eax` | same | same path, `EmuMovbe` store |
| `0F 01 D0` | `xgetbv` | same | `#UD` -> emulated XCR0 (x87+SSE = 3); CR4.OSXSAVE writes are trapped and shadowed |
| `0F C7 F0` (x2) | `rdrand eax` | same | `#UD` -> emulated DRBG; soft check only (two draws differ) |
| `66 0F 3A 63 C8 41` (x5) | `pcmpistri xmm1, xmm0, 0x41` | `hw/vmx/VmxExitAsm.S`, `VmxAsmPcmpistriStorm` / `...Storm4` | measurement instrument; callers are compiled to no-ops unless `SSE42HV_EXIT_BENCH=1`; executed in guest mode |
| `66 0F 3A 63 0A 41` | `pcmpistri xmm1, [rdx], 0x41` | same | same; the memory form adds the data page walk |
| all `VMX*` mnemonics | `VMXON`/`VMCLEAR`/... | `VmxAsm_*.S`, `hw/vmx/VmxExitAsm.S`, `hw/s3/S3Resume.c` stub | VT-x is a hardware requirement of the product (`README.md` §5); the gate refuses a CPU without it |

`GuestModeSelfTest()` is a single-call `STATIC` function and clang inlines it
into `Sse42HvDeferredLaunch()` at `-Oz`, so function attribution is not by
name; the guard matches these exact encodings instead.  The source comments in
`hw/platform/DxeMain.c` state the same invariant ("this code is executing in VMX ROOT, not
in the guest" is an explicit fail-skip condition).

## 5. The audit result

The audit covers the driver and the boot menu at the two audit points recorded
in the history notes (the boot-menu commits between them touch only the menu
application).  Every image was disassembled with `llvm-objdump -d` (function
names from the lld `.map`) and classified against the policy above.

| Binary | Instructions | Disallowed | Reviewed guest probes |
|---|---|---|---|
| `Sse42HvDxe_prod.efi` | 76,407 | **0** | 13 |
| `Sse42HvDxe_lin.efi` | 76,407 | **0** | 13 |
| `Sse42HvDxe_diag.efi` | 76,716 | **0** | 13 |
| `Sse42HvDxe_x2.efi` | 76,407 | **0** | 13 |
| `Sse42HvDxe_s3test.efi` | 76,716 | **0** | 13 |
| `Sse42HvBootMenu.efi` | 11,195 | **0** | 0 |
| `Sse42HvProbePayload.efi` (test-only) | 3,506 | **0** | 0 |
| `Sse42HvLauncher.efi` (blob, VS2015x86) | 1,551 | **0** | 0 |
| `Efildr20`, embedded PE64 part | 4,186 | **0** | 0 |
| `DUETEFIMAINFV.Fv`, 51 PE32+/PE64 modules | 206,015 | **0** | 0 |
| guest `init` (608 instructions; CI's GCC build is checked by `build-guest.sh`) | 608 | **0** | 0 |

The 13 driver probes are, at the `prod` profile's addresses:
`0x5ebe crc32`, `0x5f2c popcnt`, `0x62a6/0x62ac movbe`,
`0x6348 xgetbv`, `0x63c1/0x63c6 rdrand` (all in `Sse42HvDeferredLaunch`,
which has inlined `GuestModeSelfTest`), and
`0x4627a/0x4628e/0x462af/0x462b5/0x462bb/0x462c1 pcmpistri` (in
`VmxAsmPcmpistriStorm` / `VmxAsmPcmpistriStorm4`).  No other non-baseline
instruction exists; in particular no `v*`/VEX, BMI1/BMI2, SSE4.2 (other than
the storm), POPCNT, MOVBE, AES, XSAVE, SHA or RDRAND/RDSEED instruction
outside those addresses, and no `VMX*` outside the VT-x code.

Each guest probe executes only in VMX non-root: the driver VMLAUNCHes before
`GuestModeSelfTest()` is reached, and the probe code itself bails out with
"CPUID shows VMX visible - executing in VMX root, NOT in guest mode; skipping
instruction tests" if it ever ran in root mode.  The storm instruments are
called only from `VmxBenchStorm`/`VmxBatchStorm`, which compile to nothing in
the shipped profiles (`SSE42HV_EXIT_BENCH=0`).

**The pin changes no code today.**  All five profiles were built twice - once
with the pre-audit `DSC` and once with the ISA pin - and are byte-identical:

```
DCB3380C...C2AD1A  Sse42HvDxe_prod.efi
BBFDC68D...D8B3A   Sse42HvDxe_lin.efi    62F95A24...5513F  Sse42HvDxe_diag.efi
C904E65F...74F3A   Sse42HvDxe_x2.efi     93D03492...AD8FA  Sse42HvDxe_s3test.efi
```

So the KAT, the guest self-test and every rig result are unchanged by
construction; the pin only removes the dependency on the installed compiler's
default target.  The full hashes are in the CI job summary (the build script
writes `SHA256SUMS` next to the images).

The driver-only allowlist is deliberately exact-encoding based: the guest
self-test inlines into `Sse42HvDeferredLaunch`, so a function-name allowlist
would also excuse anything the compiler emitted in the whole launch path.  A
different encoding of the same mnemonic - what a compiler-default change would
produce - fails.

## 6. The guard

`tools/isa_guard.py` is the permanent check.  It:

* parses each PE/COFF image, takes `llvm-objdump -d`'s instruction stream and
  classifies every mnemonic against the §2/§3 policy, including a raw-byte
  VEX/EVEX check for 64-bit images (`C4`/`C5`/`62` cannot be `LES`/`LDS`/
  `BOUND` in 64-bit mode);
* allows `VMX*` unconditionally (VT-x is a product requirement), and, only
  with `--guest-probes`, the exact reviewed encodings of §4 - each with a
  maximum occurrence count;
* names the enclosing function from the lld `.map` and prints the address,
  mnemonic, operands, bytes and function for every violation;
* refuses to report "clean" if it disassembled fewer than `--min-insns`
  instructions, so a broken objdump cannot pass silently;
* exits non-zero on the first disallowed instruction.

CI wiring:

* `build.yml` - after the five profiles: all five `.efi` files, with
  `--guest-probes`, maps from `out/ci-efi` (the build script copies
  `Sse42HvDxe_<profile>.map` beside each image);
* `release.yml` - the shipping `prod` driver + `Sse42HvBootMenu.efi` before the
  image is assembled;
* `rig.yml` `bootmenu-image` - the same two images before the release-candidate
  image is assembled.

All three call `.github/scripts/assert-isa.ps1`, which finds each image's map
and fails the job on a non-zero guard exit (`docs/ISA_BASELINE.md` is named in
the message).  The guest payloads are covered separately: `build-kernel.sh`
runs a scoped check on the two boot-critical functions (extended here from
BMI2-only to the full group), and `build-guest.sh` scans both init ELFs.

A negative test is part of the record: run without `--guest-probes`, the guard
exits 1 and prints all 13 guest probes, e.g.
`FAIL 0x005ebe crc32 eax, cl [F2 0F 38 F0 C1] in Sse42HvDeferredLaunch` and
`FAIL 0x04627a pcmpistri xmm1, xmm0, 0x41 ... in VmxAsmPcmpistriStorm`.

## 7. What remains unchecked

* `Efildr20` is a flat DUET loader: only its embedded PE64 part (4,186
  instructions) was disassembled.  Its 16-bit real-mode and 32-bit
  protected-mode prefix, and the trailing firmware-volume data, are not
  covered by the PE scanner.  The prefix is DUET's own start code, unchanged by
  this project, and it runs only on the path to the PE64 loader.
* `Efildr20Pure` and the 16-bit boot-sector stages (`Mbr.com`, `bs16.com`,
  `bs32.com`, `Start32.com`) are not disassembled; they are upstream DUET
  binaries in 16-bit mode, and their ISA requirement (8086/386) is below every
  part this project admits.
* Third-party blobs under `hw/blobs/clover/` (`CLOVERX64.EFI`, `boot7`) are
  not part of the image this repository ships (it contains only this project's
  code plus BSD-licensed DUET) and were not audited.
* The Linux guest kernel is checked only in the two functions that execute
  before the first console (`build-kernel.sh`); its CPUID-dispatched crypto
  and RAID code legitimately carries BMI2/AVX and is not flagged.
* The audit is static (plus the KAT under Bochs).  The `boot-merom` arm now
  executes the same root code end to end on a CPU with no SSE4.1/SSE4.2/POPCNT/
  XSAVE, which is the dynamic proof the static audit could not give.  Neither
  says whether the **board** executes these binaries successfully - that
  remains unverified (README.md section 8, "Not verified").
* The assembled `Sse42Hv_BootUSB.img` is checked through its parts, not by
  disassembling the image.

## 8. References

## History notes

* The ISA audit was introduced on 2026-12-07, after the CI-built Linux guest
  was found to have been compiled for x86-64-v3 (BMI2) instead of the
  Wolfdale/Penryn target.
* The Merom (`boot-merom`) measurements were taken on 2026-12-08.
* The audit was run on 2026-12-07 at repository commit `b025265` for the driver
  and `ba10678` for the boot menu (the tree tip while the audit ran).
* The pinned EDK II is `edk2-stable202611` at commit `556dcfb4`.

## Document history
| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-12 | 3a757f0 | build: move the guest/platform/gfx modules into hw/ (source-tree step 4/4) |
| 2026-12-12 | a4a850b | build: move CPUID/APIC and ACPI/S3 into hw/cpuid/ and hw/s3/ (source-tree step 3/4) |
| 2026-12-12 | 81c8884 | build: move the instruction emulator into hw/emu/ (source-tree step 2/4) |
| 2026-12-12 | 2b1746e | build: move the VT-x backend into hw/vmx/ (source-tree step 1/4) |
| 2026-12-12 | 3f70745 | one image, both back-ends: runtime CPUID selection, refused per vendor |
| 2026-12-11 | 1448e04 | docs: the tier-2 rationale is arithmetic, and #UD is not a contract |
| 2026-12-08 | ca5e011 | feat(svm): AMD-V backend scaffold - VMCB, fail-closed gate, first VMRUN |
| 2026-12-08 | a68d72e | test(bochs): add a Merom model and boot the driver on it |
| 2026-12-07 | ec84569 | test(kat): pin every POPCNT encoding at boot |
| 2026-12-07 | 936db4f | build(isa): pin the Wolfdale baseline, audit the shipped PEs, add a CI guard |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
