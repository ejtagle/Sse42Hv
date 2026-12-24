# Bochs 3.1.devel - the harness emulator: baseline, patch series, build

Every piece of evidence this project has produced - the DUET/CSM boots, the
Clover S3 arms, the WinPE framebuffer captures, the fast-log ring runs, the
VMX/APIC diagnostics - came out of a **locally patched Bochs 3.1.devel**.
This directory carries the source edits as a patch series against a pinned
upstream baseline, alongside the build configuration (`config.h`,
`config-usb.diff`) and the prebuilt `bochs-3.1-usb-uhci-ehci-ohci.exe`, so the
emulator can be rebuilt from the repository alone.

The series also adds **`core2_duo_merom_t7700`**, a 65 nm Core 2 CPU model that
has no SSE4.1, no SSE4.2, no POPCNT and no XSAVE.  Bochs 3.1 ships only the
Penryn model, which has SSE4.1 in hardware; without a model that lacks it, the
SSE4.1 emulator is never reached by a guest on any rig.  Section 3.7 is the
model table and the evidence; the model is patch 0006.

---

## 1. Upstream baseline

| item | value |
|---|---|
| version | `3.1.devel` (`configure.ac`: `VERSION="3.1.devel"`, `VER_DEVFLAG 1`) |
| `CHANGES` marker | `Changes after Bochs 3.1 release:` / `(up to date with commits done till 15 Nov 2026)` |
| exact upstream commit | **`Fixed convert/resize mode in bximage.`** (full hash and date in History notes) |
| repository | <https://github.com/bochs-emu/Bochs> |
| baseline we were supplied | `C:\Users\ejtagle\Downloads\ttt\ttt.zip`, SHA256 `90EE8BB2FDEE2F8A97FD1DD3BB2A6F6E7DFF5019714B0880F4BCFDEA557D56C`, subtree `Bochs/` |
| source root inside it | `Bochs/bochs/` (1246 files) |

The baseline was identified, not assumed: all 1246 baseline files were
SHA256-compared against the upstream commit tree, and against every candidate
commit in the surrounding window. The pinned commit is the unique minimum, with **2 residual
differences and both are pure CRLF-vs-LF rewrites** (no semantic change):
`build/win32/nsis/bochs.nsi.in` and `patches/bochs-bios-win32.diff` are stored
with CRLF in the supplied archive and with LF in git.

### CPU models in the upstream baseline

Bochs 3.1.devel's CPU database (`cpu/cpudb/`) has exactly one Core 2 model,
`core2_penryn_t9600`.  There is no Merom/Conroe/Kentsfield model in this
release, and there is none in the 2.5.1, 2.6.11, 2.7 or 2.8 releases either
(their `cpudb` directories were checked).  In particular
**`core2_duo_merom_t7700` is not an upstream Bochs model**; the name is used by
this repository for the model patch 0006 adds, chosen to match the CPU class
`docs/ISA_BASELINE.md` admits (65 nm Core 2, family 6, model `0x0F`).  Patch
0006 registers it in the same `cpudb` list as every other model, so
`cpu: model=core2_duo_merom_t7700` is a normal Bochs model selection.

### Obtaining the baseline

```sh
git clone https://github.com/bochs-emu/Bochs.git
# full hash of the pinned commit is recorded under History notes
git -C Bochs checkout <pinned-baseline-commit>
# Bochs source root is Bochs/bochs/
```

Or unpack `ttt.zip` and use `Bochs/bochs/`. Both give the same tree; the
archive is what the patches below were generated and verified against.

### Which local trees this replaces

Two working trees exist on the build host. **Neither is pristine - both are
the same patched tree**, which is why they look identical to each other:

| tree | files | relation to baseline |
|---|---|---|
| `work\duet\bochs_usb` | 1274 | baseline + the 14 patched files + the 3 added model files + `config.h` (USB build) + `vs2019\` + generated `bxversion.h`/`bxversion.rc` + `build\win32\config.h` |
| `edkenv\Bochs\bochs` | 1274 | **identical to the above except `config.h`** (this one has USB disabled) |

`Bochs/bochs-testing` and `Bochs/bochs-performance` are untouched upstream
directories (0 differences).

---

## 2. What was actually modified

Full recursive diff of the patched tree against the baseline:

```
48 files changed, 8024 insertions(+), 21 deletions(-)
```

That is 41 existing files plus 7 new ones.  The first five patches account for
10 files and 1050/7 of the lines (the same 913/4 net of the CRLF/BOM
normalisation described below); patch 0006 (the Merom model) accounts for
7 files and 517 insertions; patch 0007 (the USB backing-image swap) accounts
for the remaining 7 files and 419 insertions (it edits ten files, but three of
them - `bx_debug/dbg_main.cc`, `bx_debug/debug.h`, `iodev/keyboard.cc` - are
already in the table above); patch 0008 (the framebuffer capture) adds the
remaining 3 files and 144 insertions, plus another 113 lines in
`iodev/keyboard.cc`; patch 0009 (the ICH7 SPI flash controller) adds 4 files
and 636 insertions, all in existing files; patch 0010 (the AMD SB and nVidia MCP SPI models) adds 728 insertions in the same two `iodev/pci2isa` files; patch 0011 (SVM harness fidelity) adds 2 files and 314/4 - `cpu/svm.cc` and `cpu/svm.h`, which no earlier patch touches; patch 0015 (the ACPI 32-bit PCI window) adds 102/3 in `bios/acpi-dsdt.dsl` and `iodev/acpi_tables.{cc,h}`; patch 0016 (the SVM IOPM timing) adds 60/1 in `cpu/io.cc`, which no earlier patch touches.  Patch 0017 (the NVMe controller) adds 2 files and
1438 insertions - `iodev/nvme.{cc,h}` plus four existing files.  Patch 0018
(the virtio-gpu 2D device) adds 2 new files - `iodev/virtio_gpu.{cc,h}`, 1736
lines - and edits `iodev/devices.cc`, `iodev/Makefile.in`, `plugin.h` and the
`vs2019` `iodev.vcxproj`, 18 insertions across the four; the series total is
1754/0 for that patch.  Patch 0019 (`cpu/smm.cc` 31/2 + `cpu/vmx.cc` 20/4)
makes a guest-mode RSM restore the SMM save state exactly as the handler left
it, and lets the next VM entry accept that state.  SeaBIOS's emulator build
switches between 16-bit and 32-bit mode by SMM save-state manipulation
("call32 via SMI", src/fw/smm.c: the handler copies a prepared state over the
save area and sets RIP to the target).  The save state records the guest's
real-mode-view CR0 (measured: 0x10010, PE=PG=NE=0) and the state the handler
installs for the switch has CR0.PE/PG clear; Bochs's vmx-mode RSM rule ("set
PE/NE/PG", plus check_CR0) either panicked ("attempt to clear CR0.NE in vmx
mode") or resumed a state the handler did not ask for (the first exception is
undeliverable: "gate descriptor is not valid sys seg").  `smm.cc` therefore
treats the guest-mode RSM as the plain RSM the emulator build was written
for (no CR0 forcing, no vmx-mode check_CR0; host branch unchanged), and
`vmx.cc` relaxes the VMENTER guest-state checks for that PE=0 restart state:
the CR0.FIXED0 rule drops PE/PG/NE, the x86-64 CR0.PG/CR4.PAE checks, the
CS type rule and the vmx-mode check_CR0 rule are skipped while CR0.PE=0.  The
totals above are the full
series applied to the pinned baseline.

| file | +/- | what it carries |
|---|---|---|
| `iodev/keyboard.cc` | +840 | remote control block: VGA text/RGB dump, key injection (text, cursor, `+`/`-` and the delivery-path switch), memory dump, `BX_LOADFILE`, guest log ring, guest I/O ports, 20 ms tick, the device-side framebuffer read with its flat-frame self-check |
| `iodev/devices.cc` | +13 | one `keyinject-route:` line per injected key while `BX_KEYINJECT` is set, naming the emulator's own routing decision (`usb_handled=1` = the USB keyboard consumed it, `0` = it fell through to the 8042) |
| `iodev/iodev.h` | +10 | the VGA stub's `get_lfb_base()`/`get_lfb_size()`: where the adapter *currently* serves its linear framebuffer |
| `iodev/display/vga.h` | +2 | the same two accessors on `bx_vga_c` |
| `iodev/display/vga.cc` | +19 | their implementation: `vbe.base_address` (kept in step with the PCI BAR) and the adapter's memory size |
| `bx_debug/dbg_main.cc` | +175/-2 | remote debugger console over a Win32 named pipe |
| `cpu/init.cc` | +27 | CPU reset resumes at the ACPI firmware waking vector |
| `iodev/fw_cfg.cc` | +10 | `etc/system-states` item so OVMF builds with S3 enabled |
| `bx_debug/debug.h` | +7 | declarations for the remote console entry points |
| `iodev/acpi.cc` | +7 | logs the waking vector on a suspend-to-RAM request |
| `cpu/vmx.cc` | +6 | VMCS-access instrumentation in `VMXReadRevisionID` |
| `cpu/svm.cc` | +282/-4 | patch 0011: the architectural host state-save page (`VM_HSAVE_PA`), its verification on `#VMEXIT`, the removal of the non-architectural VMRUN-intercept requirement, and the HSAVE-page comment block |
| `cpu/svm.h` | +36 | patch 0011: the `SVM_HSAVE_*` field aliases (the host page uses the VMCB save-area layout) |
| `gui/siminterface.cc` | +6/-2 | `debug_puts()` writes to the pipe when remote mode is on |
| `gui/siminterface.h` | +4 | `bx_s3_wake_vector` global |
| `iodev/keyboard.h` | +1 | `bx_keyb_c::remote_tick()` |
| `iodev/pci2isa.cc` | +1167 | the ICH7-style LPC bridge at 0:1f.0 and its legacy SPI flash controller: RCBA, SPIS/SPIC/SPIA/SPID, the read-only cycle engine, the write-opcode refusal, and the optional `BX_ICH7_SPI_FLASH` backing file |
| `iodev/pci2isa.h` | +173 | the `bx_ich7_spi_c` class |
| `memory/memory-bochs.h` | +8 | `bx_mem_c::get_bios_rom_image()` |
| `memory/misc_mem.cc` | +16 | records the `romimage` size and returns the pointer into the ROM backing store |
| `bios/acpi-dsdt.dsl` | +6 | patch 0015: the source comment that says `_CRS` is rewritten at runtime for less than 3 GB RAM |
| `iodev/acpi_tables.cc` | +95/-2 | patch 0015: the aperture computation, the `_CRS` descriptor rewrite and the DSDT checksum repair |
| `iodev/acpi_tables.h` | +1/-1 | patch 0015: `build_dsdt()` takes the RAM size |

Two more files, `cpu/cpu.cc` and `cpu/exception.cc`, show a modified mtime in
the working tree but are **byte-identical to the baseline** once CRLF is
normalised - they were opened and saved by the editor, not edited. Five of the
patched files carried a CRLF+BOM save artefact from Visual Studio; the patch
series is normalised to LF and without BOM.  The per-file counts in the first
table are from the original working-tree diff; the patch series' own git stat
 for all nineteen patches is the 8024/21 above.

Patch 0006, the Merom model, adds or edits:

| file | +/- | what it carries |
|---|---|---|
| `cpu/cpudb/intel/core2_duo_merom_t7700.cc` | +382 | the CPUID tables and the feature set of a 65 nm Core 2 Duo T7700 (family 6, model `0x0F`): no SSE4.1, SSE4.2, POPCNT or XSAVE |
| `cpu/cpudb/intel/core2_duo_merom_t7700.h` | +57 | the model class and its factory |
| `cpu/cpudb/intel/core2_duo_merom_t7700.txt` | +62 | provenance: the real T7700 CPUID/feature data and what differs from the Penryn dump |
| `cpudb.h` | +1 | `bx_define_cpudb(core2_duo_merom_t7700)` |
| `cpu/cpudb/Makefile.in` | +11 | the POSIX object and its dependency list |
| `build/win32/vs2019-workspace/vs2019/cpudb.vcxproj` | +2 | the MSVC compile/include entries |
| `build/win32/vs2019-workspace/vs2019-plugins/cpudb.vcxproj` | +2 | the same for the plugins workspace |

`hw\bochs\vs2019\cpudb.vcxproj` (the project copy the MSVC build recipe uses)
carries the same two entries and is updated in the repository, not by the
patch.

Patch 0007, the USB swap, adds **7 files and 419 insertions** to the series: two
new USB-layer headers (`usb_common.h` is new, `usb_msd.h` is extended) and five
existing USB files, plus hunks in `bx_debug/dbg_main.cc`, `bx_debug/debug.h` and
`iodev/keyboard.cc`.  Those last three are already in the first table, which is
why ten edited files add seven names.  The full-series numbers above are the
ones the committed `series` produces from the pinned baseline.

Patch 0009, the ICH7 SPI flash controller, adds **4 files and 636 insertions**,
all in existing files: the PCI-to-ISA module (where the PIIX3 lives) gains the
ICH7 LPC bridge and its SPI engine, and the memory module gains a getter for
the loaded `romimage`.  It is independent of patches 0001-0008 - none of them
touches `iodev/pci2isa.cc`, `iodev/pci2isa.h`, `memory/memory-bochs.h` or
`memory/misc_mem.cc`.  Patch 0010 adds **728 insertions in the same two
`iodev/pci2isa` files** for the AMD SB and nVidia MCP controllers; it depends
on 0009 for the shared flash-loader helper and the `get_bios_rom_image()`
getter, so it is numbered after it.  Patch 0011 adds **314 insertions and 4
deletions in two new files** (`cpu/svm.cc`, `cpu/svm.h`) - the HSAVE page and
the VMRUN-intercept rule - and is harmless when `BX_SUPPORT_SVM` is 0, which
is the pinned `config.h`.  All three are harness capabilities, not upstream
fixes.

---

## 3. The patch series (`hw/bochs/patches/`)

Apply in the order given by `patches/series`. Paths are `a/bochs/...`, so the
patches apply at the level of the `Bochs/` directory that contains `bochs/`.

| # | patch | files | adds |
|---|---|---|---|
| 1 | `0001-remote-debugger-channel.patch` | `bx_debug/debug.h`, `bx_debug/dbg_main.cc`, `gui/siminterface.cc` | the remote debugger console: Win32 named pipe, POSIX Unix-domain socket |
| 2 | `0002-acpi-s3-wake-vector.patch` | `gui/siminterface.h`, `iodev/acpi.cc`, `cpu/init.cc` | ACPI S3 firmware waking vector |
| 3 | `0003-remote-control-vga-keyboard.patch` | `iodev/keyboard.cc`, `iodev/keyboard.h`, `iodev/devices.cc` | VGA/console inspection, key injection (text, cursor, `+`/`-`, USB-vs-8042 route), memory dump, loadfile, log ring |
| 4 | `0004-fw_cfg-ovmf-s3-system-states.patch` | `iodev/fw_cfg.cc` | declares S3 support to OVMF |
| 5 | `0005-vmx-vmcs-instrumentation.patch` | `cpu/vmx.cc` | VMCS-access read instrumentation |
| 6 | `0006-core2-duo-merom-t7700-model.patch` | `cpu/cpudb/intel/core2_duo_merom_t7700.{cc,h,txt}` (new), `cpudb.h`, `cpu/cpudb/Makefile.in`, both `vs2019*` CPUDB projects | a 65 nm Core 2 model with no SSE4.1/SSE4.2/POPCNT/XSAVE, for the Merom arm |
| 7 | `0007-usb-backing-image-swap.patch` | `iodev/usb/usb_common.{cc,h}`, `iodev/usb/usb_msd.{cc,h}`, `iodev/usb/usb_{ohci,uhci,ehci}.cc`, `bx_debug/dbg_main.cc`, `bx_debug/debug.h`, `iodev/keyboard.cc` | the `usbswap` debugger command and the `BX_DBG_BREAK` file trigger it is driven with |
| 8 | `0008-vga-lfb-capture-through-the-adapter.patch` | `iodev/keyboard.cc`, `iodev/iodev.h`, `iodev/display/vga.{h,cc}` | `BX_VGA_RGB` reads the frame through the adapter's own `mem_read()` and its live LFB window, and a flat frame fails by name |
| 9 | `0009-ich7-spi-flash-controller.patch` | `iodev/pci2isa.{cc,h}`, `memory/memory-bochs.h`, `memory/misc_mem.cc` | an ICH7-style LPC bridge at 0:1f.0 (RCBA at config 0xf0) and a **read-only** legacy SPI flash controller at RCBA + 0x3020, backed by the loaded `romimage` |
| 10 | `0010-amd-sb-nvidia-mcp-spi.patch` | `iodev/pci2isa.{cc,h}` | an AMD SB600/SB700-style LPC bridge at 0:14.3 + its 0:14.0 SMBus straps, and an nVidia MCP61-style ISA bridge at 0:0a.0 + SMBus/GPIO bit-bang at 0:0a.1, both **read-only** and both backed by their own flash file |
| 11 | `0011-svm-harness-fidelity.patch` | `cpu/svm.{cc,h}` | the architectural `VM_HSAVE_PA` host-state page (written on entry, verified on exit) and the removal of the non-architectural VMRUN-intercept requirement |
| 12 | `0012-feature-control-post-model.patch` | `cpu/init.cc`, `cpu/msr.cc` | `BX_FEATURE_CONTROL=locked` makes `IA32_FEATURE_CONTROL=0x1` at reset and coerces any firmware write back to it; `=unlocked` leaves `0x0` so the driver's self-enable executes; the default is unchanged |
| 13 | `0013-cmos-nvram-persistence.patch` | `iodev/cmos.cc` | `BX_CMOS_SEED=<path>` overlays a 256-byte CMOS image and registers the extended bank (0x72/0x73); `BX_CMOS_SAVE=<path>` rewrites the array after every guest write.  Inert unless set; replaces the `cmosimage` option, which this boot image cannot use |
| 14 | `0014-usbswap-idle-queue.patch` | `iodev/usb/usb_msd.{cc,h}` | `usbswap` queues the request and leaves the medium unchanged when a bulk transfer is in flight, instead of failing; the caller resumes the guest, waits for the transfer to finish and retries, bounded.  The deferred packet's DMA buffer lives in the SCSI device a swap would destroy |
| 15 | `0015-acpi-pci32-window-follows-the-aperture.patch` | `bios/acpi-dsdt.dsl`, `iodev/acpi_tables.{cc,h}` | the emulated DSDT's PCI0 `_CRS` 32-bit memory window now follows the aperture the firmware actually used (`acpi_tables.cc` recomputes it from the RAM size) instead of hard-coding the 3 GB case, so the VGA BAR OVMF published stays inside the window when RAM ends elsewhere |
| 16 | `0016-svm-iopm-all-cpl.patch` | `cpu/io.cc` | `SVM_IO_INTERCEPT()` at the top of all 18 IN/OUT/INS/OUTS handlers, before `allow_io()`: with `BX_SVM_IOPM_ALL_CPL=1` the SVM IOPM is consulted at every CPL, as silicon does, instead of only where the legacy TSS/IOPL path is skipped; the default keeps the pre-patch behaviour |
| 17 | `0017-simple-nvme-controller.patch` | `iodev/nvme.{cc,h}` (new), `iodev/devices.cc`, `iodev/Makefile.in`, `plugin.h`, `build/win32/vs2019-workspace/vs2019/iodev.vcxproj` | a small NVMe 1.3 controller at 0:04.0 (one 64-bit 16 KiB BAR0, admin + two I/O queue pairs, one 512-byte namespace backed by a raw image, polling only) so the DUET `NvmExpressDxe` can be executed; presence is `BX_NVME=1`, backing file `BX_NVME_IMG` |
| 18 | `0018-virtio-gpu-2d-device.patch` | `iodev/virtio_gpu.{cc,h}` (new), `iodev/devices.cc`, `iodev/Makefile.in`, `plugin.h`, `build/win32/vs2019-workspace/vs2019/iodev.vcxproj` | a minimal virtio-gpu 2D device at 0:05.0 (`VIRTIO_F_VERSION_1`, one ctrl queue + one cursor queue, split-ring, INTx+ISR, 16 KiB 64-bit BAR0, GET_DISPLAY_INFO/GET_EDID/RESOURCE_CREATE_2D/FLUSH/TRANSFER_TO_HOST_2D/ATTACH_BACKING/DETACH/SET_SCANOUT/UNREF, D3/S3 = status-0 full teardown then re-init); presence is `BX_VIRTIO_GPU=1` |

Patch 3 uses `bx_s3_wake_vector`, which patch 2 defines, so the order
matters; patches 1, 4 and 5 are independent of the others.  Patch 0006
(the Merom model) and patch 0007 (the USB backing-image swap) are
independent of each other too - they touch disjoint files - so their
relative order is a naming decision, not a dependency.  The model is
0006 because a CPU definition is the smaller, more reusable half.
Patch 0008 depends on 0003: it replaces the body of the `BX_VGA_RGB`
capture that 0003 installs.  Patch 0009 is independent
of all of them; patches 0015 and 0016 are independent too - 0015 touches only the
ACPI table generator and 0016 only `cpu/io.cc`.  0015 is last-but-one because it
was the release blocker the Linux 2-CPU arm exposed, and 0016 is last because it
is the newest harness capability; neither needs anything from 0001-0014.

### 0001 - remote debugger console over a named pipe or Unix socket

Stock Bochs' internal debugger reads commands from `stdin` and writes to
`stdout`. That is unusable for automated rigs: the process is started by a
runner, there is no console to type into, and stdout is redirected to a file.
This patch replaces exactly the two console call sites with a byte-stream
channel:

| platform | transport | default endpoint |
|---|---|---|
| Win32 | named pipe (`CreateNamedPipe`/`ConnectNamedPipe`) | `\\.\pipe\bochsdbg` |
| POSIX | `AF_UNIX`/`SOCK_STREAM` | `/tmp/bochsdbg` |

The transport primitives (`channel_open`, `channel_accept`, `channel_read`,
`channel_write`, `channel_close_client`) are the only platform-specific code,
and they live in one block in `dbg_main.cc`. The accept loop, the
`<bochs:0> ` "you may send" prompt and the `<bochs:N>` framing are shared, so
the **client protocol is byte-identical** and one client works against either
platform:

* `bx_dbg_remote_gets()` - creates/accepts the channel **inside the read
  call**, so a controller that connects, sends one command and disconnects is
  detected as a short read and the next prompt accepts the next controller.
  One booted Bochs session can therefore be probed any number of times from
  throw-away processes. Each fresh connection receives `<bochs:0> ` first.
* `bx_dbg_remote_puts()` - writes through the channel, and re-emits the
  `<bochs:0> ` prompt after each accept so the client knows it may send.
* `gui/siminterface.cc::debug_puts()` falls back to `fputs(stdout)` when remote
  mode is off, so non-remote use is unchanged.
* `dbg_printf()` gained an `fflush(stdout)`: with the channel in use stdout is
  a file, and the reply would otherwise sit in the buffer.
* When Bochs is built with GNU readline, the remote branch is tested before
  the readline branch and emits the prompt itself; otherwise readline would
  own the console and the channel would never be read.

Enabled by `BX_DBG_REMOTE=1`. `BX_DBG_PIPE` overrides the endpoint on both
platforms, with the platform's natural meaning: on Win32 it is a bare pipe
name (the `\\.\pipe\` prefix is added), on POSIX it is the socket path
verbatim. On POSIX a stale socket file from a killed Bochs is unlinked before
`bind()`, so a single instance per path is assumed.

Requires `BX_DEBUGGER`. With the debugger compiled out the whole block is
excluded, and with `BX_DBG_REMOTE` unset the entry points return 0 and the
debugger keeps using stdin/stdout.

**Harness scripts that depend on it** (`BX_DBG_REMOTE` plus the matching
client): `tools/bochstest/launch_dbg.ps1`, `dbgclient.ps1`, `dbg_park.ps1`,
`apdbg.ps1`, `run_n_dbg.ps1`, `s3break.ps1`, `s3break2.ps1`, `s3dbg2.ps1`,
`kd_ack_run.ps1`, `cpugate_refusal_run.ps1`, `run_m1.ps1`.  The CI smoke
client is `.github/scripts/dbg-channel-smoke.py`; it takes the endpoint as its
only platform-specific argument.
Debugger commands these scripts issue over the channel: `r`, `c`, `sreg`,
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

`BX_KEYINJECT` is a byte stream, one key per byte:

| bytes | keys |
|---|---|
| `a`-`z`, `A`-`Z`, `0`-`9`, space, `\n`/`\r`, `\t`, `0x08`, `0x1B` | the original text keys (an upper-case letter implies shift) |
| `+`, `-` | keypad plus, main minus |
| `0x11` .. `0x18` | Up, Down, Left, Right, Home, End, PageUp, PageDown |
| `0x01` | route every following key through the device dispatcher: a registered removable keyboard (the USB HID model) consumes it, and only a key nothing handled reaches the 8042 |
| `0x02` | route every following key straight to the 8042 (the default) |

The two control bytes are not keys. They exist for two measured reasons: the
install screen's disk table moves only on a cursor key (Up/Down/PageUp/PageDown
in `hw/release/bootmenu/Sse42HvBootMenu.c`), so a keyboard-driven write path
needs one; and a USB keyboard is a different guest driver path (`UsbKbDxe` ->
`ConSplitter`) that a plain 8042 injection can never exercise. When
`BX_KEYINJECT` is set and a removable keyboard is attached,
`bx_devices_c::gen_scancode()` writes one `keyinject-route: key=... usb_handled=N`
line per key to stderr, so a probe can assert which path took each key instead of
assuming. `hw/release/probe_menu_features.py` uses all of this: its
`install-write`/`uninstall`/`verify-only`/`install-badword` scenarios drive the
operator write path with cursor keys and re-parse the disk offline, and its
`usb-kbd` scenario drives the same menu through the emulated USB keyboard.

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

### 0006 - a 65 nm Core 2 model the emulator can be exercised on

**Why it exists.**  The board-target model, `core2_penryn_t9600`, has SSE4.1
in hardware.  Every Penryn arm therefore executes SSE4.1 instructions
natively: `#UD` never fires for them, the VM-exit handler is never entered for
them, and the SSE4.1 emulator is not part of the run at all.  The project's
`docs/ISA_BASELINE.md` admits 65 nm Core 2 precisely because those parts do
**not** have SSE4.1, and the driver is supposed to emulate it there.  Before
this patch no Bochs model could express that CPU.

**What upstream has.**  Nothing usable: `cpu/cpudb/intel/` has one Core 2
model (Penryn), and 2.5.1/2.6.11/2.7/2.8 have the same set.  The older
alternatives cannot replace it: `core_duo_t2400_yonah` and `atom_n270` are
32-bit only, `p4_prescott_celeron_336` has no VT-x, and the Nehalem/Sandy
Bridge models all have SSE4.1 and SSE4.2 (Sandy Bridge has XSAVE too).  The
model is therefore part of the harness patch series, not a stock choice.

**What it models.**  A Core 2 Duo T7700 (Merom, 65 nm, CPUID `6.F.B`):
64-bit, VT-x, SSE3, SSSE3, CMPXCHG16B, MONITOR/MWAIT; **no SSE4.1, no SSE4.2,
no POPCNT, no MOVBE, no XSAVE, no RDRAND, no AES/PCLMULQDQ**.  CPUID.0 tops
out at `0x0A` (there is no leaf `0x0D`), CPUID.1:ECX is `0x0000E3BD` (the real
CPU reports `0xE3FD`; the only difference is SMX/TXT, which Bochs does not
model - omitting it can only make the model more conservative), and the L2 is
4 MiB, 16-way.  The provenance and every derived field are in
`cpu/cpudb/intel/core2_duo_merom_t7700.txt`.

**How it is registered.**  Like every other model: the class derives from
`bx_cpuid_t`, `cpudb.h` lists it, `cpu/cpudb/Makefile.in` compiles it into
`libcpudb.a`, and both MSVC CPUDB projects list the two new files.  The
`model=` parser then accepts
`cpu: model=core2_duo_merom_t7700` with no other change.

**What it is not.**  It is a reconstruction from a real T7700 CPUID dump plus
the Core 2 values the Penryn model already carries, not a dump from Bochs and
not silicon.  Its APIC/cache/performance leaves are sufficient to boot and to
size caches; they are not a cycle-accurate T7700.  See section 3.7 for what the
arm proves and what it does not.


### 0007 - `usbswap`: swap a USB disk's backing image at runtime

The harness could change what a USB disk *is* only at power-on: the bochsrc
naming `portN=disk, optionsN="path:..."` is read once, and the boot manager's
`R`/`Esc` rescan would re-run `OpenVolumes()` only - the mounted FAT volume
kept the root directory it had read at mount time - so nothing in the rig could
ask the question in `docs/INSTALL_FLOW.md` section 2: *if an already-enumerated
device's backing file is replaced, does the menu's rescan see the new
contents?*  The menu's rescan is a **deep** one (`ConnectAllDrivers()` then
`RemountVolumes()`, `hw/release/bootmenu/Sse42HvBootMenu.c`), so the command
below is what measures whether the mechanism actually works.  This section
documents the harness command; the measured answers are in `docs/CI.md`.

Patch 7 adds a remote-debugger command for exactly that:

```
usbswap <port> <host path>
```

* `<port>` is **1-based**, the same number as in the bochsrc `portN=` option.
  All compiled-in controllers that registered a port table are searched; the
  reply names the one that matched (`usbswap: ohci port 1: ...`). The command
  is served by `bx_dbg_user_input_loop()` before the debugger grammar, so it
  works on both transports (named pipe / Unix socket) with no parser change.
* `<host path>` is the rest of the line, verbatim (leading spaces trimmed):
  a host path is not an expression, may contain spaces and backslashes, and
  quoting it would make an awkward debugger argument worse.
* It opens the new image **before** releasing the old one, so a typo changes
  nothing; on success the old `scsi_device_t`/image are destroyed and a new
  `scsi_device_t` is built, which is what resets the media state (READ
  CAPACITY, block size, request queue). The device keeps its address,
  configuration and endpoints: this changes **a backing file**, not the USB
  topology. It is not persisted and the bochsrc still names the original file.
* Nothing runs unless the command is typed: no environment variable, no
  port, no timer. A build without USB still links it and answers "USB support
  is not compiled into this Bochs".
* Why a debugger command and not the I/O-port style of `BX_LOADFILE`: the
  experiment is host-driven and the guest must be **stopped** while the file
  is replaced, but the guest has no reason to write such a command (the boot
  menu is not a shell), and a string in guest memory would need a guest agent
  to place it. The debugger channel already exists for exactly this kind of
  host-side control.

The command alone is not enough: the guest only reads debugger commands while
the debugger owns the CPU, so a host needs a portable way to stop it. Patch 7
also adds **`BX_DBG_BREAK=<path>`**: one byte appended to that file requests
one break, the same file-tailing model as `BX_KEYINJECT`, with no SIGINT and
no console. It is inert when the variable is unset.

**What the shallow rescan measured** (Windows host, hosted `rig` `bootmenu-gpt`
green with both swap arms on the shallow rescan): the shallow rescan **did** re-read
the block device - the menu's volume line changed to the new image's FAT
label - but the firmware's mounted FAT volume still served the **old** file
list. In the reverse direction the menu kept listing `\shellx64.efi` after it
had been swapped for an image that did not contain it, now labelled with the
new volume. That is the measurement that motivated the deep rescan.

**What the deep rescan measures** (Windows host, the
release-candidate menu built from this tree; `R` presses `ConnectAllDrivers()`
then `RemountVolumes()` before it re-enumerates):

* forward (`SSE42HV` empty -> `INSTALL` with one `\shellx64.efi`): the volume
  line becomes `INSTALL hd0p1` **and** entry 1 becomes `\shellx64.efi`; the
  menu logs `rescan connect-all handles=118 bound=8 already=0 nodriver=110
  failed=0`, `rescan remount 0 label=INSTALL hd0p1 disconnect=Success
  connect=Success`, `rescan done volumes=1 remounted=1 refused=0 failed=0`.
  Enter then boots that entry **through the volume the rescan just tore down
  and re-mounted**: `SSE42HV-PROBE-PAYLOAD: started` on COM1.  The probe's
  `--expect label-only` run **fails** with `measured 'deep-rescan'`.
* reverse (`INSTALL` -> `SSE42HV`): the entry list goes from one
  `\shellx64.efi` entry to **none** - the stale entry the shallow rescan used
  to keep is gone - with the same clean connect-all + remount evidence.

Both directions report the probe verdict `deep-rescan`; `docs/CI.md` carries
the run ids and the exact captures.

> **Honest scope.**  A remount fixes **same-device-new-contents** - the
> emulated swap, where the device never disappeared.  Picking up a **new
> device** additionally needs the firmware's USB stack to bind it after a
> connect; `ConnectAllDrivers()` asks every driver, but whether the board's
> firmware re-enumerates a freshly plugged port is **unmeasured**, and
> `usbswap` cannot express it (it changes a backing file, not the USB
> topology).  "Attach both media at power-on" therefore remains the reliable
> path.  This is a test-harness capability, not a claim that the product is
> hot-plug capable.

### 0008 - the framebuffer capture reads the adapter, not a stale address

`BX_VGA_RGB` used `DEV_MEM_READ_PHYSICAL()`, a **generic physical read**.  That
call does consult the memory-handler table - it is not a raw RAM copy - but the
table is keyed by *address*, and a guest may move the address: Linux re-assigns
the VGA's PCI BAR while it enumerates the bus (measured: tick
85,422,258,804 in the `rig` `bochs.log`, `Memory access handlers
unregistered: 0x80000000 - 0x80ffffff` immediately followed by
`Register memory access handlers: 0xc0000000 - 0xc0ffffff` /
`BAR #0: mem base address = 0xc0000000`).  The loader's
`boot_params.screen_info`, and therefore `BX_VGA_GEOM`, still names the old base
`0x80000000`, which nothing decodes any more: a generic physical read answers
`0xFF` for the whole frame - the "bogus memory" value `BX_MEM_C::readPhysicalPage()`
returns for an address no handler covers.  The adapter had moved its window; no
pixels were lost by the hook.

The capture asks the adapter itself:

* `bx_vga_c::get_lfb_base()` / `get_lfb_size()` (new, declared on the stub in
  `iodev/iodev.h` and implemented in `iodev/display/vga.{h,cc}`) report the
  window the adapter currently serves - `vbe.base_address`, which
  `pci_bar_change_notify()` keeps in step with the BAR - and report `0` when the
  adapter is not in a VBE graphics mode, so "no window" is distinguishable from
  "window at zero".
* the frame is read through `bx_devices.pluginVgaDevice->mem_read()`, the entry
  the emulated CPU uses for that physical range, instead of a generic physical
  read.
* when the geometry's base answers a flat frame and the adapter has a window
  somewhere else, that window is read instead and the substitution is logged:
  `BX_VGA_RGB: 0x80000000 is not served by the VGA adapter (the geometry's LFB
  base); read the adapter's live window 0xc0000000-0xc0ffffff instead`.
* a flat frame is a **named failure**: `BX_VGA_RGB: capture FAILED
  (FLAT-FRAME) - all <N> bytes read 0x<XX> at 0x<addr>; the VGA adapter reports
  its LFB window as ...`, and no frame file is written (one left by an earlier
  capture is removed), so a regression cannot publish a plausible-looking
  picture of nothing.

The command surface is unchanged: the same `BX_VGA_RGB` / `BX_VGA_GEOM`
variables and the same raw frame layout.  A geometry base that points at guest
RAM - the boot menu's test-only camera at `0x20000000`,
`docs/screenshots/README.md` section 3 - still works: the substitution only
happens when the requested address is flat *and* the adapter has a different
window.

**Measured.**  The 1024x768 boot menu captured through this path in a local
Windows build of baseline + patches 0001-0008 is **byte-identical** (SHA256
`2D4F01909050A0333720117726C8BB3DB40281CDA3E2B26B4854E5DDDF0D1D04`) to the same
page captured through the test-only RAM copy, i.e. `mem_read()` returns exactly
the pixels the guest drew: 37,905 distinct RGB colours, page-background mean
luminance 0.3 against 66.3 in the title band (max 255).  The early capture in
the same run (before the guest sets a VBE mode) is reported as
`capture FAILED (FLAT-FRAME)` and writes no file.

**The Linux arm after 0008.**  Patch 0008 makes the Linux arm's capture a real
frame again (the TianoCore splash, 106 distinct byte values), but the kernel's
console still did not appear in it: the guest had moved the VGA BAR away from
`screen_info.lfb_base`, so the adapter's window never received the fbcon
writes.  That is a different defect from the one this patch fixes - the guest
moved the BAR because the emulated ACPI window was wrong - and it is patch
0015.

### 0009 - the ICH7 SPI flash controller: rung 1 becomes testable in emulation

**Why it exists.**  The firmware's BIOS-ROM read path has two rungs
(`docs/ROM_SELF_ANALYSIS.md` section 2.1): the `4 GiB - size` memory alias
(rung 0) and the legacy ICH7 SPI controller at `RCBA + 0x3020` (rung 1).
Rung 1 was the **only** part of this project that could not be executed in
emulation: the 440FX/PIIX3 machine has no device at `0:1f.0`, no RCBA register
and no SPI controller, so a write to `RCBA + 0x3020` with `RCBA = 0` landed in
low DRAM and the poll timed out (section 6 of that document says so in words).
Patch 0009 removes that excuse.  It is a **harness feature, not upstream
Bochs**: a small ICH7-style LPC bridge at `0:1f.0` with the legacy SPI register
file behind it, answering the protocol the reader speaks and backed by the ROM
image Bochs already loaded.  A read can therefore be compared byte-for-byte
with that image (the CI arm below does exactly that).

**Where it lives.**

| item | value |
|---|---|
| PCI function | bus 0, device `0x1f`, function 0 (the PIIX3 stays at `0:01.0`; ICH7 puts LPC at `0:1f.0`) |
| ids | vendor `8086`, device `27b8` (82801GB/GR ICH7 LPC), class `060100`, header type `80` |
| `RCBA` | PCI config offset `0xF0`, 32-bit; bits 31:14 are the base, bits 13:0 read 0; reset `0xFED1C000` |
| RCBA window | 16 KiB; only `+0x3020..+0x308F` is implemented, everything else in the window reads 0 and ignores writes (documented stub) |
| `SPIBAR` | `(RCBA & 0xFFFFC000) + 0x3020` |
| presence | compiled unconditionally; instantiated only when `BX_ICH7_SPI=1` **and** `pci: chipset=i440fx`; a 440BX machine never gets one |

**Register map** (offsets relative to SPIBAR = RCBA + 0x3020):

| off | width | name | reset | implemented behaviour |
|---|---|---|---|---|
| `0x00` | 16 | `SPIS` | 0 | status; see the bit table below; write-1-to-clear on CDS/FCERR/AEL |
| `0x02` | 16 | `SPIC` | 0 | control: `SCGO` bit 1 starts a cycle (self-clearing), opcode index bits 6:4, `DBC` bits 13:8 = byte count - 1, `DS` bit 14, `SME` bit 15, `ACS` bit 2, `SPOP` bit 3; `ACS`/`SPOP`/`DS`/`SME` are stored and have no effect on a read |
| `0x04` | 32 | `SPIA` | 0 | flash address, bits 23:0 (upper bits read 0) |
| `0x08` | 64 B | `SPID0..15` | 0 | data FIFO; a READ replaces bytes 0..n-1 with flash data and zeroes the rest |
| `0x50` | 32 | `BBAR` | 0 | stored `/` readable; **no decode effect here** (the SPI model has no BIOS-region alias of its own) |
| `0x54` | 16 | `PREOP` | 0 | stored; not used by READ (no prefix opcode is ever emitted) |
| `0x56` | 16 | `OPTYPE` | `0xB32D` | stored; READ does not enforce it (an opcode byte other than `0x03` is refused anyway) |
| `0x58` | 64 | `OPMENU` | `01 02 03 05 20 9F D8 0B` | stored; index 2 is `0x03` (READ with address), which is what the reader sequence uses |
| `0x60` | 32 | `PBR0` | 0 | stored; read path does not use it, write protection is not modelled |
| `0x64` | 32 | `PBR1` | 0 | stored, as `PBR0` |
| `0x68` | 32 | `PBR2` | 0 | stored, as `PBR0` |
| `0x48..0x4f`, `0x6c..0x6f` | - | - | - | documented stubs: read 0, writes ignored |

**Status bits (`SPIS`).**  The Intel ICH7 register places CDS at bit 2 and
FCERR at bit 3.  The harness brief that requested this model names CDS at bit 1
and FCERR at bit 5, and this project's own reader sequence
(`docs/ROM_SELF_ANALYSIS.md` section 2.3) uses the ICH7 positions.  The model
reports **one** internal state at **both** positions, and a write-1-to-clear of
either position clears it, so a reader written to either convention completes:

| bit | mask | name in this model | notes |
|---|---|---|---|
| 0 | `0x0001` | `SCIP` | reads 0: a cycle completes synchronously inside the `SPIC` write |
| 1 | `0x0002` | `CDS` (brief position) | alias of bit 2; ICH7 calls this bit SPI Access Grant |
| 2 | `0x0004` | `CDS` (ICH7 position) | cycle completed (success *and* error) |
| 3 | `0x0008` | `FCERR` (ICH7 position) | cycle refused: write opcode, out-of-range address, or no ROM image |
| 4 | `0x0010` | `AEL` | never set: this model has no access-error source |
| 5 | `0x0020` | `FCERR` (brief position) | alias of bit 3; reserved in ICH7 |

**Opcode support matrix.**  The opcode is `OPMENU[(SPIC >> 4) & 7]`, exactly as
the ICH7 software-sequencing path selects it; `OPTYPE` is stored but not
enforced, because the opcode byte alone is enough to decide read versus refuse.

| opcode | name | behaviour |
|---|---|---|
| `0x03` | READ (with address) | **executed**: `SPIA` address, `DBC + 1` bytes (1..64), into `SPID0..`; `CDS` set; `SCIP` cleared |
| `0x0B` | FAST READ | refused (the reader does not use it; accepting it would imply a dummy-byte protocol this model does not have) |
| `0x01` | WRSR | refused with `FCERR` |
| `0x02` | PAGE PROGRAM | refused with `FCERR` |
| `0x04` | WRDI | refused with `FCERR` |
| `0x05` | RDSR | refused with `FCERR` |
| `0x06` | WREN | refused with `FCERR` |
| `0x20` | SECTOR ERASE | refused with `FCERR` |
| `0x52` | BLOCK ERASE | refused with `FCERR` |
| `0x9F` | RDID | refused with `FCERR` |
| `0xD8` | BLOCK ERASE | refused with `FCERR` |
| `0xC7` | CHIP ERASE | refused with `FCERR` |
| anything else | - | refused with `FCERR` |

**Read-only by design - do not "complete" it.**  The model exists to test a
reader, so it implements exactly one opcode.  Program, erase and status-write
cycles terminate with `FCERR` before anything is read or written; the backing
store is never modified, which the arm below proves by hashing it after the
refusals.  The implementation block says this in the code, next to the
dispatcher, because wiring those opcodes to the ROM buffer would (a) let the
guest destroy the image under test and (b) stop the rig from proving that the
reader only reads.  A writable flash, if it is ever needed, is a different
device with its own explicit switch - not a change to this one.

**Cycle semantics.**  Writing `SPIC` with `SCGO` starts a cycle; because Bochs
completes the MMIO write in one step, the cycle is finished before the write
returns and `SCIP` is never observed set.  A reader's "wait for `SCIP == 0`"
step therefore succeeds immediately, and its "wait for `CDS | FCERR`" step sees
the completed cycle on the next `SPIS` read.  `SPIC` must be written as one
16-bit store (or high byte first, then low), as the ICH7 datasheet recommends:
the low byte carries `SCGO`, so writing it before `DBC` asks for a one-byte
cycle.  This is the one ordering requirement the C reader must satisfy.

**Backing store.**  `memory/misc_mem.cc` is extended with
`bx_mem_c::get_bios_rom_image(Bit32u *size)`: it records the system BIOS image
loaded by the `romimage` option and returns a pointer into the ROM backing
store plus its size.  That is the same buffer the CPU reads at the top of
memory (`romimage: file=...` places it at `4 GiB - size`), not a second copy of
the file.  SPI address 0 is image byte 0, and the emulated flash part is
exactly the image size.  `BX_ICH7_SPI_FLASH=<path>` optionally replaces that
backing store with a read-only file loaded into memory (used by the reader arm
below, and the only way to give the CPU and the flash different images; it is
never written).  With no image at all the getter returns `NULL`, the device
logs `ICH7 SPI: no flash image` once and **refuses every cycle with `FCERR`**;
it never invents contents and never dereferences a null pointer.  `RCBA` itself
is relocatable (the config write unregisters the old window and registers the
new one); a base below 1 MiB is refused rather than allowed to shadow guest
RAM.

**Compiled unconditionally; instantiated only when asked.**  No
`BX_SUPPORT_*` switch is added.  A configure switch would create a way for a
rig to silently lose the device and turn a real SPI failure into "device not
present" - the exact false-negative this arm is meant to remove - and it would
have to be mirrored in `config.h`, the `configure` line and the section 5.2
feature table.  The device is a few hundred lines with no external dependency
and is always compiled in.  Presence is a **runtime opt-in**:
`BX_ICH7_SPI=1` (the same style as `BX_LOADFILE`), and only on
`chipset=i440fx`; the timing reason is the warning below.  The section 5.2
feature table is therefore unchanged, a 440BX machine never gets the device,
and every existing arm runs the machine it ran before.

**The CI arms: each dump must equal its image, byte for byte.**  The
`boot-spi` job runs two arms.  This is the first, the **controller arm**; the
second, the **reader arm**, is described after it.
`rig.yml`'s `boot-spi` job boots the **shipped SeaBIOS image**
(`bios.bin-1.16.0`, the same ROM the GPT/ESP arms load) with the SPI device
present (`BX_ICH7_SPI=1`), from a CI-only floppy whose boot sector runs
`hw/bochs/spi_probe.asm`.  The payload performs the same register dance as the
firmware's rung 1:

1. read `RCBA` from PCI `0:1f.0` config `0xF0`;
2. program `OPMENU`/`OPTYPE` (index 2 = `0x03`), clear `SPIS`;
3. for each 64-byte chunk: `SPIA = offset`, `SPIC = SCGO | (2 << 4) | ((64-1) << 8)`,
   poll `SPIS` for `CDS | FCERR`, copy `SPID0..`;
4. relocate `RCBA` to `0xFEBF0000`, prove the new window decodes, restore it;
5. run a PAGE PROGRAM (`0x02`) cycle and an out-of-range read, both of which
   must end in `FCERR`;
6. leave the dump at `0x50000` and print `SPI-PROBE: dump done`.

The host side is `hw/bochs/spi_probe.py`.  It captures the dump with
`BX_MEMDUMP` (patch 0003) and **asserts the dump's SHA-256 equals the romimage
file's SHA-256**.  That byte equality is the proof: the emulated controller
returned the real image, not a stub.  The arm also asserts the controller's own
log lines (the backing-store line naming the image size, the default RCBA line,
and the `REJECTED - this model is read-only` line from the program-opcode
test), so a green run names the mechanism as well as the result.

Locally measured (MSVC build of baseline + the twelve patches the series ended at):

```
romimage  bios.bin-1.16.0  262144 bytes
          sha256 1f85b9b2d2dcaecffe7a6390387e4c3e948f022054fa9cfd767ba9ea2ede7167
SPI dump                   262144 bytes
          sha256 1f85b9b2d2dcaecffe7a6390387e4c3e948f022054fa9cfd767ba9ea2ede7167
rcba=0xfed1c000 spibar=0xfed1f020   reloc ok   write opcode rejected   range rejected
```

**What it proves.**  The emulated ICH7 SPI controller returns the exact bytes
of the ROM image Bochs loaded; the register protocol (RCBA, SPIS/SPIC/SPIA/
SPID, opcode index, DBC, status bits, relocation) is executable in emulation;
and the read-only guarantee holds under a deliberately attempted program cycle.
The reader arm below additionally proves that the firmware's **own**
`VtxReadRom()` completes rung 1 against this controller.  **What it does not
prove.**  That real ICH7 silicon behaves identically (the register layout is
the documented one, but this is a model), or anything about flash writes -
there are none.

**The round-trip: the unmodified reader on rung 1.**  The raw arm proves the
controller; the mock in `verify.yml` proves the ladder's logic; neither proves
the two together.  The reader arm closes that: `hw/bios/vtx_rom_read.c` is
compiled **unchanged** (`-DVTX_ROM_READ_ENABLE`, i386 freestanding) into a
32-bit payload and runs inside the emulated guest.  The platform it is injected
with is tiny: [vtx_probe_adapter.c](vtx_probe_adapter.c) (PCI config via
`0xCF8/0xCFC`, volatile MMIO, the 16550 at `0x3F8`), started from
[vtx_probe_boot.asm](vtx_probe_boot.asm) and
[vtx_probe_start32.asm](vtx_probe_start32.asm).

The one thing that had to be understood first is **rung 0 preemption**.
`VtxReadRung0` probes `Base + Size - 0x20` for each candidate size, and because
`Base = 4 GiB - Size` that expression wraps to the **same top-of-memory
address (4 GiB - 0x20) for every candidate**.  With one image playing both the
CPU's ROM and the flash, the marker at the image's top is visible to rung 0,
rung 0 always validates, and rung 1 is never reached.  So the reader arm boots
the shipped SeaBIOS as the CPU ROM (its top is a reset vector, not an
AMI/Award marker - rung 0 refuses) and gives the controller a separate synthetic
**1 MiB AMI-marked flash** through `BX_ICH7_SPI_FLASH`: the committed synthetic
AMI95 fixture at offset 0, `AMIBIOSC` at `size-0x16`, `0800` after it, 0xFF
elsewhere.  `VtxReadRom`'s own 1/2/4/8 MiB list finds the marker at 1 MiB on
rung 1; **no size parameter is passed**, and no line of the reader is changed.

Measured locally (MSVC build, `--mode reader`):

```
CPU rom   bios.bin-1.16.0  262144 bytes
flash     synthetic AMI    1048576 bytes  sha256 c7b077af280e9c5f42fb89d75f867961171dc04123813975feaeb97185f71a08
reader    status=OK rung=1 size=0x100000 cycles=0x4001 rcba=0xfed1c000 spibar=0xfed1f020 vendor=8086 device=27b8
dump                       1048576 bytes  sha256 c7b077af280e9c5f42fb89d75f867961171dc04123813975feaeb97185f71a08
```

The dump is byte-identical to the flash file, and the reader reports rung 1, so
the ladder really did read through SPIS/SPIC/SPIA/SPID rather than the rung 0
alias.  (`tools/bios/mk_vtx_fixture.py` generates the synthetic part chain, so
the flash hash follows that generator; the arm prints and compares the actual
pair on every run rather than pinning this value.)
`hw/bochs/spi_probe.py --mode reader` builds and asserts all of it; the
`boot-spi` job runs both modes.  **What it does not prove:** real ICH7 silicon,
or the reader on a board; it does prove the unmodified C reader and the
emulated controller agree end to end.

**Timing hazard: why presence is opt-in, not always-on.**  Instantiating the
device on every 440FX machine would put an extra PCI function at `0:1f.0`;
that shifts the timing of the gating GPT/ESP USB-rescan arm enough that its
first `usbswap` can meet an OHCI bulk transfer in flight (`usbswap: ohci port 1:
a bulk transfer is in flight; retry when the guest is idle`) and the job goes
red.  A harness feature must not perturb the arms it is not part of, so
`BX_ICH7_SPI=1` is required to instantiate it; every other arm runs the machine
it ran before.  Future harness devices should default off for the same reason:
a few microseconds of extra PCI enumeration can move a timing-sensitive boot
arm.

> **Emulation coverage (patch 0009).**  Patch 0009 models the ICH7 LPC bridge
> and a read-only SPI controller, so rung 1 is testable in emulation.  The
> register facts are still **[unverified]** against real silicon, real ICH7
> behaviour is still unproven (a model is not a board), and the reader's first
> hardware execution is still on the board.  `docs/ROM_SELF_ANALYSIS.md` §6,
> `docs/VTX_ROM_ANALYSER.md` and `hw/bios/vtx_rom_read.h` predate patch 0009
> and describe the path as un-testable in emulation; this README states the
> current coverage.

**Contract for the firmware-side `VtxReadRom()`.**  Register offsets are
SPIBAR-relative: `SPIS 0x00`, `SPIC 0x02`, `SPIA 0x04`, `SPID 0x08`,
`BBAR 0x50`, `PREOP 0x54`, `OPTYPE 0x56`, `OPMENU 0x58`, `PBR0..2 0x60/0x64/0x68`.
`SCIP = bit 0`, CDS = bit 1 (the brief position) and bit 2 (ICH7), `FCERR` =
bit 3 (ICH7) and bit 5 (the brief position) - a write-1-to-clear of either
position clears the one state - and `AEL = bit 4` (never set).  Write
`SPIS = CDS | FCERR` (either encoding) to clear, `SPIA = offset`,
`SPIC = SCGO(0x0002) | (opcode_index << 4) | ((n-1) << 8)` as one 16-bit store,
then poll `SPIS` for `CDS | FCERR`; FCERR means refuse.  Opcode index 2 is
READ (`0x03`) at reset, and `SPID0..` returns `n` bytes.  `SPIC.DS` is not
required.  Everything else (`PREOP`, `BBAR`, `PBR*`, `OPTYPE`, `SME`) is
stored but does not gate a read.

This contract is checked against the C side (`hw/bios/vtx_rom_read.c`): it
reads `OPMENU` and uses the slot that contains `0x03` (slot 2 in this model's
reset table, slot 1 after flashrom's `O_ST_M25P` is programmed), sets
`SPIC.DS` for the read data cycle, puts the address in `SPIA`, and writes no
pre-op header into the data buffer.  The model accepts that sequence; the
round-trip arm runs the reader **unmodified** against it.  Its own 1/2/4/8 MiB
candidate list and
marker validation are untouched and no size parameter is passed;
`BX_ICH7_SPI_FLASH` supplies the
1 MiB AMI-marked flash while the CPU boots SeaBIOS, so rung 0 refuses and rung
1 reads the whole part.  The only contract the reader must keep is the register
sequence above (including the single 16-bit `SPIC` store) and the marker at the
flash top.

### 0010 - AMD SB and nVidia MCP SPI controllers: rungs 2 and 3 become testable

Patch 0009 removed the excuse "Bochs cannot run the ICH7 rung"; patch 0010
removes the same excuse for the two backends the K8/K10 population actually
uses.  It is a `pci2isa.cc/.h`-only patch (no new files, no build-system
change) and it stays opt-in per device.

**Why these two interfaces are modelled differently.**  They are different in
the open-source implementations, not because the model chose to be different:

| | AMD SB600/SB700 | nVidia MCP61 |
|---|---|---|
| PCI identity | LPC bridge `1002:439d` at `0:14.3`; SMBus `1002:4385` at `0:14.0` | ISA bridge `10de:03e0` at `0:0a.0`; SMBus `10de:03eb` at `0:0a.1` |
| BAR | config dword `0xA0`, mask `0xFFFFFFE0` (bit 1 `SpiRomEnable`) | SMBus config dword `0x74`, mask `0xFFFF0000` |
| register file | `+0x00` opcode, `+0x01` Rx/Tx counts, `+0x02` Execute/FifoPtrClr, `+0x0C` 8-byte FIFO, `+0x0D` FIFO pointer | five GPIO bits at `+0x530`: REQUEST bit 0, CS# bit 1, SCK bit 2, MOSI bit 3, MISO bit 4, GRANT bit 8 |
| transaction | one 8-byte FIFO cycle, opcode `0x03`, three address bytes | bit-bang, mode 0, MSB first, one CS# per block |
| source | `flashrom/sb600spi.c:sb600_spi_send_command()`, coreboot `src/southbridge/amd/sb700/spi.c:spi_ctrlr_xfer()` | `flashrom/mcp6x_spi.c` + `bitbang_spi.c` |

The model puts the MCP **ISA bridge** at `0:0a.0` (the device the harness brief
named) and the **SMBus/GPIO** function at `0:0a.1`.  That is not an arbitrary
choice: flashrom finds the MCP SPI interface by PCI class `0x0c05` on the
SMBus device, and on real boards that is normally `00:01.1`; the reader scans
bus 0 for the class, so it finds `0:0a.1` without a fixed device number.  The
`0:0a.0` ISA bridge carries config `0x8a = 0x40` (bits 6:5 = `0b10`: flash on
SPI), which is the strap `enable_flash_mcp6x_7x()` reads.

**Read-only by design.**  The AMD model executes only opcode `0x03`; a program,
erase, write-enable or status-write opcode is refused, the FIFO pointer is left
inconsistent with the count the guest wrote, and the backing store is never
touched.  The MCP model shifts out only a first byte `0x03`; any other opcode
sets a refuse flag, drives MISO high for every data bit (this interface has no
error status to raise) and never touches the backing store.  The comments in
the implementation say why this must not be "completed": a writable harness
flash would make the model destroyable and would stop the rig proving the
reader only reads.  A future writable-flash test must be a separate device with
its own switch.

**Opt-in.**  `BX_AMD_SPI=1` instantiates the AMD pair, `BX_MCP_SPI=1` the MCP
pair; each is a no-op otherwise.  The backing file is `BX_AMD_SPI_FLASH` /
`BX_MCP_SPI_FLASH`, falling back to `romimage`.  The separation is the same one
that made the ICH7 round-trip meaningful: the CPU can boot SeaBIOS (rung 0
refuses) while the controller reads a synthetic 1 MiB AMI-marked flash.

**Acceptance run (MSVC x64 Release, `spi_probe.py`):**

```
reader      status=OK rung=1 size=0x100000 cycles=0x4001 bar=0xfed1c000
            dump sha256 = flash sha256 = 41fc069c235ce57e0a0db6b6d20a81d828adb5e25baecaf65060015541defddf
reader-amd  status=OK rung=2 size=0x100000 cycles=0x20004 bar=0xfec10000
            dump sha256 = flash sha256 = 41fc069c...
reader-nv   status=OK rung=3 size=0x100000 cycles=0x101 bar=0xfebf0000
            dump sha256 = flash sha256 = 41fc069c...
```

Each arm also issues one program opcode directly before running the reader and
asserts the model refused it: ICH7 `spis=0x002e` (FCERR), AMD FIFO pointer
`0x5` instead of the read pointer `0x4`, MCP data `0x000000ff`.  The reader
itself never sends one; the mock test and these probes are what prove the
reader's opcode discipline and the model's refusal separately.

**What it does not prove.**  That an SB700 or MCP61 behaves like this model.
The register maps are from flashrom and coreboot; the first board run is still
the experiment.  It does prove that the *reader's* sequence is executable and
byte-exact against a controller that follows those sources - which is exactly
the class of wrong-offset bug the mock cannot catch, because the model and the
reader would share the same mistake only if both were written from the same
misreading.

### 0011 - SVM harness fidelity: the HSAVE page and the VMRUN-intercept rule

**Why it exists.**  The AMD-V (SVM) backend that `docs/SVM_DESIGN.md` designs
has two facts the pinned Bochs could not express, and one it expressed
*wrongly*:

| # | upstream Bochs 3.1.devel | the APM / real silicon | what a test could not see |
|---|---|---|---|
| 1 | `SvmEnterLoadCheckControls()` rejects a VMCB whose VMRUN-intercept bit is clear (`"VMRUN: VMRUN intercept bit is not set!"`) | the bit only matters once a **guest** executes `VMRUN`; entering a guest whose VMCB does not intercept it is legal (and is the normal case for a type-2 hypervisor) | a VMM that (correctly) does not set the bit could not run at all, and the divergence hid mistakes in the other direction |
| 2 | `VM_HSAVE_PA` (`MSR 0xC0010117`) is stored and page-alignment-checked by `WRMSR`, but the page is **never written or read**; the host state lives in an `SVM_HOST_STATE` inside the VMCB object | `VMRUN` writes the host state into the 4 KiB page named by `VM_HSAVE_PA` and `#VMEXIT` loads it back | a VMM whose HSAVE page is wrong - or whose `VM_HSAVE_PA` write never landed - is indistinguishable from a correct one; the host-state round trip is unobservable |

**What it changes.**

1. **The VMRUN-intercept requirement is removed** (`cpu/svm.cc`,
   `SvmEnterLoadCheckControls`), with a comment naming the APM rule and the
   check that already implements it in the right place (`VMRUN()` intercepts a
   guest's `VMRUN` when `in_svm_guest`).  No driver-side accommodation is
   needed: the repository's VMCBs simply stop setting a bit the architecture
   does not require.
2. **The HSAVE page is modelled** (`cpu/svm.cc`, `cpu/svm.h`):
   * `SvmEnterSaveHostState()` still fills the internal copy (that is what
     `#VMEXIT` restores) and also serializes the architectural host subset
     into the page: ES/CS/SS/DS, GDTR, IDTR, EFER, CR0, CR3, CR4, DR7, RFLAGS,
     RIP, RSP, RAX.  The layout is the **VMCB save-area layout** (`0x400`-based,
     `SVM_HSAVE_*` aliases in `cpu/svm.h`); that is what QEMU writes
     (`stq_phys(env->vm_hsave + offsetof(struct vmcb, save.<field>), ...)`) and
     how KVM uses its per-vCPU host-save page (`svm->hsave->save.<field>`), and
     it matches the APM's "the host state-save area has the same format as the
     guest state-save area".
   * `VMRUN` **refuses the entry** (`VMEXIT_INVALID` plus a named `BX_ERROR`)
     when `VM_HSAVE_PA` is zero or not page-aligned, instead of saving host
     state nowhere.  The internal copy is already complete at that point, so
     the exit can return to the host.
   * `#VMEXIT` **verifies** the page against the state `VMRUN` wrote and names
     the first field that differs (`VMEXIT: HSAVE-PAGE-CORRUPTED ... first
     differing field: RIP`), then restores the host state from the internal
     copy.  This is a deliberate conservative deviation: real hardware *loads*
     the host state from the page, and on a part without NPT (the K8 target) a
     guest that maps that physical page can scribble on it and send the CPU to
     garbage.  A harness must not turn a VMM defect into a wild jump inside the
     emulator, so the page is checked by name and the internal copy is used.
     Every wrong-page case is still caught, including the one a VMM can create:
     a bad `VM_HSAVE_PA`.
3. **Nothing else.**  No new device, no new environment variable, no change to
   any code path that runs with `BX_SUPPORT_SVM 0` - which is the pinned
   `config.h`, so **every existing arm runs the machine it ran before** and the
   timing hazard recorded for patch 0009 (an extra PCI function moved a
   USB-rescan arm by microseconds) cannot occur: these hunks are inside
   `#if BX_SUPPORT_SVM`.

**What it does not change.**  `VM_CR.SVMDIS` needs no hunk: Bochs already
enforces it where the architecture does.  `SetEFER()` refuses a write that sets
`EFER.SVME` while `VM_CR.SVMDIS=1` (the write faults, so `SVME` never becomes
1), and `VMRUN()` requires `EFER.SVME`; the driver's gate reads `VM_CR` and
refuses with the named "AMD-V disabled by firmware" record before it ever
writes `EFER`.  This was verified by reading the source, not assumed.

**What it does not add: a K8 rev F CPU model.**  `turion64_tyler` (family
`0xF`, model `0x68`, rev G) remains the K8 model, and it was **confirmed close
enough** for this backend rather than replaced: it has SVM revision 1, NASID
64, `SVMFeaturesEdx = 0` (no NPT, no NRIP, no decode assists, no LBR
virtualization), no POPCNT, no SSE4.1/SSE4.2 and long mode - i.e. exactly the
feature shape of a rev F Windsor (which differs in its CPUID model number and
errata, not in the SVM interface this backend uses).  A rev F model would buy
CPUID fidelity, not a single different code path; it is left as a future
harness addition and recorded here so the choice is visible.

**Verified.**  The series applies to a clean pinned baseline with
`git -c core.autocrlf=false apply -p1` and produces **48 files changed,
8024 insertions(+), 21 deletions(-)** (41 modified + 7 added), recomputed for
the nineteen-patch series.  A local MSVC
(v143, Release x64) rebuild of `baseline + 0001..0011` succeeded, and with it
the phase-1 M1 VMRUN test (whose VMCB **does not set the VMRUN intercept
bit**) still passes on `turion64_tyler`; the phase-2 M2 POPCNT/CRC32 run is the
evidence in `docs/SVM_DESIGN.md` section 11.  `BX_SUPPORT_SVM` stays `0` in the
committed `hw/bochs/config.h`, so the shipped binary and every other arm are
unchanged.

### 0013 - NVRAM persistence the enable-virtualization arm can actually use

**Why it exists.**  The enable-virtualization flow (`docs/VTX_ENABLE_FLOW.md`)
writes one CMOS bit, cold-resets, and reports the outcome on the next boot.
Reproducing that in Bochs needs a CMOS image that (a) survives a guest write
and (b) can be handed to the next process.  Bochs' own `cmosimage:` option
looks like the answer and is not: **enabling it changes the memory map DUET's
boot depends on.**  Measured on the same image and bochsrc that reaches the
menu without it, adding `cmosimage:` yields 4 EFI memory descriptors instead
of 6 and the boot stops at `Fail to load DUET images! System hang!` in
`probe_bootusb.py` (300 s, no `SSE42HV-BOOTMENU: begin`).  It also only writes
the file from the destructor, which a killed emulator never runs.

**What it does.**  Two environment variables, both inert unless set:

| variable | effect |
|---|---|
| `BX_CMOS_SEED=<path>` | after the normal CMOS initialisation, overlay the first 256 bytes of that file, adopt its status-register modes, refresh the clock, and register the extended bank at ports 0x72/0x73 |
| `BX_CMOS_SAVE=<path>` | after every guest write to 0x70/0x71/0x72/0x73, write the 256-byte array to that file |

The extended-bank registration matters on its own: stock Bochs registers
0x72/0x73 only when a 256-byte `cmosimage` was loaded, so without patch 0013
the logical bytes 0x80..0xFF that this flow derives (the synthetic AMI fixture
puts the VT-x bit at logical 0xAA) read 0xFF and every extended-bank checksum
mismatches.  The patch is a model of NVRAM persistence, not a board write:
nothing is stored outside these two files and nothing runs unless one of the
variables is set, so every existing arm runs the machine it ran before.

**Measured.**  With the synthetic AMI flash the analyser derives
`cmos=0x2A bank=extended bit=7 mask=0x80 sums=2 covers=1`; a seed built from
that analysis (bit clear, both checksums recomputed) is accepted, the flow
writes the data byte and the covering checksum, reads the image back, cold
resets, and the next boot reports.  The `bootmenu-vtx` arm is the CI consumer.

### 0014 - `usbswap` waits for an idle controller instead of failing

**Why it exists.**  Patch 0007's `usbswap` refused to replace the medium when a
bulk transfer was in flight:

```
usbswap: ohci port 1: a bulk transfer is in flight; retry when the guest is idle
```

That is correct about the hazard - the deferred packet's DMA buffer lives in the
`scsi_device_t` the swap destroys - but it is not a usable harness contract:
the deep-rescan arm stops the guest with `BX_DBG_BREAK`, and when the break
lands during a USB read the command always fails, so the arm is red for a
timing reason.  The transfer cannot be completed inside the debugger command
either: the command runs with the CPU stopped, so the emulated seek timer that
would complete it never fires, and a wall-clock wait can only time out.

**What it does.**  `swap_media()` **queues** the request and leaves the
medium untouched when `s.packet != NULL`; the reply says `queued` and names the
retry contract.  A later `usbswap` call with the controller idle clears the
queue and performs the swap.  The request is one slot in `usb_msd_state`
(`pending_swap`/`pending_swap_valid`); nothing acts on it automatically, and a
cleared slot never changes the medium by itself.

The arm's side is `hw/bochs/probe_usbswap.py`: on `queued` it resumes the guest,
waits for the menu's own bypass scan to finish (`bypass check` in COM1), breaks
again and retries, at most `--usbswap-retries` times (default 8).  Every retry is
printed and recorded in `RESULT_*.json` (`swap_attempts`, `swap_wait_s`).  This
is a bounded wait that reports itself, not a fixed sleep, and it keeps the
hazard rule: the medium is never swapped under a live transfer.

**Measured.**  On a run that stopped the guest mid-read, the first attempt
replied `queued`, the arm resumed, the menu finished its scan, and attempt 2
replaced the medium with the queue idle and no transfer in flight.  The
forward arm then reported `deep-rescan` and booted entry 1 from the re-mounted
volume; the reverse arm dropped the stale entry.  Because the failing timing is
host-dependent, the proof is the repeated `bootmenu-gpt` runs in CI (run IDs in
`docs/CI.md`), not a single local log.

### 0015 - the ACPI 32-bit PCI window follows the machine's aperture

**Why it exists.**  Bochs generates the ACPI tables OVMF installs from a
pre-compiled DSDT (`bios/acpi-dsdt.dsl` -> `iodev/acpi_dsdt_aml.h`).  That
DSDT hard-codes the PCI0 `_CRS` 32-bit memory window at
`0xC0000000-0xFEBFFFFF` - the aperture OVMF uses when the low RAM ends at
3 GB.  With `megs: 1024` OVMF's own 32-bit aperture starts at `0x80000000`
(`PlatformQemuUc32BaseInitialization` in OvmfPkg: the largest power-of-two
window ending at 4 GB that starts above RAM), and the firmware therefore
assigns the PCI VGA BAR there.  Linux trusts `_CRS`, says

```
pci 0000:00:02.0: BAR 0 [mem 0x80000000-0x80ffffff pref]: can't claim; no compatible bridge window
```

and re-assigns the BAR to `0xc0000000`.  `vesafb` keeps writing
`screen_info.lfb_base = 0x80000000`, which after the move decodes nothing, so
the adapter's live window still holds the firmware's TianoCore splash.  The
Linux 2-CPU arm's framebuffer assertion was red for this guest-side reason,
not because the capture hook (patch 0008) read a stale address: it read the
adapter's window correctly, and the window contained the last thing that had
been painted there.

**What it does.**  `bx_acpi_tables_c::build_dsdt()` rewrites the PCI0 `_CRS`
DWord Address Space descriptor's `_MIN` and `_LEN` (`_MAX` stays
`0xFEBFFFFF`) to the aperture computed from the RAM size, then repairs the
DSDT checksum.  The rule mirrors OVMF: for `ram_size < 3.5 GiB` the low RAM is
`ram_size`, otherwise 3 GiB; the aperture is the largest power of two ending
at 4 GiB that starts above that.  The 1 GiB Linux arm gets
`0x80000000-0xFEBFFFFF` (length `0x7EC00000`); the 3 GiB WinPE rig keeps
`0xC0000000` and the DSDT bytes are left exactly as compiled.  The rewrite is
logged as

```
ACPI: DSDT PCI0 _CRS 32-bit window 0x80000000-0xFEBFFFFF (1024 MB of RAM); the compiled 0xC0000000 is the 3 GB case
```

A DSDT without the expected descriptor is left alone and logs an error rather
than patching arbitrary bytes.

**Measured.**  Local Windows build of the pinned baseline + all patches, same
OVMF firmware, kernel container and `guest-normal.bin` as the arm:

| | before 0015 | after 0015 |
|---|---|---|
| Linux COM1, VGA BAR | `can't claim; no compatible bridge window`, then `BAR 0 [mem 0xc0000000-...]: assigned` | neither line: the BAR stays `0x80000000` |
| `bochs.log` | `Memory access handlers unregistered: 0x80000000` | no move |
| final capture | TianoCore splash: 106 distinct bytes, one value 99.2% | kernel fbcon screen: 159 distinct bytes, 20,241 lit pixels in the top 320 rows, 13 text bands below the fbcon logo |

The 2-CPU arm's step 11 asserts the after-column (docs/CI.md, "The Linux
console reaches the adapter"): the final frame must contain the kernel's text
below the logo and the pre-console firmware frame must not.

### 0016 - the SVM IOPM applies to every I/O instruction, not just the legacy path

**Why it exists.**  Bochs consults the SVM I/O permission map from inside
`allow_io()`, the legacy permission path, and that path is only entered when
`CR0.PE && (VM86 || CPL > IOPL)`.  Silicon consults the IOPM for every I/O
instruction a guest executes, whatever the CPL, and before the protection
checks: a port the map marks is a `#VMEXIT`, never a `#GP`.  Bochs therefore
inverts the architectural order in two visible ways: a VM86 or CPL>IOPL guest
whose TSS map denies the port takes `#GP(0)` and never reaches the map, and the
CPL-0 case is intercepted only because the permission path is skipped there.

This is the same class as 0011's removal of the non-architectural
VMRUN-intercept requirement: the model is wrong, not the guest.  It blocked the
I/O half of the SVM backend's M3c evidence, which is a CPL-0 guest.

**What it does.**  `SVM_IO_INTERCEPT(i, port, len)` is called at the top of all
18 `IN`/`OUT`/`INS`/`OUTS` handlers, before `allow_io()`; `allow_io()` then
keeps only the legacy TSS/IOPL logic and its SVM block runs only when the new
ordering is off.  Everything is behind `BX_SUPPORT_SVM`, and the new ordering is
**opt-in**: `BX_SVM_IOPM_ALL_CPL=1` selects it; the default keeps the pre-patch
path, so no arm that existed before this patch changes behaviour (the rule
0009/0010/0012 follow).

**Measured (`turion64_tyler`, 2 CPUs, OVMF rig).**  The SVM
backend's M3c I/O guest runs at CPL 0 with `IOPM[0x3F8..0x3FF]` = 0xFF.  With
`BX_SVM_IOPM_ALL_CPL=1` the guest's ten `out dx, al` marker bytes took
`EXITCODE 0x7B`; the handler decoded `EXITINFO1 = 0x3F80110` (port `0x3F8`,
LEN8, ASIZE32), read the instruction through the guest's own RIP, and wrote the
byte to the real UART from root mode, so `3C-IO-OK` appears on COM1 from those
writes and the guest's own counter reaches 10.  With the map cleared the same
guest takes **zero** I/O exits and the bytes still reach the UART.  The log also
shows one open harness question: the *first* I/O instruction a guest run
executes is not attributed (no exit, no state), which is recorded in
`docs/SVM_DESIGN.md` section 15 rather than papered over.

### 0017 - a simple NVMe controller, so the DUET NVMe driver can execute

**Why it exists.**  `docs/FEATURE_COVERAGE.md` listed NVMe as *present in the
FV, unprovable in the emulator*: the field `tools/fv_block_producers.py`
asserted the FFS file, and nothing had ever executed it.  The pinned Bochs has
no NVMe model - `iodev/` has ATA, PCI IDE, USB, VGA and the two SPI bridges,
`iodev/devices.txt` lists no NVMe device, and no text source mentions one - so
this is a model, not a wiring job.  Patch 0017 is a harness device in the same
spirit as 0009's ICH7 SPI controller.

**The PCI function.**  Bus 0, device 4, function 0; vendor `1b36`, device
`0010` (the QEMU NVMe ID pair), class `010802`, header type 0.  BAR0 is a
64-bit memory BAR of 16 KiB; the BAR is sized and assigned by the firmware, and
the model logs the assignment (`NVMe: BAR0 mapped at ...`).  There is no MSI,
no MSI-X and no PCIe capability: the driver polls, and no interrupt is raised.

**Registers (NVMe 1.3 section 3, figures 39-45).**  `CAP` 0x00, `VS` 0x08
(`0x00010300`), `INTMS` 0x0C, `INTMC` 0x10 (stored, no effect), `CC` 0x14,
reserved 0x18, `CSTS` 0x1C, `NSSR` 0x20 (writes ignored - there is no
subsystem reset), `AQA` 0x24, `ASQ` 0x28, `ACQ` 0x30, and the SQ/CQ doorbells
at `0x1000 + qid*8` and `0x1004 + qid*8`.  `CAP` advertises `MQES=1023`,
`CQR=1`, `TO=15`, `DSTRD=0`, `CSS=1` (NVM command set) and 4 KiB pages.
`CC.EN` 0->1 validates `CSS=0`, `MPS=0`, `IOSQES=6`, `IOCQES=4`, the admin
queue attributes and the page-aligned `ASQ`/`ACQ`, then sets `CSTS.RDY`.
`CC.EN` 1->0 clears it and the queues.  `CC.SHN=1/2` sets
`CSTS.SHST=completed` immediately (shutdown processing is a no-op).

**Admin command set (NVMe 1.3 section 4).**

| opcode | command | model behaviour |
|---|---|---|
| `06h` | Identify | CNS `1` = controller, CNS `0` = namespace 1; 4096 bytes through PRP1/PRP2.  Other CNS values are Invalid Field |
| `05h` / `01h` | Create I/O CQ / SQ | qid 1 and 2, `QSIZE+1` entries, `PC=1`, page-aligned PRP1; an SQ must name a created CQ |
| `04h` / `00h` | Delete I/O CQ / SQ | qid 1 or 2; clears the queue |
| `09h` / `0Ah` | Set/Get Features | FID `07h` Number of Queues returns the two pairs; `06h` Volatile Write Cache returns 0; `01h`/`02h` are accepted and have no effect; anything else is Invalid Field |

Async Event Request, Abort, Get Log Page, firmware download, Format NVM,
namespace management/attachment and Security Send/Receive answer with
**Invalid Command Opcode** and are not silently accepted.

**NVM command set (NVMe 1.3 section 5).**  Read (`02h`), Write (`01h`) and
Flush (`00h`) on queue 1 or 2.  `SLBA` is CDW10/11, `NLB` is CDW12 bits 15:0
(0-based), the data moves through PRP1/PRP2 and a PRP list when the transfer
spans more than two pages, and `NSZE`/LBA-range checks return the NVMe generic
status codes (not a silent short transfer).  A Write reaches the backing file
and `fflush()` before the completion is posted; a Read is served from the file.
The edk2-stable201808 driver creates **two** I/O queue pairs (`NVME_MAX_QUEUES`
is 3: qid 1 blocking, qid 2 async), so both are modelled; the rig's I/O runs on
qid 1.

**The namespace.**  Exactly one, NSID 1.  `NSZE = NCAP = NUSE = image_size /
512`, `NLBAF=0`, `FLBAS=0`, LBAF0 `LBADS=9` (512-byte blocks), no metadata,
no end-to-end protection, `ONCS=0`, `VWC=0`.  The image is a raw file opened
`r+b` (falling back to `rb` for a read-only arm); a size that is not a
positive multiple of 512 disables the device with an error instead of inventing
a geometry.  A stable synthetic EUI64 is published.

**Deliberately absent - and therefore untested by this model.**

* MSI/MSI-X and every interrupt source; the driver's interrupt path is not
  exercised, only its polling path.
* Controller resets beyond `CC.EN` 0->1, the timeout-recovery reset, `NSSR`,
  and async event requests.
* More than one namespace, namespace IDs other than 1, an inactive namespace,
  or a namespace that appears/disappears.
* Metadata, end-to-end protection, SGLs, fused commands, compare,
  write-uncorrectable, write-zeroes, dataset management, reservations,
  firmware download/commit, Format NVM.
* Get Log Page, SMART/health and the error log.
* Volatile write cache (VWC=0), CMB/PMR, boot partitions, SR-IOV, multiple
  doorbell strides, MMIO wider than 8 bytes.
* Real-controller timing: `CSTS.RDY` is immediate, a command completes inside
  the doorbell write, and there is no queue-full/interrupt-coalescing policy.

**Presence is an environment opt-in**, the same style as patch 0009's
`BX_ICH7_SPI`:

```
BX_NVME=1  BX_NVME_IMG=<raw image path>
```

With `BX_NVME` unset the function is not registered, so the same firmware can
be run with and without the device; that is the must-fail control.  The model
is compiled unconditionally and has no configure switch (a switch would create
a way for a rig to lose the device and turn a driver failure into "device not
present").  It is added to the static object list in `iodev/Makefile.in` and to
the `vs2019` iodev project; the series' `configure && make` line builds it as
part of `libiodev.a`.  The plugin-mode (`--enable-plugins`) MSVC workspace is
not extended, matching the static build the rigs use.

**The rig and the measured result.**  `hw/bochs/nvme/run-nvme.ps1` (and
`hw/bochs/nvme/README.md`) boots the DUET chain from the shipped `Efildr20`
on an ATA disk, with the patch-0017 controller backed by a 128 MiB GPT/ESP
image, and runs the boot menu's test-only `SSE42HV_BOOTMENU_INSTALL_AUTOTEST=1`
build.  The driver binds (`Identify Controller`, `Identify Namespace`,
`Create I/O CQ/SQ` qid 1 and 2), the namespace enumerates as
`PciRoot(0x0)/Pci(0x4,0x0)/NVMe(0x1,...)`, and the installer writes stage 1 and
one ESP file through the model:

```
SSE42HV-INSTALL: autotest scan disk 1: 128 MiB style=GPT esp=1 uefi=yes verdict=stage 1 missing
SSE42HV-INSTALL: |   Path     : PciRoot(0x0)/Pci(0x4,0x0)/NVMe(0x1,01-56-48-32-34-45-53-53)
SSE42HV-INSTALL: autotest install verified=1 stage1=1 vbr=0 files=1 detail=... read-back verified
SSE42HV-INSTALL: autotest after disk 1: ... verdict=healthy
SSE42HV-INSTALL: autotest done
```

The model logged 91 writes (LBA 0, the ESP, 64 KiB chunks); the backing image
SHA256 changed from `02C9F7...` to `F11771...`; the rewritten
`EFI/BOOT/BOOTX64.EFI` reads back with the source's SHA256 and the installed
stage 1 is `mkgptdisk.py --verify --require installed`'s `stage1: "ours"`.
With `BX_NVME` unset the same arm logs `autotest no installable disk` and no
NVMe marker - the must-fail.

**Two measured caveats, reported rather than hidden.**

1. **SeaBIOS 1.16's NVMe INT13h path conflicts with the DUET NVMe driver.**
   The shipped `bios.bin-1.16.0` has its own NVMe driver and exposes the
   namespace as an INT 13h drive.  `Int13BlockIoDxe`'s dedup only compares ATA
   channels, so the NVMe medium is published by both the native driver and the
   INT13 driver; both drive the same controller queue pair (the model logged
   `SQ1 tail 69 out of range (2 entries)` after DUET re-created qid 1 with two
   entries).  On the real board a native NVMe stack would need the dedup rule
   to recognise NVMe, or the BIOS's NVMe INT13h path to be absent.  On the rig,
   SeaBIOS's INT13h NVMe path plus an SMI in flight also walks into Bochs'
   known SMM/VMX storm (1.1M SMM entries, no guest progress).  The arm
   therefore uses Bochs' `rombios` (`bios/BIOS-bochs-latest`, 128 KiB), which
   has no NVMe INT13h handler; DUET's own `NvmExpressDxe` is then the only
   path.  This is a **firmware/BIOS interaction defect to report**, not a
   reason to edit `hw/duet/patches/`.
2. **This is a model, not a controller.**  A green arm proves the boot
   driver's bind/enumerate/read/write/verify path against this model.  It does
   not prove MSI, resets, multiple namespaces, real link behaviour or any
   board result.

**Files.**  New `iodev/nvme.cc` (1293 lines) and `iodev/nvme.h` (128);
`iodev/Makefile.in` (+9), `iodev/devices.cc` (+4), `plugin.h` (+2) and the
upstream `vs2019` `iodev.vcxproj` (+2).  The patch changes 6 files, 1438
insertions and no deletions.  The full 19-patch series is 48 files, 8024/21
when applied to the pinned baseline.

**Specification.**  NVMe 1.3: section 3 and figures 39-45 (register model,
`CAP`/`CC`/`CSTS`/`AQA`/`ASQ`/`ACQ` and doorbells), section 4 (admin command
set, Identify Controller/Namespace figures, Create/Delete I/O queues, Set/Get
Features), section 5 (Read/Write/Flush, PRP1/PRP2/PRP list, SQ/CQ entry
formats and the phase tag).  No register or command layout is invented.

### 0018 - a minimal virtio-gpu 2D device, so the viogpudo driver can bind

The Windows `viogpudo` driver (`VEN_1AF4&DEV_1050`) needs a virtio-gpu 2D
device that survives D3 power transitions.  Patch 0018 adds a minimal model at
`0:05.0`: modern virtio-pci (non-transitional, `VIRTIO_F_VERSION_1`), a 16 KiB
64-bit BAR0 with the virtio-pci capability layout (COMMON_CFG / NOTIFY_CFG /
ISR_CFG / DEVICE_CFG / PCI), and two split rings (vq0 = ctrl, vq1 = cursor).
It implements `GET_DISPLAY_INFO`, `GET_EDID` (a minimal 128-byte block),
`RESOURCE_CREATE_2D`, `RESOURCE_FLUSH` (a state no-op - there is no display
backend), `TRANSFER_TO_HOST_2D` (guest backing -> a device shadow copy, the
QEMU row-by-row/full-width semantics), `RESOURCE_ATTACH_BACKING` /
`RESOURCE_DETACH_BACKING`, `RESOURCE_UNREF`, `SET_SCANOUT` and the cursor
commands.  Config space carries `events_read`/`events_clear` with
`VIRTIO_GPU_EVENT_DISPLAY`, `num_scanouts=1`, `num_capsets=0`.

**The D3/S3 contract is the point, not a stub.**  A write of 0 to the device
status byte (what the driver does on D3 entry / S3 suspend) tears everything
down - queues, resources, ISR, INTx - and is idempotent; a fresh driver init
re-runs the full bring-up.  All DMA goes through the Bochs memory handlers, so
it works with or without `VIRTIO_F_ACCESS_PLATFORM` (which the model accepts
best-effort).  Interrupts are INTx level from ISR bit 0; ISR reads clear and
deassert; a config change raises ISR bit 1 and bumps `config_generation`.

**Presence is an environment opt-in**, the same style as 0009 and 0017:
`BX_VIRTIO_GPU=1` enables the device (default off, so no rig arm changes
unless it asks for one).  The backing path is system memory via
`RESOURCE_ATTACH_BACKING` (the `UsePhysicalMemory=0` default), with the BAR0
framebuffer read supported but secondary.

**Files.**  New `iodev/virtio_gpu.cc` (1526 lines) and `iodev/virtio_gpu.h`
(210); `iodev/Makefile.in` (+9), `iodev/devices.cc` (+5), `plugin.h` (+2) and
the upstream `vs2019` `iodev.vcxproj` (+2).  The patch changes 6 files, 1754
insertions and no deletions.

**Specification.**  The virtio 1.x spec (the virtio-pci modern transport and
the split virtqueue) and the virtio-gpu protocol (`linux/virtio_gpu.h`: the
command/response codes, `virtio_gpu_config`, `virtio_gpu_ctrl_hdr` and the
2D/EDID/cursor command structs); QEMU's `hw/display/virtio-gpu.c` for the
T2D copy semantics and the config/feature behaviour.  No command or register
layout is invented.

**What is and is not proved.**  In Bochs the device enumerates: the BIOS
assigns BAR0 and routes INTx, and the device registers at `0:05.0` with
`BX_VIRTIO_GPU=1`.  The reset/shutdown/re-init contract is implemented at the
device level.  **Not proved here:** a Windows `viogpudo` bind against this
model, an end-to-end D3/S3 cycle through the guest OS, or any board result.
Those remain for the WinPE cell; this patch is the model half.

### 3.7 - CPU models, and what each one provides

`cpu: model=` selects one of these.  "Native" means the instruction executes
on the emulated CPU; "-" means the CPUID bit is clear and the instruction
raises `#UD`, so the driver's emulator has to handle it.  A model is only
usable for this 64-bit VT-x driver if it has both long mode and VT-x.

| Bochs model | CPUID | 64-bit | VT-x | SSE4.1 | SSE4.2 | POPCNT | XSAVE | What the model exercises |
|---|---|---|---|---|---|---|---|---|
| `core2_penryn_t9600` (stock, the board target) | 6/0x17/0xA | yes | yes | **native** | - | - | **native** (Bochs enables it; real Penryn has none) | SSE4.2/POPCNT emulated. **SSE4.1 is bypassed.** The guest still traps XSAVE because the driver keeps the real `CR4.OSXSAVE` clear |
| `core2_duo_merom_t7700` (patch 0006) | 6/0x0F/0xB | yes | yes | - | - | - | - | **all four emulated**: SSE4.1, SSE4.2, POPCNT and XSAVE |
| `core_duo_t2400_yonah` | 6/0x0E/0xC | **no** | yes | - | - | - | - | unusable: 32-bit only |
| `atom_n270` | 6/0x1C/0x2 | **no** | **no** | - | - | - | - | unusable: 32-bit, and the CPU gate refuses (no VT-x) |
| `p4_prescott_celeron_336` | 0xF/0x4/0x1 | yes | **no** | - | - | - | - | unusable for the driver: the CPU gate refuses (no VT-x) |
| `corei5_lynnfield_750` | 6/0x1E/0x5 | yes | yes | native | native | native | - | XSAVE emulated; SSE4.1/4.2/POPCNT bypassed |
| `corei5_arrandale_m520` | 6/0x25/0x2 | yes | yes | native | native | native | - | same, plus AES/PCLMULQDQ native |
| `corei7_sandy_bridge_2600K` | 6/0x2A/0x7 | yes | yes | native | native | native | native | nothing this driver emulates is exercised (AVX is native but never advertised to the guest) |
| `corei7_haswell_4770` | 6/0x3C/0x3 | yes | yes | native | native | native | native | same; AVX2/MOVBE/RDRAND also native, all hidden from the guest |

The table is the answer to "which model should an arm use": only Merom has
none of the four features the driver emulates.  Nehalem/Westmere test only
XSAVE; Penryn tests everything except SSE4.1; Sandy Bridge and later test no
emulated instruction at all.

> **On Penryn the SSE4.1 emulator is bypassed; the Penryn arm does not test
> it.**  A green `boot`/`bootmenu-*` run on `core2_penryn_t9600` proves the
> guest's SSE4.1 instructions worked, not that our SSE4.1 code did anything.
> The `boot-merom` job is the arm that executes the `#UD` -> emulate -> resume
> path for SSE4.1.

**The XSAVE caveat.**  The stock `core2_penryn_t9600` model enables
`BX_ISA_XSAVE` and reports CPUID.1:ECX[26], unlike a real Penryn.  That does
not bypass the driver's XSAVE emulator: the VMCS marks `CR4.OSXSAVE` host-owned
because the driver was written for a host without XSAVE, so the guest's write
lands in the read shadow and the real `CR4.OSXSAVE` stays 0.  The guest's
XSAVE-family instructions therefore `#UD` and are emulated on both models.
What the Penryn model does bypass is SSE4.1, whose instructions are gated by
CPUID.1:ECX[19] alone and execute natively when it is set.

**The Merom arm's evidence (local).**  The OVMF launcher firmware
booted on `core2_duo_merom_t7700` with `[KAT] === Summary: 173 passed, 0
failed ===` (the 173 is the firmware built before the last KAT addition; the
CI firmware reports its own total and asserts it against the source floor),
`=== GUEST SELF-TEST PASSED: 15 passed, 0 failed ===`, and the guest CPUID
overlay read back `ecx=0x84B8639D` with SSE4.1/SSE4.2/POPCNT/XSAVE set - the
same value the Penryn run produced.  The measurable difference is the trap
path: the `ExitBootServices` exit summary recorded **11 exception exits on
Merom vs 7 on Penryn**, the four extra being the SSE4.1 groups in the guest
self-test that Penryn executed natively.  The shipped boot-menu image also
booted on the same model and reached `SSE42HV-BOOTMENU: begin`, `driver ACTIVE
- KAT passed`, `entries=0`, `no bootable media - halting`.

**What it does not prove.**  Bochs is not silicon: the model is a
reconstruction, the board has never run the driver, and a Bochs-only result
cannot validate the target's microarchitecture.  The model also omits SMX/TXT
(not modelled by Bochs) and does not claim to reproduce a T7700's performance
counters.  The Penryn arm remains the board-target arm; Merom is the
emulator-coverage arm.

---

## 4. Applying the patches

```sh
# from the directory that contains bochs/  (e.g. the Bochs/ clone root)
cd Bochs
for p in /path/to/hw/bochs/patches/0*.patch; do
    git -c core.autocrlf=false apply -p1 "$p"
done
```

Apply them in the order listed by `patches/series`; patch 3 uses
`bx_s3_wake_vector`, which patch 2 defines.

**Line endings matter.** This host has `core.autocrlf=true` set system-wide
(`git config --system core.autocrlf` returns `true`), and with that setting
`git apply` rewrites every patched file to CRLF - the patched sources then
differ from the tree that was built. Always pass
`-c core.autocrlf=false`. `patch -p1` also works and does not convert.

All nineteen patches were verified to apply, in order, to a fresh **git
checkout** of the baseline with `git -c core.autocrlf=false apply -p1` - the
exact command `verify.yml` and `rig.yml` use - on Windows and Linux, and the
result is the same 48 files (41 modified + 7 added) and the same 8024/21 as
the tree that was built. The series is platform-neutral: patch 0001's
Win32/POSIX choice is made by the preprocessor inside the patched source, so
the same forty-one modified files result on both platforms. (A *zip
extraction* stored with CRLF does not match LF patch context; use a git
checkout or run `patch -p1`, which normalises. `git apply --ignore-whitespace`
also works.)

## 5. Building

Two host builds are supported, and both start from baseline + patches
(section 4). The MSVC build is the one the historical evidence came from; the
Linux build is the one CI's `rig` job uses.

### 5.1 Windows / MSVC

The MSVC project files are upstream's, committed here for convenience
(`vs2019/`). Upstream also ships them as
`build/win32/vs2019-workspace/vs2019/`; the committed copies are the same
files, placed where the build steps below expect them.

1. Baseline + patches as in section 4.
2. Copy the build inputs into the source root `bochs/`:
   * `hw/bochs/config.h` - the generated configuration for the USB build
     (authoritative; `config-usb.diff` shows what it changes against
     `config.h.in`). For the **non-USB rig** build use `hw/bochs/config-rig.h`
     instead, which differs only in the three `BX_SUPPORT_USB_{UHCI,OHCI,EHCI}`
     switches (0 instead of 1; `BX_SUPPORT_USB_XHCI` is 0 in both).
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

### 5.2 Linux / POSIX

Dependencies: a C/C++ toolchain, GNU make, and flex/bison if you want make to
regenerate the debugger parser (the generated `bx_debug/bx_parser.cc` and
`bx_lexer.c` are committed, so a build without flex/bison also works once).
`configure` generates `config.h`; do **not** copy the Windows
`config-rig.h` (that file is a generated MSVC configuration, not a portable
header).

The configure line below is the POSIX equivalent of the committed
**`config.h`** (the USB build the evidence came from): cpu level 6, x86-64,
VMX=2, SMP, the internal debugger (needed by the remote channel), no readline
(the channel must own the console), PCI/VBE for OVMF, the nogui display used by
the headless boots, and the **UHCI, OHCI and EHCI USB controller models** the
USB boot path and the GPT/ESP USB arm need.

```sh
cd bochs
./configure \
    --enable-cpu-level=6 --enable-x86-64 --enable-vmx=2 --enable-smp \
    --enable-debugger --disable-debugger-gui --disable-readline \
    --disable-assert-checks --disable-iodebug \
    --enable-monitor-mwait --enable-pci --enable-clgd54xx \
    --enable-busmouse --enable-gameport --disable-cdrom \
    --enable-usb --enable-usb-ohci --enable-usb-ehci \
    --disable-usb-debugger \
    --with-nogui \
    --without-x11 --without-sdl --without-sdl2 --without-term \
    --without-rfb --without-vncsrv --without-wx
make -j"$(nproc)"
```

**Bochs spells UHCI `--enable-usb`**; this version has no `--enable-usb-uhci`
(configure offers `--enable-usb`, `--enable-usb-ohci`, `--enable-usb-ehci`,
`--enable-usb-xhci`).  The literal `--enable-usb` line is the UHCI controller,
not "USB in general": enabling only `--enable-usb-ohci` builds a Bochs that
accepts `usb_ohci` but rejects `usb_uhci`.

The binary is `bochs/bochs`; the BIOS/VGA option ROM images are under `bios/`
(`bios/BIOS-bochs-latest`, `bios/VGABIOS-lgpl/VGABIOS-lgpl-latest.bin`).
`rig.yml` runs exactly these commands and caches `bochs-bin/`.

#### Why the extra switches: feature parity with `config.h`

The configured feature set - not the file bytes - is what has to agree between
the MSVC evidence build and the Linux CI build.  `config.h` is a Windows
configuration (it carries `MSVC_TARGET`, `SIZEOF_*`, `BX_HAVE_*` host values),
so the two config files can never be byte-identical; they can and should select
the same emulated machine.  The nine switches beyond the CPU/PCI/debugger set
exist for that reason:

| switch | `config.h` value | why it is passed |
|---|---|---|
| `--enable-usb` (UHCI) | `BX_SUPPORT_USB_UHCI 1` | the board's USB boot path; one of the three models the probes use |
| `--enable-usb-ohci` | `BX_SUPPORT_USB_OHCI 1` | the GPT/ESP USB arm's controller |
| `--enable-usb-ehci` | `BX_SUPPORT_USB_EHCI 1` | parity with the evidence build (not used by the arms) |
| `--enable-busmouse` | `BX_SUPPORT_BUSMOUSE 1` | the evidence build has the InPort/Standard bus-mouse model |
| `--enable-gameport` | `BX_SUPPORT_GAMEPORT 1` | the evidence build has the PC gameport |
| `--disable-cdrom` | `BX_SUPPORT_CDROM 0` | configured out in `config.h` |
| `--disable-assert-checks` | `BX_ASSERT_ENABLE 0` | off in `config.h`; CI matches the evidence build's assertions |
| `--disable-iodebug` | `BX_SUPPORT_IODEBUG 0` | the debugger I/O ports are off in `config.h` |
| `--disable-usb-debugger` | `BX_USB_DEBUGGER 0` | off in `config.h` (the remote channel uses `BX_DEBUGGER`, not the USB debugger) |

`BX_SUPPORT_VMX`, `BX_SUPPORT_SMP`, `BX_CPU_LEVEL`, `BX_SUPPORT_X86_64`,
`BX_SUPPORT_MONITOR_MWAIT`, `BX_SUPPORT_PCI`, `BX_SUPPORT_CLGD54XX`,
`BX_WITH_NOGUI`, `BX_DEBUGGER` and the rest are already covered by the main
line.  With these switches the only remaining `config.h` differences are host
and toolchain values (`MSVC_TARGET`, `SIZEOF_*`, `BX_HAVE_*`, `BX_WITH_WIN32`,
`BX_USE_*_SMF`, `BX_HAVE_INT128`, ...), which describe the compiler, not the
emulated machine.  `config-rig.h` (the non-USB variant) is left as the record
of the older local rig build; it is not the CI configuration any more.

The ICH7 SPI controller (patch 0009) deliberately adds **no** configure switch
and therefore no row to the table above.  It is compiled unconditionally (a few
hundred lines, no external dependency) and instantiated only when the bochsrc
selects `chipset=i440fx`.  A `--enable-spi` would create a way for a rig to run
without the device and turn a real SPI failure into "device not present" - the
false negative the arm exists to remove - and `config.h` would have to grow a
`BX_SUPPORT_SPI` that the table above would then have to mirror.  The runtime
gate keeps the emulated machine identical on every other chipset.

The NVMe controller (patch 0017) follows the same rule: it adds **no** configure
switch and therefore no row to the table above.  It is compiled unconditionally
(`iodev/nvme.cc` has no external dependency) and instantiated only when
`BX_NVME=1` is set, with `BX_NVME_IMG` naming the backing file; with the variable
unset the PCI function is not registered at all.  The series' `configure &&
make` line builds it into `libiodev.a`; the static `vs2019` iodev project lists
it, and the plugin-mode workspace is deliberately not extended (the rigs use
the static build).

The remote debugger channel defaults to the Unix-domain socket
`/tmp/bochsdbg` on POSIX (named pipe `\\.\pipe\bochsdbg` on Win32);
`BX_DBG_PIPE=/some/path` overrides it.

## 6. What the harness needs from Bochs

The rigs rely on the following. Everything in the first block is **added by
our patches**; everything in the second block is **stock upstream**, which the
pinned baseline provides - nothing else is used.

### Added by the patch series (all covered)

| facility | mechanism | used by |
|---|---|---|
| remote debugger console | `BX_DBG_REMOTE`, `\\.\pipe\bochsdbg` (Win32) / `/tmp/bochsdbg` (POSIX), `<bochs:N>` prompts | debugger scripts (11), CI smoke test |
| text screen inspection | `BX_VGA_DUMP` | 9 scripts |
| RGB framebuffer inspection | `BX_VGA_RGB`, `BX_VGA_GEOM` (patch 0008 reads through the adapter's `mem_read()` and its live LFB window; a flat frame fails by name) | 14 scripts |
| keyboard injection | `BX_KEYINJECT` | 5 scripts, incl. WinPE keyfeeds |
| guest memory dump | `BX_MEMDUMP` | 4 scripts |
| guest-triggered payload load | `BX_LOADFILE`, ports `0x4F0..0x4F9` | 53 scripts |
| in-guest log ring | `BX_LOG_RING`, ports `0x4E0..0x4EC` | 7 scripts |
| ACPI S3 wake vector | `bx_s3_wake_vector`, ports `0x4FA..0x4FD` | S3 arms |
| OVMF S3 enablement | fw_cfg `etc/system-states` | OVMF S3 arms |
| VMX VMCS tracing | `BX_ERROR` in `VMXReadRevisionID` | VMX diagnostics |
| USB backing-image swap | `usbswap <port> <path>` debugger command | `hw/bochs/probe_usbswap.py` (the `bootmenu-gpt` swap arms) |
| host-side debugger break | `BX_DBG_BREAK=<path>`, one appended byte = one break | `hw/bochs/probe_usbswap.py` |
| ICH7 SPI flash controller | PCI `0:1f.0` RCBA at config `0xf0`, legacy SPIS/SPIC/SPIA/SPID at `RCBA + 0x3020`, read-only, backed by the loaded `romimage` or by `BX_ICH7_SPI_FLASH`; opt-in with `BX_ICH7_SPI=1` | `boot-spi` (`hw/bochs/spi_probe.py --mode raw` and `--mode reader`) |

**Nothing the harness uses is missing from the patch series.** The one thing
that is *not* a patch is the build configuration (`config.h`), and both
variants are committed.

### Stock Bochs features used as-is

* `-debugger` command line, `bx_debug` command set (`r`, `c`, `sreg`, `u /`,
  `xp /`, `pb`, `watch`, `trace`, `dump`) - driven over the patched pipe.
* `bochsrc` options: `megs`, `romimage` (OVMF `OVMF-pure-efi.fd` at
  `0xffe00000`), `vgaromimage`, `cpu: count=..., model=..., ips=...`,
  `display_library: nogui`, `vga: extension=vbe`, `ata0-master` flat disk,
  `boot: disk`, `com1: mode=file`, `log:`, `panic: action=report`,
  `error: action=report`, `clock: sync=none`.
* `cpu: model=` selection.  The stock `core2_penryn_t9600` is the board-target
  model; patch 0006 adds `core2_duo_merom_t7700`.  Section 3.7 tabulates what
  each model provides and which features it leaves to the emulator.
* `usb_uhci` / `usb_ohci` / `usb_ehci` device models (the `disk` class
  supports `portN=disk, optionsN="path:..., proto:bbb"`) and the CL-GD54xx VGA
  model - compiled in by `config.h` on MSVC and by the configure line above on
  Linux, source unmodified.
* the 0xB8000 text framebuffer and `vga_update_text` path - unmodified; the
  patch only *reads* the text buffer.

## 7. Reproducibility

* committed binary: `bochs-3.1-usb-uhci-ehci-ohci.exe`, 2,621,440 bytes,
  SHA256 `2F03B8D8C2885265C36FAC9967972CB4986B09E8E75029DC42C79662C41E5321`
  - identical to `work\duet\bochs_usb\obj-release\bochs.exe`, i.e. the file the
  USB rig actually runs.  **That binary does not include patches 0006-0014: it
  has neither the `core2_duo_merom_t7700` model, nor the `usbswap` command, nor
  the device-side framebuffer read, nor the ICH7/AMD/nVidia SPI models, the SVM
  fidelity fix, the FEATURE_CONTROL/CMOS models or the idle-queue fix**; the
  Merom and swap arms, every framebuffer capture, the `boot-spi`/`bootmenu-vtx`
  arms and the `[V]` flow use the source-built binary from CI (`rig.yml`'s
  `bochs` job), never this committed file.  A local MSVC x64 Release build of
  baseline + all seventeen patches accepts every addition; 0015 and 0016 add
  no device model.  It is not
  committed because the executable embeds a timestamp and because the CI build
  is the authoritative one.
* the non-USB rig binary `edkenv\Bochs\bochs\obj-release\bochs.exe` is
  2,457,600 bytes, SHA256
  `899EC09DDB3BB826A70046353CE86C43442FB206DE6DF01427A95F763CE3AE30`,
  built from the same patched sources with `hw/bochs/config-rig.h`; like the
  committed USB binary it predates patches 0006, 0007, 0008 and 0009.

The patch series was rebuilt from the pinned baseline and the committed
build inputs on both platforms:

* **Windows / VS2019 14.29, x64 Release** (the shipping harness build):
  `obj-release\bochs.exe`, 2,462,208 bytes for baseline + this series.  The
  executable embeds a build timestamp, so its SHA256 changes between builds;
  the build is reproducible in function, not byte-for-byte.  With patch 6 the
  same MSVC build is 2,625,536 bytes (the USB layer carries the swap
  command and the device-side medium replacement).
* **Linux / configure && make** (CI `rig.yml`): the size and the feature set
  are the reproducible part; the executable embeds a build stamp, so the hash
  differs between builds.  The cold configure+make took **39 s** on the runner,
  and the five USB
  controller objects (`usb_uhci`, `usb_ohci`, `usb_ehci`, `uhci_core`,
  `ohci_core`) compile in **4.4 s** of it.  The
  startup check printed `USB support: UHCI OHCI EHCI`, and
  `dbg-channel-smoke.py` connected to `/tmp/bochsdbg`, ran a command,
  disconnected, reconnected and saw the same `<bochs:0> ` framing as the
  Windows pipe.  The `boot-merom` job is the consumer of patch 0006's
  object: if the model were not compiled in,
  `cpu: model=core2_duo_merom_t7700` would be rejected at bochsrc parse
  time and the job would fail before booting anything.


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
  fuzz, but only the pinned baseline is verified.
* Patch 0006's `core2_duo_merom_t7700` is **our model**, not upstream Bochs.
  It is reconstructed from a real T7700 CPUID dump and the Core 2 leaves the
  Penryn model already had; it is adequate for booting and for exercising the
  emulator, but it is not a cycle-accurate T7700 and it omits SMX/TXT, which
  Bochs does not model.  Do not cite a green Merom run as a hardware result.
* Patch 0009's ICH7 LPC bridge and SPI controller are **our harness model**,
  not upstream Bochs and not a cycle-accurate ICH7.  They implement only the
  register file the ROM read path touches, and only the READ opcode; program
  and erase cycles are refused by design and must stay refused.  The model is
  present only on `chipset=i440fx`, so it says nothing about a 440BX machine,
  and a green `boot-spi` run proves the emulated controller and the reference
  register dance - not that real ICH7 silicon or the firmware's own reader
  behaves the same way.

## 9. Licence

Bochs is LGPL-2.1-or-later. The patched sources and the redistributed
executable are covered by that licence; the patches are offered under the same
terms.

## History notes

* The pinned upstream baseline is commit
  `8012eb41ac32fbab381307a0f2debe75a59902d9`
  (`Fixed convert/resize mode in bximage.`, 2026-11-17 19:47:10 +0100); the
  baseline search compared every candidate commit of 13-19 Nov 2026.  The
  series totals were re-measured on 2026-12-14.
* The shallow-rescan measurement was taken on 2026-12-08 on the Windows host,
  with hosted `rig` run `47980022017` (`bootmenu-gpt` green with both swap
  arms) on the shallow rescan of commit `cef8a60`; the deep-rescan measurement
  is also from 2026-12-08 on the Windows host.  The VGA BAR move was observed
  at tick 85,422,258,804 in `rig` run `48081617616`'s `bochs.log`.
* The ICH7 reader measurements were taken on 2026-12-08 and the twelve-patch
  build ended on 2026-12-09; the acceptance run is from 2026-12-09.
* The timing hazard was found with the first version, which instantiated the
  device on every 440FX machine: `rig` run `48162532358`'s `swap-forward` step
  met the OHCI bulk transfer in flight and the job went red.
* The register contract was first checked against the C side at commit
  `ef22a6d`, which used opcode slot 2, left `SPIC.DS` clear and wrote a
  `0x03 + address` pre-op header into `SPID`; patch 0009's model accepted that
  sequence, so the round-trip arm passed before the reader was corrected
  against `flashrom/ichspi.c:ich7_run_opcode()`.
* The nineteen-patch totals apply to
  `8012eb41ac32fbab381307a0f2debe75a59902d9`; the baseline hash is the one
  verified by `git apply`.  The SVM measurement is from 2026-12-09
  (`turion64_tyler`, 2 CPUs, OVMF rig); the NVMe rig measurement is from
  2026-12-12; the Merom-arm evidence is local (2026-12-08).
* The local MSVC x64 Release build of baseline + all seventeen patches dates
  from 2026-12-09.
* An earlier fourteen-patch build of the same tree was 2,646,016 bytes.
* Linux/CI history: `bochs/bochs` was 14,710,920 bytes in run `47966385377`
  with the then-five-patch series, SHA256
  `01c2c727fe287581bc6678003f5ede98c45da60afec1078b10840d76e583aeec` (the
  preceding run's binary was
  `8c4a9e6e67c5e56a4d402ee25b2a60af066d75f930372c0fc2a92e1ebf1d7fee`).  The
  series has since grown to seventeen patches: 0006 adds one CPUDB translation
  unit, 0007 the USB swap command and medium replacement, 0008 the VGA adapter
  accessors, 0009 the ICH7 SPI controller, 0010 the AMD SB and nVidia MCP
  controllers, 0011 the SVM HSAVE/intercept fidelity, 0012 the FEATURE_CONTROL
  POST model, 0013 the CMOS/NVRAM persistence model, 0014 the `usbswap` idle
  queue, 0015 the ACPI 32-bit PCI window and 0016 the SVM IOPM timing.  The
  4.4 s controller compile and the startup check were measured in run
  `47965856322`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-14 | 0b7393b | hw/bochs: patch 0018 - the virtio-gpu 2D device (viogpudo binding + D3/S3) |
| 2026-12-12 | dd646ee | docs: repair the section-sign mojibake the bochs-nvme merge reintroduced |
| 2026-12-12 | 4e423c3 | hw/bochs: state the 17-patch totals in the verification paragraph |
| 2026-12-12 | c9b6aca | hw/bochs: add a simple NVMe controller (patch 0017) and prove the DUET driver |
| 2026-12-12 | 5c13dad | ci(rig): drive the installer's write path and the menu's USB keyboard |
| 2026-12-09 | c126c0b | feat(svm): phase 5b - the IOPM at every CPL, the I/O exit proved, and the next blocker |
| 2026-12-09 | a555ded | fix(ci): the ACPI PCI window, so the Linux console reaches the capture |
| 2026-12-09 | 243ddec | docs: record the measured CI result and correct the Linux arm status |
| 2026-12-09 | 071d015 | fix(ci,docs): usbswap idle queue, wiki republish, capabilities refresh |
| 2026-12-09 | 72422a1 | feat(vtx): reach the menu with the ICH7 SPI controller and drive the enable flow |
| 2026-12-09 | 51696bd | feat(bootmenu,driver): self-enable virtualization, and the verified NVRAM fallback |
| 2026-12-09 | d03e50b | feat(bios): AMD SB and nVidia MCP SPI read backends, and Bochs models |
| 2026-12-09 | 6e667c3 | bochs: patch 0010 - SVM harness fidelity (HSAVE page, VMRUN intercept) |
| 2026-12-08 | 600b3b1 | feat(bochs): run the unmodified VtxReadRom ladder against the ICH7 SPI model |
| 2026-12-08 | 7cbf146 | fix(bochs): make the ICH7 SPI controller opt-in (BX_ICH7_SPI=1) |
| 2026-12-08 | 2719d22 | feat(bochs): ICH7 SPI flash controller, and the rung-1 readback arm that proves it - superseded the "cannot be validated in emulation" statements in docs/ROM_SELF_ANALYSIS.md §6, docs/VTX_ROM_ANALYSER.md and hw/bios/vtx_rom_read.h |
| 2026-12-08 | 95a8778 | fix(bochs): the framebuffer capture reads the adapter, and a flat frame fails by name |
| 2026-12-08 | 914ea23 | docs: record the deep-rescan measurement, both mechanisms and the honest scope |
| 2026-12-08 | 6adead6 | docs(bochs): the apply section counts seven patches, not six |
| 2026-12-08 | a68d72e | test(bochs): add a Merom model and boot the driver on it |
| 2026-12-08 | cef8a60 | feat(bochs): usbswap debugger command; measure the boot menu's rescan |
| 2026-12-07 | 29b06ba | docs(ci): record the green USB arm and the Bochs measurements |
| 2026-12-07 | 87cb281 | ci(bochs): build USB models into the Linux rig and un-skip the USB arm |
| 2026-12-07 | 3916ccb | docs(ci): record the green Linux rig run and its numbers |
| 2026-12-06 | d6d1edb | docs(ci): record the Linux rig, the portable channel and the ABI rule |
| 2026-12-06 | 3489272 | hw: recover the Bochs source modifications as a five-patch series |
| 2026-12-06 | c7b0d35 | hw/bochs: add USB-enabled Bochs config, project files and prebuilt binary |
