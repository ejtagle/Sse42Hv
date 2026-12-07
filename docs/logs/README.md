# Published boot evidence: what is here, where it came from, what it shows

This directory is the **text** half of the evidence the boot matrix publishes
(`docs/CI.md`, "The boot matrix").  The bytes (full COM1/COM2 captures, the
Bochs logs, the framebuffer PNGs) live in the workflow artifacts; this
directory holds the small logs that are useful to read without an Actions
login, with the provenance that makes each one citable.

**Everything in here is emulated hardware.**  Bochs 3.1 with
`cpu: model=core2_penryn_t9600`, not a board.  A log proves what the emulator
did on the date and commit named in its header; it says nothing about the
target machine.

## Index

| file | source | commit | date | what it shows |
|---|---|---|---|---|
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

* **A Linux screenshot.**  The configuration half of that is fixed (the guest
  kernel builds `CONFIG_FB`/`CONFIG_FB_VESA`/`CONFIG_FRAMEBUFFER_CONSOLE` and
  the loader fills `boot_params.screen_info`); what is missing is a linear
  framebuffer to paint on.  The loader's own `screen_info:` line says which
  chain has one, and both CI chains report `VGA text 80x25 (no GOP linear
  framebuffer)` - the boot-menu chain's VGA BIOS refuses the VBE query
  (`[Gfx] VBE 4F03 refused`).  A `BX_VGA_RGB` frame there is blank, so none is
  published.  The OVMF Linux arm's runner captures and converts the
  framebuffer (`rig/vga.png` in its artifact) for a firmware that does have a
  graphics console; that path is wired, not yet observed.
* **A CI run ID for the local files above.**  They were produced before the
  push that added the jobs, to tune the assertions and to prove the chain
  locally; the CI run IDs for the same arms are recorded in `docs/CI.md` and in
  the job annotations/artifacts of the run.
* **S3.**  The boot-menu cells are one-vCPU configurations; the project's S3
  rule requires two vCPUs, so S3 is not part of this matrix.
