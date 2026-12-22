# The VV resolution cascade in the product: scan -> cache -> capture -> pin

> **Outcome:** a parked AP's `VV` is resolved in one fixed order - scan -> cache
> -> capture -> pin - and every resolution names its tier.  Proved in Bochs/OVMF
> (turion64_tyler, 3 CPUs); no K8/K10 board has run it.  One image carries both
> back-ends and the CPU gate selects one at runtime from the CPUID vendor string;
> current status: [`docs/CAPABILITIES.md`](CAPABILITIES.md).

Rig for the runs below: the `hw/svm` sources are byte-identical to the cascade
branch tree; the decoy+capture+cache proof (mode 2) runs on the current rig
firmware, sha256
`F5A57F82BC7665341E32B12B42F0CEE0E1CC668F13206E65E6D1F5BB382B5607`, with the
same PASS lines and the same `[AP-VV]` sequence.
Product change: `hw/svm/Svm.c`, `hw/svm/Svm.h`, `hw/svm/SvmAp.c`.  Rig-only:
`hw/ci/launcher/CiLauncher.c` (the `CI_LAUNCHER_VV_CASCADE` block, default 0 -
a stock image is byte-identical).  Docs: this file.  `hw/blobs` is untouched
by this branch (the base moved it in another task).

**One-line answer.**  A parked AP's `VV` is now resolved in a fixed order -
**scan** (once per boot, gated on a positively identified OS and requiring
exactly one structural match), then the **cache** (a `VV` produced earlier in
the same boot by the scan or by the ICR capture), then the **capture** (the
pre-existing bounded ICR sample), then the **pin** (nothing resolved: the AP
stays parked, the one-CPU pin stands).  Every resolution names its tier in one
`[AP-VV] source=Scan|Cache` line; the capture keeps `[AP-ICR-CAPTURE]
source=Icr`.  The cache and the "scan already ran" flag are cleared at the
boot/resume boundary.  All four tiers are proved in Bochs/OVMF (turion64_tyler,
3 CPUs), including a decoy page that the scan must reject.

---

## 1. Where it runs, and why that is "at the AP's INIT exit"

The parked AP's stub (`hw/svm/SvmApPark.nasm`) is the only code running on the
AP after `#VMEXIT(INIT)`: it publishes `InitSeen`, rings the sender's NMI
doorbell, and then polls `VvValid` in its status page, bounded.  It cannot scan
memory (it is a 16/32-bit stub with no C runtime) and it must not read the
sender's ICR.

The resolver therefore runs in the **sender's host exit path** (`Svm.c`'s
`SvmExitDispatch`), at the first exit after the AP reports `InitSeen`.  That is
the earliest point at which the product can publish into the same status-page
slot the ICR capture publishes to, and it is what "the point where the parked
AP needs a VV" means in this design.  A sender exit is guaranteed by the NMI
doorbell (the AP rings it from its own INIT handler); the opportunistic
`SvmApIcrMaybeArm()` path is the fallback carried over from the capture.

`SvmApVvResolve()` is called from two places, both on the sender:

* `SvmApIcrMaybeArm()` - every non-NMI exit of the virtualized BSP;
* `SvmApHandleNmi()` - the doorbell's `#VMEXIT(0x61)`.

---

## 2. The cascade, tier by tier

### Tier 1 - scan (preferred, gated, once per boot)

`SvmApVvScan()` walks low **physical** memory in 4 KiB steps over
`[0, 0xA0000)` (the RAM part below the VGA/ROM hole; the driver is identity
mapped, so no translation is involved) and evaluates the OS predicates below.
It runs at most once per boot (`mSvmApVvScanDone`), at the first parked AP that
reports `InitSeen`.

**Exactly one match, or refuse.**  The scan counts *all* matches (Windows plus
Linux); only `count == 1` with an 8-bit non-zero `VV` is accepted.  Zero
matches, two or more matches, and a match outside the SIPI vector range are all
named refusals - `[AP-VV] source=Scan-Refused why=no-match|ambiguous count=...
win=... lin=... gate=...`.  A wrong `P` would start an AP executing arbitrary
low memory, so a refusal is never converted into a guess.

On a hit the scan fills the cache and the resolver publishes the VV to the
waiting AP; the scan itself **does not read the ICR**.

### Tier 2 - cache

`mSvmApVvCacheValid` / `mSvmApVvCacheVv` hold the boot's `VV` once any tier
produced it.  Every later AP is served from it with `[AP-VV] source=Cache
origin=Scan|Icr ...`.  Reuse neither reads the ICR nor re-scans
(`scans=1 icr_reads=...` in the marker is the cumulative evidence).  On the
boot's first resolution the marker says `source=Scan`; the second AP's says
`source=Cache origin=Scan`.

The resolver finds the AP with `SvmApVvFirstUnresolved()`, which additionally
requires `VvValid == 0`, so one AP is published to exactly once even before its
stub has set `Starting`.

### Tier 3 - capture (unchanged mechanism, now the third tier)

If the scan refused and no cached VV exists, the pre-existing capture runs:
`SvmApIcrArmNow` arms PAUSE+RDTSC in the sender's VMCB (from the doorbell or
from the opportunistic exit), and `SvmApIcrHandleIntercept` samples
`0xFEE00300`, validates delivery mode `110b` and a destination matching a
parked AP, and publishes `Vector[7:0]`.  The bounds are unchanged: one arm
attempt per boot, 64 polled exits, a ~2 s TSC window, then `[AP-ICR-MISS]`.

A captured VV joins the cache (`mSvmApVvCacheSrc = Icr`), which is what makes
the second AP a cache hit.  The capture marker now says `source=Icr` and prints
the cumulative `scans=` / `icr_reads=`.

### Tier 4 - pin (unchanged, fail-closed)

If nothing resolved, no VV is published: the AP's stub times out, the AP stays
parked, `SvmApFailClosed()`/the one-CPU pin stand, and the guest's visible CPU
set stays one.  The NMI intercept stays armed (see below), so a late ring from a
parked AP is consumed in the host by its DoorbellSeq flag and never becomes a
guest NMI.

### The doorbell's lifetime

Dropping the NMI intercept together with the capture window is wrong once a
second AP must be answered from the cache: the doorbell is the deterministic
exit at *each* AP's INIT.  `SvmApIcrDisarm()` drops only PAUSE+RDTSC.  The NMI
intercept is **never** dropped: it stays armed for the guest's whole life.
Clearing it in `SvmApVvDoorbellDisarm()` once every parked AP carried a `VV` or
on a capture miss races - the capture can resolve on the first ring while the
AP is still ringing during the BSP's scan, the pending NMI is latched, and
clearing the guard delivers it to the Windows guest as a hardware NMI
(`NMI_HARDWARE_FAILURE`, 0x80).  `SvmApVvDoorbellSettle()` only reports the
mask (`[AP-VV-DB] keep resolved=...`); `SvmApHandleNmi()` consumes
in-flight/later rings by the `DoorbellSeq != DoorbellAck` flag and forwards only
a real NMI (Seq == Ack) once through the host-take + EVENTINJ path.  The
`[AP-VV-DB] drop` form is not emitted by current code; the `drop` lines in the
captures below are records of the earlier design (see History notes).

### Invalidation at the boot/resume boundary

`SvmApVvInvalidate("boot")` clears the cache, the scan flag, the counters and
the capture state.  It is called at the start of `SvmApPrepareLaunch()`, i.e.
at every driver init / launch preparation - which is the post-reset path the
firmware re-runs after S3.  The SVM backend has no S3 re-arm path today
(`docs/SVM_DESIGN.md` section 13.7 item 7; the S3 machinery is the VT-x one),
so an S3 resume cannot silently reuse a pre-suspend trampoline: the APs are
gone after the reset, and the driver that re-runs clears both slots.  Any
future SVM S3 entry must call `SvmApVvInvalidate("s3-resume")` before AP
bring-up; the function is public in `Svm.h` for exactly that.

---

## 3. The scan predicates and the build gate

### 3.1 Windows x64 low stub (`Vv = P >> 12`)

`P` is page-aligned in `[0, 0xA0000)` and every one of these must hold
(`SvmApIsWindowsTrampoline`):

| # | check |
|---|---|
| 1 | `u8[P] == 0xE9` and `u16[P+1] == 0x064D` - the 3-byte real-mode `jmp rel16` to `P+0x650`; `00 00` at `P+3` is padding.  A 5-byte `jmp rel32` decode to `+0x652` is **wrong** and is not used. |
| 2 | `u32[P+0x0E] == P + 0x18` - the LGDT base, the only exact self-PA derivative. |
| 3 | `u32[P+0x60]` and `u32[P+0x66]` lie strictly inside `(P, P+0x1000)` and are exactly `0x5E` apart. |
| 4 | `u16[P+0x64] == 0x30` and `u16[P+0x6A] == 0x10`. |
| 5 | the stub entry at `P+0x650` begins `FA 66 2B C0 8C C8 8E D8`. |
| 6 | `u64[P+0x70]` (`HalpLMStub`) and `u64[P+0x78]` (the page's kernel VA) are canonical kernel VAs (top 16 bits `0xFFFF`, above `0xFFFF800000000000`). |

Forbidden checks, deliberately absent (they fail real builds, 0/5):
`u64[P+0x78] == P`; an exact 44-byte stub at `+0x650` (22000.556's is 41
bytes); an absolute `u32[P+0x60] == P+0x67C` / `u32[P+0x66] == P+0x6DA`
(22000.556 shifts both by -3); a 5-byte `jmp rel32` decode.

`SvmApIsWindowsTrampoline` returning TRUE is **not** enough: the Windows
predicate is only evaluated at all when the Windows build gate below admits
the guest.

### 3.2 The Windows build gate (`SvmApWindowsIdentified`)

The gate reads `KUSER_SHARED_DATA` through the guest's **own page tables**
(`SvmReadGuestLinearForAp`, the decoder's walker) at its kernel VA
`0xFFFFF78000000000` and, if that faults, at the user alias `0x7FFE0000`.  A
fault is a refusal, never a guess.  All of the following must hold:

| field | offset | required |
|---|---|---|
| `NtBuildNumber` | `0x260` | `19041 <= build <= 26100` |
| `NtProductType` | `0x264` | `1` (`VER_NT_WORKSTATION`; a Server build such as 20348 refuses even though its number is in range) |
| `ProductTypeIsValid` | `0x268` | non-zero |
| `NativeProcessorArchitecture` | `0x26A` | `9` (`PROCESSOR_ARCHITECTURE_AMD64`) |
| `NtMajorVersion` | `0x26C` | `10` |
| `NtMinorVersion` | `0x270` | `0` |
| `NtSystemRoot` | `0x030` | 10 UTF-16 code units, `<drive>:\WINDOWS` or `<drive>:\WINNT` (any drive letter), case-insensitive |

Pre-19041 refuses because the low-stub code is absent from `ntoskrnl` there;
post-26100 refuses as unvalidated.  The offsets are the public
`_KUSER_SHARED_DATA` layout (ntddk/Vergilius x64 2004/20H2/21H1 dumps); they
were not observed on a live Windows boot here (section 6).

### 3.3 Linux x86-64 real-mode blob (`Vv = T >> 12`)

`P` is page-aligned in `[0, 0xA0000)` and (`SvmApIsLinuxTrampoline`):

* `u32[P] == u32[P+8] == T`, `T` page-aligned in `[P+0x1000, P+0x8000)`;
* `u32[P+4]` (`ro_end`) in `[T, P+0x10000)`;
* at `T`: `FA 0F 09 EA` (`cli; wbinvd; ljmpw`);
* the ljmpw operand is self-referential: `u16[T+4] == (T-P)+8` and
  `u16[T+6] == P>>4`.

`VV = T >> 12 = (P >> 12) + 1` - the code page, **not** the header page.  This
is the trap the predicate encodes, and the Bochs proof asserts the `+1`
(T = 0x9D000, VV = 0x9D).

There is no build-number gate for Linux: the self-referential prologue *is* the
positive identity, and it held for every 64-bit version inspected from 3.10 to
7.4-rc6.  A removed `wbinvd` (an unmerged series) or a 32-bit kernel breaks it
by producing **zero** matches - a safe refusal, not a wrong start.

### 3.4 What the gate does not buy

* The scan is a **gated fast path**, not a version-independent mechanism.  The
  cache (tier 2) is the version-independent mechanism.
* "Exactly one" covers an accidental or guest-planted duplicate, but not the
  case where the real page scores zero and a single forged/stale page scores
  one.  That residual risk is unchanged from `docs/SVM_AP_TRAMPOLINE.md`
  section 4.6 and is why the gate is conservative and the cache exists.
* Page-present/executable checks are not done (no page-table walk of the guest
  mapping of `P`); the rig reads physical memory directly.  See section 6.

---

## 4. Bochs proofs

### 4.1 Rig

`hw/ci/launcher/CiLauncher.c`, `CI_LAUNCHER_VV_CASCADE = 1..4` (test-only,
default 0).  The launcher runs **after** `ExitBootServices`, i.e. as the
launch guest, so every page it plants is guest physical memory and every INIT
it writes is a real ICR write.

* OVMF rig: `.github/scripts/prepare-ovmf.ps1 -Variant launcher -SvmLaunch`
  (DEBUG, CLANGPDB), 4 MiB `OVMF-ci-launcher.fd`; `Sse42HvDxe` +
  `CiLauncher` embedded in the firmware volume.
* Bochs 3.1 local MSVC build with 16 patches, `BX_SUPPORT_SVM=1`,
  `cpu: count=3, model=turion64_tyler, ips=400000000`, `megs: 1024`.
* Driver log on COM2 (0x2F8), launcher markers on COM1 (0x3F8).
* The cascade runs after the driver's own AP proof; the pre-cascade exit
  fingerprint is identical in every run:
  `launch exits=2011 (cpuid=35 io=1966 msr=10 other=0)`.

The launcher plants, per mode:

* a **Windows-shaped page** at `0x9C000` whose self-PA fields are derived from
  `0x9C000` and whose real-mode payload at `+0x650` writes `0xA5` to
  `0x9C800` and HLTs;
* a **KUSER_SHARED_DATA page** at physical `0x9A000`, mapped where Windows
  maps it (kernel VA `0xFFFFF78000000000`) by a private 4-level identity
  table installed with `mov cr3` - so the product reads it through the guest's
  own page tables, exactly as it would read a real Windows page;
* the **capture-tier page** at `0x8F000` (the pre-existing `mov ax,0x8F00;
  mov ds,ax; mov byte [0x800],0xA5; hlt` payload), vector `0x8F`;
* the **Linux blob** at `0x9C000` / code at `0x9D000`, no KUSER page.

The AP stub's marker is a byte `0xA5` at `VV<<12 + 0x800`; the launcher is the
only reader, so "the AP wrote the marker" is independent evidence that the
stub's start VMRUN executed at `VV<<12`.

A Bochs-model note: an NMI delivered while the sender is in **host mode**
(GIF=0, between exits) is deferred by this model until another event sets
`async_event`; silicon would take it at the next guest boundary.  The rig's
wait loop therefore executes one CPUID per million iterations (a real sender
exit, and a normal one for an OS).  This is a harness artifact, not a product
change (section 6).

### 4.2 Proof 1 - scan tier, no ICR read (mode 1)

Firmware sha256 `131C05C87853FFEB5EC31909519ABC81D4A6DB22C1F0C4D4280866DA1C8C4E1F`,
wall 39.7 s, stopped on the launcher's completion marker.  The launcher sends
**INIT and no STARTUP** to both APs, so only the scan (AP1) or the cache (AP2)
can have answered, and the ICR cannot have been read.

```
COM1:
CI-LAUNCHER: VV cascade mode 1
CI-LAUNCHER: kuser at 0x9A000 -> kernel VA, build=0x00004A61
CI-LAUNCHER: scan tier: INIT AP 1 with no STARTUP
CI-LAUNCHER: scan tier - AP1 started at the scanned VV with no ICR read PASS
CI-LAUNCHER: cache tier: INIT AP 2 with no STARTUP
CI-LAUNCHER: cache tier - AP2 started from the cached VV, no second scan and no ICR read PASS

COM2 (the single `I`, `S`, `X` bytes are the AP stubs' own markers):
[AP-VV-INVALIDATE] boot
[AP-EBS]
HP[AP-OK]HP[AP-OK][AP-INIT-INTERCEPT-ARMED][AP-PARKED][AP-RET][Sse42Hv] SVM M3: payload CPUID.40000000H reached - launch exits=2011 (cpuid=35 io=1966 msr=10 other=0), io bytes=1966, guest eax=0x60F82 ebx=0x10800 ecx=0x2001 edx=0x1789FBFF
I
[AP-VV] source=Scan os=windows pa=0x0009C000 vv=0x0000009C scans=0x00000001 icr_reads=0x00000000
SX
[AP-VV] source=Scan origin=Scan vv=0x0000009C ap=0x00000001 scans=0x00000001 icr_reads=0x00000000
[AP-VV-DB] keep resolved=0x00000002 cpus=0x00000003
[AP-ICR-NMI] doorbell takes=0x00000001
ISX
[AP-VV] source=Cache origin=Scan vv=0x0000009C ap=0x00000002 scans=0x00000001 icr_reads=0x00000000
[AP-VV-DB] drop resolved=0x00000006 cpus=0x00000003
```

Marker sequence: `[AP-VV-INVALIDATE] boot` -> `[AP-EBS] ... [AP-PARKED]` ->
`[AP-VV] source=Scan ...` -> `[AP-VV] source=Scan origin=Scan ap=1` -> doorbell
-> `[AP-VV] source=Cache origin=Scan ap=2` -> `[AP-VV-DB] drop`.
`scans=1`, `icr_reads=0` in every line: the scan ran once, the cache answered
AP2, and the ICR was never read.  Full log:
`docs/logs/svm-ap-cascade-scan.txt`.

### 4.3 Proof 2 - decoy refusal, decoy not chosen (mode 2)

Firmware sha256 `82516D03C763892DE66F202AB8F6A9C42FB04BA0DB0804F108A464AB0AF85D7A`,
wall 41.6 s.  The rig builds the valid Windows page at `0x9C000`, **copies it
byte-for-byte to `0x9D000`**, then zeroes `0x9C000`.  The copy is a working
real-mode trampoline (the `jmp rel16` and the stub are position independent,
and its payload would write `0x9D800`), but its self-PA fields still say
`0x9C000`: `u32[0x9D00E] = 0x9C018 != 0x9D018` and
`u32[0x9D060] = 0x9C67C` is outside `(0x9D000, 0x9E000)`.  The scan must find
**zero** candidates and refuse; then the capture answers AP1 and the cache
answers AP2.

```
COM1:
CI-LAUNCHER: decoy at 0x9D000 (copy of 0x9C000); INIT AP 1
CI-LAUNCHER: decoy: scan must refuse; falling through to the capture
CI-LAUNCHER: decoy refusal + capture fallback - AP1 started at the captured VV PASS
CI-LAUNCHER: decoy was not chosen - its marker stays zero PASS
CI-LAUNCHER: cache tier: INIT AP 2 with no STARTUP
CI-LAUNCHER: cache tier - AP2 started from the captured VV with no second ICR read and no second scan PASS
CI-LAUNCHER: decoy was not chosen for AP2 - its marker stays zero PASS

COM2:
[AP-VV-INVALIDATE] boot
[AP-EBS]
HP[AP-OK]HP[AP-OK][AP-INIT-INTERCEPT-ARMED][AP-PARKED][AP-RET][Sse42Hv] SVM M3: payload CPUID.40000000H reached - launch exits=2011 (cpuid=35 io=1966 msr=10 other=0), io bytes=1966, guest eax=0x60F82 ebx=0x10800 ecx=0x2001 edx=0x1789FBFF
I
[AP-VV] source=Scan-Refused why=no-match count=0x00000000 win=0x00000000 lin=0x00000000 gate=0x00000001 scans=0x00000001
[AP-ICR-ARM] via NMI doorbell
[AP-ICR-NMI] doorbell takes=0x00000001
SX
[AP-VV-DB] keep resolved=0x00000002 cpus=0x00000003
[AP-ICR-CAPTURE] source=Icr icr=0x0100068F
 vv=0x0000008F
 exit=0x0000006E
 rip=0x3ED53B22
 tsc=0x30E878FA
 scans=0x00000001
 icr_reads=0x00000001
 nmi=0x00000001
[AP-START] vv=0x0000008F
 exit=0x00000078
 rax=0x0000BEEF
 rip=0x0000000D
 csbase=0x0008F000
I takes=0x00000001
SX
[AP-VV] source=Cache origin=Icr vv=0x0000008F ap=0x00000002 scans=0x00000001 icr_reads=0x00000001
[AP-VV-DB] drop resolved=0x00000006 cpus=0x00000003
```

`gate=1` says the Windows build was positively identified, so the refusal is
the *predicate's*, not the gate's.  `count=0` is the explicit refusal.  The
capture's `icr=0x0100068F` is the architectural decode (destination 1, STARTUP,
vector `0x8F`) at an RDTSC exit (`exit=0x6E`); `icr_reads=1` for the whole
boot.  The decoy's marker (`0x9D800`) stays zero for both APs: had the scan
chosen it, the AP would have started at `0x9D000`.  `[AP-START] vv=0x8F ...
csbase=0x8F000` is the started guest's own record (HLT exit `0x78`, RAX
`0xBEEF`, RIP `0x0D`).  Full log:
`docs/logs/svm-ap-cascade-decoy-cache.txt`.

### 4.4 Proof 3 - cache tier, no second ICR read and no second scan

The same mode-2 run is proof 3: AP1 was resolved by the **capture**
(`source=Icr`, one ICR read), AP2 by the **cache**
(`source=Cache origin=Icr`, `scans=1` and `icr_reads=1` unchanged).  The
launcher sends **no STARTUP** for AP2, so a second ICR read could not have
produced its VV, and the scan counter did not move: the second AP started from
the cached `0x8F` with no second ICR read and no second scan.  Mode 1 is the
same proof with the scan as the origin (`source=Cache origin=Scan`, `scans=1`,
`icr_reads=0`).

### 4.5 Proof 4 - pin tier, one-CPU guest, no wrong start (mode 3)

Firmware sha256 `F83A7433AC34D4BBBBC41E1749131FD1720FA28A780FEE32670DC84822736A10`,
wall 75.6 s.  The decoy only; no STARTUP ever.  The scan refuses, nothing is
captured, and the AP stays parked.  A bounded 80-PAUSE burst drives the armed
capture to its documented poll limit.

```
COM1:
CI-LAUNCHER: pin tier: INIT AP 1 with no STARTUP and no resolvable page
CI-LAUNCHER: pin tier - no VV resolved, the AP stays parked and no wrong start happened PASS
CI-LAUNCHER: guest-visible enabled CPUs=1
CI-LAUNCHER: pin tier - the guest still sees one CPU PASS

COM2:
[AP-VV-INVALIDATE] boot
[AP-EBS]
HP[AP-OK]HP[AP-OK][AP-INIT-INTERCEPT-ARMED][AP-PARKED][AP-RET][Sse42Hv] SVM M3: payload CPUID.40000000H reached - launch exits=2011 (cpuid=35 io=1966 msr=10 other=0), io bytes=1966, guest eax=0x60F82 ebx=0x10800 ecx=0x2001 edx=0x1789FBFF
I
[AP-VV] source=Scan-Refused why=no-match count=0x00000000 win=0x00000000 lin=0x00000000 gate=0x00000001 scans=0x00000001
[AP-ICR-ARM] via NMI doorbell
[AP-ICR-NMI] doorbell takes=0x00000001
[AP-ICR-NARROW] icr=0x01008500
[AP-ICR-MISS] poll-limit polls=0x00000040
 icr=0x01008500
```

No `[AP-VV] source=...` publish line exists, both marker pages stay zero, and
the guest-visible MADT still reports one enabled CPU.  `[AP-ICR-MISS]
poll-limit polls=0x40` is the 64-exit bound closing the window, after the
first non-STARTUP sample (the INIT deassert, `icr=0x01008500`) narrowed the
arming to PAUSE.  Full log: `docs/logs/svm-ap-cascade-pin.txt`.

### 4.6 Bonus - the Linux predicate and the `+1` (mode 4)

Firmware sha256 `D2EF2E538465593CD5AF5FEF3B17EF9B3E884D99E595FAF00126B271208E9537`,
wall 67.3 s.  A Linux-shaped blob at `P = 0x9C000` with `T = P+0x1000 =
0x9D000`, and no KUSER page at all (the Windows gate refuses).

```
COM1:
CI-LAUNCHER: linux scan: INIT AP 1 with no STARTUP
CI-LAUNCHER: linux scan tier - AP1 started at T>>12 (the code page) PASS
CI-LAUNCHER: linux cache tier - AP2 started from the cached T>>12 PASS

COM2:
[AP-VV-INVALIDATE] boot
[AP-EBS]
HP[AP-OK]HP[AP-OK][AP-INIT-INTERCEPT-ARMED][AP-PARKED][AP-RET][Sse42Hv] SVM M3: payload CPUID.40000000H reached - launch exits=2011 (cpuid=35 io=1966 msr=10 other=0), io bytes=1966, guest eax=0x60F82 ebx=0x10800 ecx=0x2001 edx=0x1789FBFF
I
[AP-VV] source=Scan os=linux pa=0x0009C000 vv=0x0000009D scans=0x00000001 icr_reads=0x00000000
SX
[AP-VV] source=Scan origin=Scan vv=0x0000009D ap=0x00000001 scans=0x00000001 icr_reads=0x00000000
[AP-VV-DB] keep resolved=0x00000002 cpus=0x00000003
[AP-ICR-NMI] doorbell takes=0x00000001
ISX
[AP-VV] source=Cache origin=Scan vv=0x0000009D ap=0x00000002 scans=0x00000001 icr_reads=0x00000000
[AP-VV-DB] drop resolved=0x00000006 cpus=0x00000003
```

`pa=0x9C000` but `vv=0x9D`: the predicate returned the code page, not the
header page, and the AP's marker at `0x9D800` proves where it started.  Full
log: `docs/logs/svm-ap-cascade-linux.txt`.

### 4.7 Exit counts

The pre-cascade fingerprint is the same in all four runs:
`launch exits=2011 (cpuid=35 io=1966 msr=10 other=0)`.  The cascade-specific
exits:

| run | tier that answered | ICR reads | scan attempts | capture exit | AP start exit |
|---|---|---|---|---|---|
| mode 1 scan | Scan then Cache | 0 | 1 | - | HLT (`0x78`) |
| mode 2 decoy | Scan-Refused, then Icr, then Cache | 1 | 1 | RDTSC (`0x6E`) | HLT (`0x78`) |
| mode 3 pin | none (refusal) | 64 polls | 1 | PAUSE polls, `poll-limit` | - |
| mode 4 linux | Scan then Cache | 0 | 1 | - | HLT (`0x78`) |

---

## 5. Profiles, invariants, blobs

* Every profile builds the one image with the AMD-V back-end compiled in
  unconditionally: the shipped image contains **exactly 8** SVM instructions
  (3 `vmrun`, plus `vmmcall`, `vmload`, `vmsave`, `stgi`, `clgi`).  The cascade
  is compiled in; no build drops the AMD-V back-end.
* `SvmApVerifyLaunchInvariant` and `SvmApFailClosed` are unchanged in meaning;
  no `STGI` was added to the AP park path; GIF/EFER.SVME semantics unchanged.
* `hw/blobs` is untouched (the DUET volume is unaffected; the cascade is
  `hw/svm` C code and a rig-only launcher block).
* The Bochs series is the 17 patches including patch 0017
  (`G:\ap-bringup\bochs-svm` is the tree used; no Bochs patch was added for
  this work).

---

## 6. Proved vs inferred, model vs silicon

| claim | state |
|---|---|
| The tiers are tried scan -> cache -> capture -> pin, once per boot for the scan, and the marker names the tier | **proved in Bochs** (sections 4.2-4.6) |
| The Windows predicate matches a page whose self-PA fields point at that page, and refuses a byte-copy at another address | **proved in Bochs** (mode 1 hit, mode 2 zero-match refusal) |
| The build gate refuses when KUSER_SHARED_DATA is absent, and admits a KUSER page with build 19041 | **proved in Bochs** (mode 4 gate=0/no Windows hit; mode 1/2/3 gate=1) |
| The Linux predicate returns `T>>12`, i.e. `(P>>12)+1` | **proved in Bochs** (mode 4: pa=0x9C000, vv=0x9D) |
| AP2 is served from the cache with no second ICR read and no second scan | **proved in Bochs** (modes 1, 2, 4: `scans=1`, `icr_reads` unchanged) |
| Nothing resolvable leaves the AP parked and the guest on one CPU | **proved in Bochs** (mode 3) |
| A real Windows 10/11 build has the KUSER offsets used by the gate | **inferred** from public `_KUSER_SHARED_DATA` layouts; not observed on a live boot here |
| A real Windows low stub matches the predicate | **proved offline** on five builds + four confirmations (`docs/SVM_AP_TRAMPOLINE.md` section 4); not booted here |
| The kernel VA `0xFFFFF78000000000` is readable in the guest's kernel CR3 on a KVA-shadow (KPTI) kernel | **inferred**; the user alias `0x7FFE0000` is the fallback and a fault refuses |
| The scan's `P` really is the OS's page on the board | **not proved**; the gate + exactly-one rule is the safety net, and the cache is the primary mechanism |
| The doorbell is taken at the AP's INIT in silicon | **proved in Bochs for AP1**; the model defers an NMI that lands in a host-mode window, which the rig sidesteps with a CPUID exit.  Silicon takes it at the next guest boundary - **not measured here** |

**Bochs agreeing is not silicon agreeing** (this project has had eleven
conclusions overturned that way).  What a K8/K10 board plus a real OS boot must
still confirm:

1. The board's Windows really allocates the low stub below 1 MiB, the
   `HalpLowStubPhysicalAddress` really equals that page's PA, and the SIPI
   vector really is `PA >> 12`.
2. The board's `KUSER_SHARED_DATA` is readable at the kernel VA through the
   guest's page tables at the AP's INIT exit (KPTI/KVA-shadow off on AMD; the
   user alias fallback); that `NtBuildNumber`, `NtProductType`,
   `NativeProcessorArchitecture` and `NtSystemRoot` read as expected; and that
   the build is one the layout was validated on.
3. All the `docs/SVM_AP_TRAMPOLINE.md` section 4.5 invariants hold for that
   build (especially the 16-bit jump decode and the in-page block gap), and a
   planted decoy yields a refusal, not a start.
4. The Linux blob really is below 1 MiB with `T = P+0x1000` and the
   self-referential ljmpw; `trampoline_start64` is not a SIPI target; a
   `realmode_limit` raise disables the scan rather than extending it.
5. The capture exit after the SIPI really happens in a real boot (timer, IPI,
   HLT, I/O or CPUID exit) and the ICR still holds the STARTUP then.
6. The NMI doorbell is delivered while the sender is in the guest and becomes
   `#VMEXIT(0x61)` at each AP's INIT - the property the cache tier's
   determinism depends on.
7. S3: the OS re-runs AP bring-up with a possibly different trampoline; the
   SVM backend has no S3 re-arm path today, so this must be revisited when one
   is added (and it must call `SvmApVvInvalidate`).

---

## 7. Reproduction

```powershell
# 1) the driver, shipped and launch profiles (0 / 8 SVM instructions)
.\.github\scripts\build-profiles.ps1 -EdkRoot <edk2> -RepoRoot . -OutDir out\vv\prod -Profiles prod
.\.github\scripts\build-profiles.ps1 -EdkRoot <edk2> -RepoRoot . -OutDir out\vv\launch -Profiles prod -SvmLaunch

# 2) one rig firmware per proof: set the launcher's mode in the STAGED copy
#    (the committed default is 0), then build the OVMF rig
#    CI_LAUNCHER_VV_CASCADE = 1..4
.\.github\scripts\prepare-ovmf.ps1 -EdkRoot <edk2> -RepoRoot . -OutDir out\vv\rig -Variant launcher -SvmLaunch

# 3) run 3 CPUs, 1 GiB, the 16-patch Bochs with BX_SUPPORT_SVM=1
#    (tools\icr-capture\run.ps1 writes the bochsrc and stops on the marker)
powershell -File tools\icr-capture\run.ps1 -Bochs <bochs-svm.exe> `
    -Firmware out\vv\rig\OVMF-ci-launcher.fd -Out <run> -Cpus 3
```

The four evidence logs in `docs/logs/svm-ap-cascade-*.txt` are excerpts of
those runs (the launcher's COM1 lines and the driver's AP lines only; the full
COM2 stream is ~17 KB per run and is not committed).

## History notes

* The cascade work started on branch `task/ap-vv-cascade`, based on
  `origin/master` `4667135` and rebased onto `00caa39` (the boot-menu/USB merge
  window) with the `hw/svm` sources byte-identical.  On that rebased tree the
  decoy+capture+cache proof (mode 2) was re-run with firmware sha256
  `F5A57F82BC7665341E32B12B42F0CEE0E1CC668F13206E65E6D1F5BB382B5607`, producing
  the same PASS lines and the same `[AP-VV]` sequence.
* The earlier design dropped the NMI intercept in `SvmApVvDoorbellDisarm()`
  once every parked AP carried a `VV` (`[AP-VV-DB] drop resolved=...`) or on a
  capture miss.  WinPE AMD-V run **50348414996** (2026-12-18) showed why that
  races: the capture resolved on the first ring while the AP was still ringing
  during the BSP's scan, the pending NMI was latched, and clearing the guard
  delivered it to the Windows guest as a hardware NMI (`NMI_HARDWARE_FAILURE`,
  0x80).  The `[AP-VV-DB] drop` lines in the captures below are pre-change
  logs.
* At the time of this work the Bochs series was the 16 patches; patch 0017
  (2026-12-12) made it 17.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | svm/remove-launch-flag | SSE42HV_SVM_LAUNCH removed: the AMD-V backend is compiled in unconditionally and there is no build switch for it. |
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-22 | docs/current-state-cleanup | Removed remaining flag-history and first-run/milestone notes from the current-state text; the events remain in the rows below; no behaviour change. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-18 | bf7baf8 | docs: the four-cell S3 matrix is green on 8c1df88; record the two AMD-V fixes |
| 2026-12-12 | 97dac2c | docs: the Bochs series is seventeen patches everywhere, and NVMe is proved in the model |
| 2026-12-12 | 7dfb2b1 | docs: one-image truth review, and delete the flags that gated nothing |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-11 | 4ba351b | svm: resolve a parked AP's VV by scan, then cache, then capture, then pin |
