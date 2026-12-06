# Bochs 3.1.devel - the harness emulator: baseline, patch series, build

Every piece of evidence this project has produced - the DUET/CSM boots, the
Clover S3 arms, the WinPE framebuffer captures, the fast-log ring runs, the
VMX/APIC diagnostics - came out of a **locally patched Bochs 3.1.devel**.
Until 2026-12-06 only the build configuration (`config.h`, `config-usb.diff`)
and the prebuilt `bochs-3.1-usb-uhci-ehci-ohci.exe` were in git; **the source
edits were not**. This directory now carries them as a patch series against a
pinned upstream baseline, so the emulator can be rebuilt from the repository
alone.

---

## 1. Upstream baseline

| item | value |
|---|---|
| version | `3.1.devel` (`configure.ac`: `VERSION="3.1.devel"`, `VER_DEVFLAG 1`) |
| `CHANGES` marker | `Changes after Bochs 3.1 release:` / `(up to date with commits done till 15 Nov 2026)` |
| exact upstream commit | **`8012eb41ac32fbab381307a0f2debe75a59902d9`** (`Fixed convert/resize mode in bximage.`, 2026-11-17 19:47:10 +0100) |
| repository | <https://github.com/bochs-emu/Bochs> |
| baseline we were supplied | `C:\Users\ejtagle\Downloads\ttt\ttt.zip`, SHA256 `90EE8BB2FDEE2F8A97FD1DD3BB2A6F6E7DFF5019714B0880F4BCFDEA557D56C`, subtree `Bochs/` |
| source root inside it | `Bochs/bochs/` (1246 files) |

The baseline was identified, not assumed: all 1246 baseline files were
SHA256-compared against the upstream commit tree, and against every candidate
commit of 13-19 Nov 2026. `8012eb41a` is the unique minimum, with **2 residual
differences and both are pure CRLF-vs-LF rewrites** (no semantic change):
`build/win32/nsis/bochs.nsi.in` and `patches/bochs-bios-win32.diff` are stored
with CRLF in the supplied archive and with LF in git.

### Obtaining the baseline

```sh
git clone https://github.com/bochs-emu/Bochs.git
git -C Bochs checkout 8012eb41ac32fbab381307a0f2debe75a59902d9
# Bochs source root is Bochs/bochs/
```

Or unpack `ttt.zip` and use `Bochs/bochs/`. Both give the same tree; the
archive is what the patches below were generated and verified against.

### Which local trees this replaces

Two working trees exist on the build host. **Neither is pristine - both are
the same patched tree**, which is why they look identical to each other:

| tree | files | relation to baseline |
|---|---|---|
| `work\duet\bochs_usb` | 1271 | baseline + the 10 patched files + `config.h` (USB build) + `vs2019\` + generated `bxversion.h`/`bxversion.rc` + `build\win32\config.h` |
| `edkenv\Bochs\bochs` | 1271 | **identical to the above except `config.h`** (this one has USB disabled) |

`Bochs/bochs-testing` and `Bochs/bochs-performance` are untouched upstream
directories (0 differences).

---

## 2. What was actually modified

Full recursive diff of `work\duet\bochs_usb` against the baseline:

```
10 files changed, 913 insertions(+), 4 deletions(-)
```

| file | +/- | what it carries |
|---|---|---|
| `iodev/keyboard.cc` | +674 | remote control block: VGA text/RGB dump, key injection, memory dump, `BX_LOADFILE`, guest log ring, guest I/O ports, 20 ms tick |
| `bx_debug/dbg_main.cc` | +175/-2 | remote debugger console over a Win32 named pipe |
| `cpu/init.cc` | +27 | CPU reset resumes at the ACPI firmware waking vector |
| `iodev/fw_cfg.cc` | +10 | `etc/system-states` item so OVMF builds with S3 enabled |
| `bx_debug/debug.h` | +7 | declarations for the remote console entry points |
| `iodev/acpi.cc` | +7 | logs the waking vector on a suspend-to-RAM request |
| `cpu/vmx.cc` | +6 | VMCS-access instrumentation in `VMXReadRevisionID` |
| `gui/siminterface.cc` | +6/-2 | `debug_puts()` writes to the pipe when remote mode is on |
| `gui/siminterface.h` | +4 | `bx_s3_wake_vector` global |
| `iodev/keyboard.h` | +1 | `bx_keyb_c::remote_tick()` |

Two more files, `cpu/cpu.cc` and `cpu/exception.cc`, show a modified mtime in
the working tree but are **byte-identical to the baseline** once CRLF is
normalised - they were opened and saved by the editor, not edited. Five of the
patched files carried a CRLF+BOM save artefact from Visual Studio; the patch
series is normalised to LF and without BOM, which is why it is 913/4 rather
than 916/7.

---

## 3. The patch series (`hw/bochs/patches/`)

Apply in the order given by `patches/series`. Paths are `a/bochs/...`, so the
patches apply at the level of the `Bochs/` directory that contains `bochs/`.

| # | patch | files | adds |
|---|---|---|---|
| 1 | `0001-remote-debugger-named-pipe.patch` | `bx_debug/debug.h`, `bx_debug/dbg_main.cc`, `gui/siminterface.cc` | the remote debugger console |
| 2 | `0002-acpi-s3-wake-vector.patch` | `gui/siminterface.h`, `iodev/acpi.cc`, `cpu/init.cc` | ACPI S3 firmware waking vector |
| 3 | `0003-remote-control-vga-keyboard.patch` | `iodev/keyboard.cc`, `iodev/keyboard.h` | VGA/console inspection, key injection, memory dump, loadfile, log ring |
| 4 | `0004-fw_cfg-ovmf-s3-system-states.patch` | `iodev/fw_cfg.cc` | declares S3 support to OVMF |
| 5 | `0005-vmx-vmcs-instrumentation.patch` | `cpu/vmx.cc` | VMCS-access read instrumentation |

Patch 3 uses `bx_s3_wake_vector`, which patch 2 defines, so the order matters;
patches 1 and 4/5 are independent of the others.

### 0001 - remote debugger console over a named pipe

Stock Bochs' internal debugger reads commands from `stdin` and writes to
`stdout`. That is unusable for automated rigs: the process is started by a
runner, there is no console to type into, and stdout is redirected to a file.
This patch replaces exactly the two console call sites with Win32 named-pipe
I/O on `\\.\pipe\bochsdbg`:

* `bx_dbg_remote_gets()` - creates the pipe and **accepts a client inside the
  read call**, so a controller that connects, sends one command and
  disconnects is detected as a short read and the next prompt re-creates the
  pipe and accepts the next controller. One booted Bochs session can therefore
  be probed any number of times from throw-away processes.
* `bx_dbg_remote_puts()` - writes through the pipe, and re-emits the
  `<bochs:N>` prompt after each accept so the client knows it may send.
* `gui/siminterface.cc::debug_puts()` falls back to `fputs(stdout)` when remote
  mode is off, so non-remote use is unchanged.
* `dbg_printf()` gained an `fflush(stdout)`: with the pipe in use stdout is a
  file, and the reply would otherwise sit in the buffer.

Enabled by `BX_DBG_REMOTE=1`; `BX_DBG_PIPE=<name>` overrides the pipe name.
Requires `_WIN32` and `BX_DEBUGGER`; on other builds the entry points compile
to stubs.

**Harness scripts that depend on it** (`BX_DBG_REMOTE` plus the matching pipe
client): `tools/bochstest/launch_dbg.ps1`, `dbgclient.ps1`, `dbg_park.ps1`,
`apdbg.ps1`, `run_n_dbg.ps1`, `s3break.ps1`, `s3break2.ps1`, `s3dbg2.ps1`,
`kd_ack_run.ps1`, `cpugate_refusal_run.ps1`, `run_m1.ps1`.
Debugger commands these scripts issue over the pipe: `r`, `c`, `sreg`,
`u /`, `xp /`, `pb`, `watch`, `trace`, `dump`.

### 0002 - ACPI S3 firmware waking vector

Stock Bochs treats an ACPI suspend-to-RAM request as a hard reset, so the
guest restarts at the reset vector and the S3 resume path cannot be exercised.
This patch adds `bx_s3_wake_vector` (`gui/siminterface.h`), lets the guest
report the vector through I/O ports `0x4FA..0x4FD` (registered in
`keyboard.cc`, patch 3), and makes `BX_CPU_C::reset()` start execution there
in real mode when it is non-zero (`cpu/init.cc`). `iodev/acpi.cc` logs which
of the two behaviours a suspend will take.

**Harness scripts**: the S3 arms - `s3run.ps1`, `run_v18.ps1` (S3/s3test
builds), `s3break.ps1`, `s3break2.ps1`, `s3dbg2.ps1`, `dbg_park.ps1`, plus the
`*_s3test.efi` / `S3Resume` evidence runs in `tools/bochstest/`.

### 0003 - remote control of the screen, keyboard and guest memory

The largest patch. Enabled purely by environment variables, so no `bochsrc`
change is needed:

| variable | effect |
|---|---|
| `BX_VGA_DUMP=<path>` | writes the 80x25 text screen to `<path>` whenever it changes |
| `BX_VGA_RGB=<path>` | writes a raw RGB framebuffer capture |
| `BX_VGA_GEOM=<w>x<h>x<bpp>@<lfb>` | geometry for the RGB capture |
| `BX_KEYINJECT=<path>` | bytes appended to `<path>` are typed into the guest |
| `BX_MEMDUMP=<hexaddr>,<len>[,<path>[,<delay>]]` | dumps guest physical memory |
| `BX_LOADFILE=<hexaddr>,<path>` | preloads a binary into guest RAM at a fixed address |
| `BX_LOG_RING=<path>` (or `0x<base>,0x<size>[,<path>]`) | drains the guest's in-memory debug-log ring and appends payload bytes |

It also adds a guest-triggerable binary load, used to push test payloads into a
running guest without touching its disk image:

```
0x4F0..0x4F7  guest writes the 64-bit target address, one byte at a time
0x4F8         guest writes 1 to load BX_LOADFILE into that address
0x4F9         guest reads status (0 busy, 1 ok, 2 error)
```

and the log-ring announcement protocol used by
`Sse42HvSerialLib/Sse42HvDebugTransport.h` (`0x4E0..0x4E7` base,
`0x4E8..0x4EB` size, `0x4EC` commit `0x52`; ring header magic `SRLG`,
`0x1000`-byte header, commit words `CMMT`/`WRAP`). The guest side reserves the
block itself, so the host learns the real address instead of being told a
constant.

A 20 ms timer tick (`bx_keyb_c::remote_tick()`) drives the periodic work. The
tick is what makes the dumps reliable: a dump taken too early shows zeros for
memory a later phase has not written yet, hence the optional delay field on
`BX_MEMDUMP`.

**Harness scripts**: `BX_LOADFILE` - 53 scripts (essentially every rig runner,
e.g. `run_sse41.ps1`, `run_v18.ps1`, `run_v28.ps1`..`run_v32.ps1`, `run_par.ps1`,
`wpe_run.ps1`); `BX_VGA_RGB`/`BX_VGA_GEOM` - 14; `BX_VGA_DUMP` - 9
(`vga_cap_run.ps1`, `wpe_run.ps1`, `run_par.ps1`, `run_par_probe.ps1`,
`run_boot.ps1`, `run_csm_probe.ps1`, `run_ide_probe.ps1`, `run_probe.ps1`,
`run_usbdiag.ps1`); `BX_KEYINJECT` - 5 (`vga_cap_run.ps1`, `wpe_run.ps1`,
`run_par.ps1`, `run_par_probe.ps1`, `v37_win_keys.ps1`); `BX_MEMDUMP` - 4;
`BX_LOG_RING` - 7 (`launch_par.ps1`, `launch_par_probe.ps1`,
`par_common.ps1`, `run_par.ps1`, `run_par_probe.ps1`, `build_bochs_ring.ps1`,
`build_fastlog.ps1`).

### 0004 - OVMF ACPI S3 enablement

OVMF reads the fw_cfg item `etc/system-states` (6 bytes) and enables ACPI S3
when byte 3 has bit 7 set (`OvmfPkg/Library/QemuFwCfgS3Lib`). Without the item
the firmware is built without S3 and the guest never offers suspend, so the
S3 rigs could not reach the code under test. The patch adds the item.

**Harness scripts**: every OVMF S3 arm (`run_v18.ps1` S3 builds, `s3run.ps1`,
`run_v31.ps1`/`run_v32.ps1` S3 arms, `vga_cap_run.ps1 -Cfg *s3*`).

### 0005 - VMX VMCS-access instrumentation

`VMXReadRevisionID()` reads the VMCS revision field twice - once with
`BX_VMCS_ACCESS` and once as a plain physical read - and reports both through
`BX_ERROR`. This is diagnostic scaffolding kept from the VMX/APIC
investigation: it distinguishes a genuinely different VMCS mapping from a
VMCS-access-path difference. It is noisy by design and only matters for runs
that read the VMX diagnostics (the `vmxdiag` build logs).

---

## 4. Applying the patches

```sh
# from the directory that contains bochs/  (e.g. Bochs/ or a ttt.zip extraction)
cd Bochs
for p in /path/to/hw/bochs/patches/0*.patch; do
    git -c core.autocrlf=false apply -p1 "$p"
done
```

**Line endings matter.** This host has `core.autocrlf=true` set system-wide
(`git config --system core.autocrlf` returns `true`), and with that setting
`git apply` rewrites every patched file to CRLF - the patched sources then
differ from the tree that was built. Always pass
`-c core.autocrlf=false`. `patch -p1` also works and does not convert.

All five patches were verified to apply, in order, to a fresh extraction of the
baseline, and the result is **byte-identical** to the ten modified files in
`work\duet\bochs_usb` (after the CRLF/BOM normalisation described above).

## 5. Building

The MSVC project files are upstream's, committed here for convenience
(`vs2019/`). Upstream also ships them as
`build/win32/vs2019-workspace/vs2019/`; the committed copies are the same
files, placed where the build steps below expect them.

1. Baseline + patches as in section 4.
2. Copy the build inputs into the source root `bochs/`:
   * `hw/bochs/config.h` - the generated configuration for the USB build
     (authoritative; `config-usb.diff` shows what it changes against
     `config.h.in`). For the **non-USB rig** build use `hw/bochs/config-rig.h`
     instead, which differs only in the four `BX_SUPPORT_USB_*` switches.
   * `hw/bochs/bxversion.h` - the version stamp (`3.1.devel`, local MSVC build).
   * `bxversion.rc` - generated next to it; regenerate with
     `configure`/`bxversion.rc.in` if absent.
   * `hw/bochs/vs2019/*` -> `bochs/vs2019/`.
3. Build x64 Release with VS2019 (v142):

   ```bat
   msbuild vs2019\bochs.vcxproj /p:Configuration=Release /p:Platform=x64 /m
   ```

   The executable lands in `obj-release\bochs.exe`. `bxhub` is known not to
   link on this host with unresolved `vnet_server_c` symbols; it is not needed.

## 6. What the harness needs from Bochs

The rigs rely on the following. Everything in the first block is **added by
our patches**; everything in the second block is **stock upstream**, which the
pinned baseline provides - nothing else is used.

### Added by the patch series (all covered)

| facility | mechanism | used by |
|---|---|---|
| remote debugger console | `BX_DBG_REMOTE`, `\\.\pipe\bochsdbg`, `<bochs:N>` prompts | debugger scripts (11) |
| text screen inspection | `BX_VGA_DUMP` | 9 scripts |
| RGB framebuffer inspection | `BX_VGA_RGB`, `BX_VGA_GEOM` | 14 scripts |
| keyboard injection | `BX_KEYINJECT` | 5 scripts, incl. WinPE keyfeeds |
| guest memory dump | `BX_MEMDUMP` | 4 scripts |
| guest-triggered payload load | `BX_LOADFILE`, ports `0x4F0..0x4F9` | 53 scripts |
| in-guest log ring | `BX_LOG_RING`, ports `0x4E0..0x4EC` | 7 scripts |
| ACPI S3 wake vector | `bx_s3_wake_vector`, ports `0x4FA..0x4FD` | S3 arms |
| OVMF S3 enablement | fw_cfg `etc/system-states` | OVMF S3 arms |
| VMX VMCS tracing | `BX_ERROR` in `VMXReadRevisionID` | VMX diagnostics |

**Nothing the harness uses is missing from the patch series.** The one thing
that is *not* a patch is the build configuration (`config.h`), and both
variants are now committed.

### Stock Bochs features used as-is

* `-debugger` command line, `bx_debug` command set (`r`, `c`, `sreg`, `u /`,
  `xp /`, `pb`, `watch`, `trace`, `dump`) - driven over the patched pipe.
* `bochsrc` options: `megs`, `romimage` (OVMF `OVMF-pure-efi.fd` at
  `0xffe00000`), `vgaromimage`, `cpu: count=..., ips=...`, `display_library:
  nogui`, `vga: extension=vbe`, `ata0-master` flat disk, `boot: disk`,
  `com1: mode=file`, `log:`, `panic: action=report`, `error: action=report`,
  `clock: sync=none`.
* `usb_uhci` / `usb_ohci` / `usb_ehci` device models and the CL-GD54xx VGA
  model - compiled in by `config.h`, source unmodified.
* the 0xB8000 text framebuffer and `vga_update_text` path - unmodified; the
  patch only *reads* the text buffer.

## 7. Reproducibility

* committed binary: `bochs-3.1-usb-uhci-ehci-ohci.exe`, 2,621,440 bytes,
  SHA256 `2F03B8D8C2885265C36FAC9967972CB4986B09E8E75029DC42C79662C41E5321`
  - identical to `work\duet\bochs_usb\obj-release\bochs.exe`, i.e. the file the
  USB rig actually runs.
* the non-USB rig binary `edkenv\Bochs\bochs\obj-release\bochs.exe` is
  2,457,600 bytes, SHA256
  `899EC09DDB3BB826A70046353CE86C43442FB206DE6DF01427A95F763CE3AE30`,
  built from the same patched sources with `hw/bochs/config-rig.h`.

BUILD_RESULT_PLACEHOLDER

## 8. Caveats

* `config.h` is a generated file that was committed because it is the
  configuration the evidence was produced with. It was produced by Bochs'
  `configure` on this host; `config-usb.diff` shows its delta against
  `config.h.in` but the full file is authoritative.
* `bxversion.h` / `bxversion.rc` embed a build timestamp, so two builds of the
  same sources are not bit-identical (the PE header timestamp differs even when
  every object matches).
* The patches are against **this** baseline commit. They are small and
  localised, so they will probably apply to nearby upstream revisions with
  fuzz, but only `8012eb41a` is verified.

## 9. Licence

Bochs is LGPL-2.1-or-later. The patched sources and the redistributed
executable are covered by that licence; the patches are offered under the same
terms.
