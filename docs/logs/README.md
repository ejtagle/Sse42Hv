# Published boot evidence: what is here, where it came from, what it shows

This directory is the **text** half of the evidence the boot matrix publishes
(`docs/CI.md`, "The boot matrix").  The bytes (full COM1/COM2 captures, the
Bochs logs, the framebuffer PNGs) live in the workflow artifacts; this
directory holds the small logs that are useful to read without an Actions
login, with the provenance that makes each one citable.

**Everything in here is emulated hardware.**  Bochs 3.1 with
`cpu: model=core2_penryn_t9600` for the VT-x logs, and
`cpu: model=turion64_tyler` (AMD K8 rev G, AMD-V) for the two SVM logs - both
named in the row.  A log proves what the emulator
did on the date and commit named in its header; it says nothing about the
target machine.

## Index

| file | source | commit | date | what it shows |
|---|---|---|---|---|
| [`svm-k8-m2-com2.txt`](svm-k8-m2-com2.txt) | **local** run, `bochs.exe` built from baseline + `hw/bochs/patches/0001..0010` with `BX_SUPPORT_SVM 1`, `cpu: count=2, model=turion64_tyler` | `feat/svm-amd-v` + phase-2 working tree (the code commit names the exact tip) | 2026-12-08 | **M2: the emulator product runs on the AMD-V backend.**  COM2 of the `-SvmLaunch` driver in an OVMF rig: the AMD gate probes the K8 (SVM rev 1, NASID 64, `EDX=0x0` - no NPT/NRIP/decode assist), M1 passes with an **APM-clean VMCB** (no VMRUN-intercept bit - only legal with harness patch 0010), and then `SVM M2: PASS on 2 CPU(s)`: on **each** of two CPUs, `exits=3 (ud=2 hlt=1 other=0)`, `emulated=2`, `EXITCODE 0x46` twice at the two `#UD` instructions, the guest read `POPCNT=13` and `CRC32=0x92A950E4` from its own memory and its own compare set `verdict=1`, and the HSAVE page's `RIP`/`RSP`/`RAX` matched the trampoline's return label, the recorded host `RSP` and the VMCB physical address (`-> 1/1/1`).  CPU0 and CPU1 have distinct VMCB/HSAVE pages and distinct host stacks |
| [`svm-k8-m3a-com2.txt`](svm-k8-m3a-com2.txt) | **local** run, the same patched `bochs.exe` as the M2 row (`BX_SUPPORT_SVM 1`), `cpu: count=2, model=turion64_tyler` | `feat/svm-amd-v` `d24e6db` + the phase-3 working tree | 2026-12-09 | **M3a + EVENTINJ + the decoder.**  COM2 of the `-SvmLaunch` driver: M1 passes with the CPUID length now coming from the decoder (`RIP ...005 -> ...007`), M2 still passes on both CPUs, then `SVM M3a: CPU0 (PASS)`: with 32-bit PAE paging on, the guest's `POPCNT`/`CRC32` memory operands address `X=0x3F959000`, which the guest's own tables map to `Y=0x3F954000`; `exits=3 (ud=2 hlt=1 other=0)`, the guest read `13`/`0x92A950E4` and its own verdict is `1`.  The **control run** repeats the identical guest with the backend paging hook cleared: the emulator then translates `X` with the host's CR3, reads the decoy frame and the guest gets `popcnt=32`, `crc32=0x831EEF9D` (the architectural CRC32C of four zero bytes), `verdict=0` - the hook is load-bearing.  `SVM EVENTINJ: PASS`: the guest installed its own IDT with `LIDT`, executed `UD2`, the VMM injected `#UD` through `VMCB.EVENTINJ`, the guest's handler wrote its marker and the guest continued after `IRET` (`handler=0x5EED1234 continued=0xC0DE5678`, `idt=0x3F95A000/0x7FF`).  `SVM decode: PASS - 100/100 real encodings, bounds-check=PASS`, including an `INVLPG` read through the M3a guest's paging.  The fail-closed refusal record is still published |
| [`svm-k8-launch-com2.txt`](svm-k8-launch-com2.txt) | **local** run, `bochs.exe` from baseline + `0001..0009` with `BX_SUPPORT_SVM 1`, `cpu: model=turion64_tyler` | phase-1 tip `a7fad5b` | 2026-12-08 | **M1: the first VMRUN.**  the AMD gate's probe, then `SVM launch test: PASS - VMRUN #1 EXITCODE=0x72 at RIP=0x3EDF4005 (CPUID, guest RAX=0x80000001); VMRUN #2 EXITCODE=0x78 at RIP=0x3EDF4007 (HLT); 2 exits total`, and the fail-closed refusal with the named stage-13 record.  Proves entry/exit, the `EXITCODE` offset and the no-NRIP `RIP += 2` advance - not the trampoline, which did not exist yet |
| [`svm-k8-m3b-com2.txt`](svm-k8-m3b-com2.txt) | **local** run, the same patched `bochs.exe` as the M2/M3a rows (`BX_SUPPORT_SVM 1`), `cpu: count=2, model=turion64_tyler` | `feat/svm-amd-v` + the phase-4 working tree | 2026-12-09 | **M3b: the guest owns its paging, and the CR intercept policy.**  COM2 of the `-SvmLaunch` driver: M1, M2 (2 CPUs), M3a (with its decoy control), EVENTINJ and the decoder all still pass, then `SVM M3b: CPU0 (PASS)`: launched **unpaged** (`entry cr0=0x11 cr3=0x0`), the guest writes `CR4.PAE`, loads its own `CR3` (`0x3F956000`) and sets `CR0.PG` itself - three write intercepts (`cr0w=1 cr3w=1 cr4w=1`) - then reads `POPCNT` through a virtual address `V=0x3F959000` that only its own tables map to `Y=0x3F954000` (`popcnt=13`, not the decoy's 32).  Its read-backs are exactly what it wrote (`cr0=0x80000011 cr3=0x3F956000 cr4=0x20`, verdict 1) while the host's live CR3 `0x3FC01000` is never visible; `cr3-while-armed=1` and `pg@0x3F95302A` show the CR3 write did not leave the illusion and the guest's own `mov cr0` did.  `exits=10 (ud=1 hlt=1 cr=5+3 other=0)`.  **Controls**: with the write intercepts cleared the read shadow is never updated and the guest reads back the launch values (`cr0=0x11 cr3=0x0 verdict=0`); with the read intercepts cleared and the VMCB seeded with the host CR3, the guest reads the host's page-table base (`leakedHostCr3=1`).  `SVM CR policy: PASS - 35/35 cases` (the first boot of the table failed 2/35 on two bad test vectors, which the KAT named - see `docs/SVM_DESIGN.md` §13.1).  The fail-closed refusal record is still published |
| [`svm-k8-m3c-policy-com2.txt`](svm-k8-m3c-policy-com2.txt) | **local** run, the same patched `bochs.exe` as the M2/M3a/M3b rows (`BX_SUPPORT_SVM 1`), `BX_SVM_IOPM_ALL_CPL=1`, `cpu: count=2, model=turion64_tyler`, OVMF `out/p5c-rig/OVMF-ci-launcher.fd` | `feat/svm-phase5b` + the phase-5c working tree (the KAT fix is `c0e1df4`) | 2026-12-09 | **83/83, M3c, and the armed launch.**  COM2 of the `-SvmLaunch` driver: M1, M2 (2 CPUs), M3a, M3b and the CR policy (35/35) still pass; `SVM M3c: PASS` with 7 MSR and 9 I/O exits; then the gate that phase 5b could not pass - `SVM MSR/IO policy: PASS - 83/83 cases; 21 MSR rows (14 intercepted, 7 pass-through), 8 UART ports intercepted, both MSRPM layouts programmed`.  The entry path continues: `SVM: relocated call PASS - probe ran at 0x3EB52ED4` in the copy, `SVM: deferred launch ARMED`, `SVM: TEST marker protocol published`, and `SVM identity map: PASS - host CR3 0x3FC01000 -> 0x3FB60000 ... guest marker=0xC3D1D0A5`.  The CI launcher then dispatches and reaches `ReadyToBoot - arming the deferred handoff (one timer tick)`; the 10 ms handoff timer never signals, so `ExitBootServices` and M3 are **not** reached (the new gate, section 15.8 of `docs/SVM_DESIGN.md`) |
| [`svm-k8-m3c-policy-com1.txt`](svm-k8-m3c-policy-com1.txt) | same run, COM1 | same | 2026-12-09 | **The launcher reaches ReadyToBoot and stops.**  `CI-LAUNCHER: DXE driver entry reached`, `ReadyToBoot notification armed`, `ReadyToBoot - arming the deferred handoff (one timer tick)`, then `BdsDxe: No bootable option or device was found` and the Boot Manager prompt.  No `calling ExitBootServices`, no guest CPUID marker: the handoff timer never signals (the new gate, section 15.8 of `docs/SVM_DESIGN.md`) |
| [`rig-linux-2cpu-run-48081617616-com1.txt`](rig-linux-2cpu-run-48081617616-com1.txt) | **CI**, `rig` run `48081617616`, job `boot-linux-2cpu` | `fd871d9` | 2026-12-08 | **The Linux guest boot, observed.**  COM1 from the loader's first line.  `hdr.type_of_loader=0x...ff` (the 2026-12-08 fix - without it the kernel discards the initrd), `screen_info: VESA LFB 1280x800x32 lfb=0x80000000 pitch=5120` (the firmware has a real GOP thanks to `--pci-vga`), and then the kernel's **own** log: `RAMDISK: [mem 0x214f5e90-0x214f6fff]`, `Move RAMDISK from ... to 0x3ff6f000`, `smp: Brought up 1 node, 2 CPUs`, `Unpacking initramfs...`, `Console: switching to colour frame buffer device 160x50`, `fb0: VESA VGA frame buffer device`, `Run /init as init process` - followed by the guest init: `GUEST: entry build=2cpu`, `GUEST: kver=...`, `GUEST: cmdline=...`, `GUEST: cpuinfo processors=2`, `GUEST: online=[0-1]`, `GUEST: madt type9=0 type0=0`, `GUEST: X2APIC-ABSENT` (this arm runs the xAPIC profile), `GUEST: SMP-OK`, `GUEST: DONE`.  No `Kernel panic`, no `VFS: Cannot open root device` |
| [`rig-linux-2cpu-run-48081617616-com2.txt`](rig-linux-2cpu-run-48081617616-com2.txt) | same run/job | `fd871d9` | 2026-12-08 | COM2, the whole driver log of that same boot: `[KAT] === Summary: 174 passed, 0 failed ===` (static floor 170), `detected 2 logical CPU(s)`, `initialising VMX`, `launching BSP guest (VMLAUNCH, deferred)`, `ExitBootServices: host state is in reserved memory`, and the post-EBS `MODE CR3w` stream with `efer=0xD01` showing the kernel executing in VMX non-root.  No triple-fault marker, no `FATAL-HALT`, no VM-entry failure, no launch-gate refusal |
| [`rig-linux-2cpu-run-47889048264-com2.txt`](rig-linux-2cpu-run-47889048264-com2.txt) | **CI**, `rig` run `47889048264`, job `boot-linux-2cpu` | `3032dd0` | 2026-12-07 | **The run that named the silence.**  COM2 with the bounded post-`ExitBootServices` handoff trace on: one line per VM exit with reason, guest RIP, CR0/CR3/EFER and a page walk.  It shows the kernel reaching `reset_early_page_tables`, `__early_make_pgtable` (the early `#PF` for `__va(boot_params)` being handled), `load_ucode_bsp`, and then `#UD` at `cgroup_init_subsys+0xca` (`C4 E2 79 F7 D2`, **SHLX**) followed by `#UD` inside `vsnprintf+0xa9` (`C4 E2 42 F7 ..`, **SARX**) until the machine dies.  BMI2 instructions in a Penryn guest: the CI kernel was built for the runner compiler's default `-march` (x86-64-v3), not for the emulated CPU |
| [`bootmenu-linux-run-47883925461-com1.txt`](bootmenu-linux-run-47883925461-com1.txt) | **CI**, `rig` run `47883925461`, job `bootmenu-linux` | `4ded1f0` | 2026-12-07 | COM1 from the loader's first line: the loader's whole **handoff description** - `cmd_line_ptr` and the command-line bytes (`earlyprintk=serial,ttyS0,115200`, `earlycon=uart8250,io,0x3f8`, `console=tty0 console=ttyS0`), `hdr.version`/`code32_start`, the initrd image/size in `boot_params`, `acpi_rsdp`, all 35 e820 entries (base/len/type), `screen_info`, and the **native EFER programming** (`0x500 -> 0xD01`, SCE|NXE) - then `ExitBootServices` and the jump.  The real 6.10.14 kernel is entered at `0x10000000` and prints **nothing** for 600 s |
| [`bootmenu-linux-run-47883925461-com2.txt`](bootmenu-linux-run-47883925461-com2.txt) | same run/job | `4ded1f0` | 2026-12-07 | COM2: `exit-summary why=ebs total=52` (the deferred VMLAUNCH inside the loader's `ExitBootServices`), `MODE CR3w cpu0 rip=0x1000004D ... efer=0xD01` (the kernel's first CR3 write now runs with NX enabled; the same line read `efer=0x500` in run 47861236365), **no `MODE EFER` line** (the kernel's own `Setup EFER` write is skipped because the value is already there), and `[Gfx] VBE 4F03 refused` - this chain has no VBE linear framebuffer, which is why `screen_info` describes VGA text |
| [`bootmenu-linux-run-47861236365-com1.txt`](bootmenu-linux-run-47861236365-com1.txt) | **CI**, `rig` run `47861236365`, job `bootmenu-linux` | `646c598` | 2026-12-07 | COM1 of the CI arm: SeaBIOS boots the release image, the menu enumerates the second disk (`LINPAY`), starts `harness/SelfTest.efi`, the loader calls `ExitBootServices`, and the **real 6.10.14 kernel** is entered at `0x10000000`.  It then printed **nothing** for 600 s: the arm is red on the kernel, not on the menu/loader |
| [`bootmenu-linux-run-47861236365-com2.txt`](bootmenu-linux-run-47861236365-com2.txt) | same run/job | `646c598` | 2026-12-07 | COM2: the driver's `exit-summary why=ebs total=52` at that `ExitBootServices` and the `MODE CR3w` / `MODE EFER` lines showing the guest executing the kernel entry in VMX non-root - the ordering proof |
| [`bootmenu-winpe-run-47867737029-com1.txt`](bootmenu-winpe-run-47867737029-com1.txt) | **CI**, `winpe` run `47867737029`, job `winpe` (boot-menu step) | `2f5001c` | 2026-12-07 | COM1: the release image's menu enumerates the WinPE disk as volume 2, lists `\EFI\BOOT\BOOTX64.EFI` and `\EFI\Microsoft\Boot\bootmgfw.efi`, and starts the **Windows Boot Manager** from the second disk; Windows prints `Loading files...`.  The WinPE console was not reached |
| [`bootmenu-winpe-run-47867737029-com2.txt`](bootmenu-winpe-run-47867737029-com2.txt) | same run/job | `2f5001c` | 2026-12-07 | COM2: `exit-summary why=ebs total=2` - the Windows OS loader's own `ExitBootServices` under the hypervisor - then the MODE CR3w / ACPI PM1a (`0xB004`) lines after the handoff.  No `WINPE-CONSOLE-REACHED` |
| [`bootmenu-linux-local-com1.txt`](bootmenu-linux-local-com1.txt) | **local** validation run, no CI run ID | release image built by the release tree at `b9e9725` (its `Sse42HvBootMenu.c` is byte-identical to this tree); `harness/SelfTest.c` from this commit | 2026-12-07 | COM1: same chain locally against the synthetic ELF64 (the host cannot build a vmlinux); the loader reserves `boot_params`, builds the e820 map and calls `ExitBootServices`.  The loader/handoff proof, **not** a Linux boot |
| [`bootmenu-linux-local-com2.txt`](bootmenu-linux-local-com2.txt) | same run | same | 2026-12-07 | COM2: the driver's handoff proof for that `ExitBootServices` - `exit-summary why=ebs total=52` and the `MODE CR3w` / `MODE EFER` lines showing the guest still executing at the kernel entry.  The image ships the **prod** profile (`DEBUG_ERROR`), so the INFO banner and the KAT summary are not on the wire (the arm asserts the menu's own `driver ACTIVE - KAT passed` line instead) |

The WinPE cell's framebuffer capture (`winpe-output/bootmenu-console.png`, 4,783 B) is **blank**: the boot ended before a graphics console existed, so it is published as evidence of that fact, not as a WinPE screenshot.

There is **no committed Linux screenshot** here, but the 2-CPU arm now
captures one, and the history matters: the guest's framebuffer console comes up
(both `fb0: VESA VGA frame buffer device` and `Console: switching to colour
frame buffer device` are in the COM1 log above), yet the old host-side hook
(`BX_VGA_RGB`, Bochs patch `0003`) read the frame with
`DEV_MEM_READ_PHYSICAL()` and answered `0xFF` for all 4,096,000 bytes after
Linux moved the VGA BAR.  Patch `0008` fixed the hook (it reads the adapter's
live window), and patch `0015` fixed the reason the guest moved the BAR: the
emulated ACPI `_CRS` window contradicted the aperture OVMF had used.  The arm's
artifact now carries `vga-before.png` (the firmware screen) and `vga.png` (the
kernel's fbcon screen), and step 11 asserts the kernel's console text is in the
latter and absent from the former.  The log excerpts in this directory remain
the serial record; the screen is in the run artifact, not committed here.  See
`docs/CI.md` and `docs/screenshots/README.md`.

## What the CI runs publish (artifact names to link)

Per-push, `rig.yml` (`bootmenu-linux`, EXPERIMENTAL):

| artifact | file | what it shows |
|---|---|---|
| `bootusb-image` | `Sse42Hv_BootUSB.img`, `bootusb_verify.json`, `bootusb_layout.json` | the release-candidate bytes the arm booted (sha256 also recorded in `RESULT_linux.json`) |
| `bootmenu-linux-output` | `com1_linux.out` | the boot manager's `SSE42HV-BOOTMENU:` marker stream, the loader's progress, the **kernel console** (`Linux version 6.10.14`, `Run /init as init process`, `GUEST: DONE`) |
| `bootmenu-linux-output` | `com2_linux.out` | DUET console echo + the driver's `exit-summary why=ebs` (the handoff proof) |
| `bootmenu-linux-output` | `RESULT_linux.json`, `bochsrc_linux.txt`, `bochs_linux.log` | invocation, timings, stop reason, image/loader/BIOS hashes, the exact bochsrc |
| `bootmenu-linux-output` | `assertion-evidence.txt`, `assertion-errors.txt`, `kat-audit.txt` | what the assertion observed and what (if anything) was missing |

Nightly, `winpe.yml` (`bootmenu-winpe`, EXPERIMENTAL; same job as the OVMF
WinPE arm):

| artifact | file | what it shows |
|---|---|---|
| `winpe-output` | `com1_bootmenu.out`, `com2_bootmenu.out` | the menu starting the **Windows Boot Manager** from the WinPE disk, and the Windows OS loader's own `exit-summary why=ebs` |
| `winpe-output` | `bootmenu-console.png` | a real `BX_VGA_RGB` framebuffer capture of the **WinPE console**, converted with `tools/raw2png.py`; the caption must say it is emulated and that the payload was the in-job WinPE media |
| `winpe-output` | `bootmenu-assertion.txt`, `RESULT_bootmenu.json` | the staged verdict and the probe's record |
| `bootusb-image` (same run) | `Sse42Hv_BootUSB.img` | the release-candidate image used as the boot disk |

The WinPE media, `boot.wim` and the WinPE disk image are **never** uploaded:
the arm builds them on the runner, boots them there, and deletes them in the
same job (`docs/CI.md`, "The licence boundary").  The PNG is a screen capture,
not media.

## What is not here

* **A committed Linux screenshot.**  The 2-CPU OVMF arm captures
  `rig/vga.png` and the pre-console `rig/vga-before.png` in its run artifact,
  and step 11 asserts the kernel's console text is in the final frame; the
  frames are not copied into this directory because they belong to a specific
  run (see `docs/screenshots/README.md` for the provenance rule).  The
  boot-menu chain still has no linear framebuffer to capture: its VGA BIOS
  refuses the VBE query (`[Gfx] VBE 4F03 refused`), so a `BX_VGA_RGB` frame
  there is blank and none is published.  The Linux arm's path is wired **and
  observed**; `docs/CI.md` records the assertion and the measured pixels.
* **A CI run ID for the local files above.**  They were produced before the
  push that added the jobs, to tune the assertions and to prove the chain
  locally; the CI run IDs for the same arms are recorded in `docs/CI.md` and in
  the job annotations/artifacts of the run.
* **S3.**  The boot-menu cells are one-vCPU configurations; the project's S3
  rule requires two vCPUs, so S3 is not part of this matrix.
