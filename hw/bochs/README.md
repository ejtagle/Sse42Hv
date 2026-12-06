# Bochs 3.1 with UHCI/EHCI/OHCI USB - prebuilt binary and recipe

The DUET+CSM image needs a Bochs build that exposes USB host controllers
(`usb_uhci`, `usb_ohci`, `usb_ehci`) so the USB legacy-emulation path can be
tested. A stock Bochs build on this host did not have them enabled, so the
`work\duet\bochs_usb` tree was configured and built by hand with MSVC 2019.

## What is committed, what is not

| item | size | here? |
|---|---|---|
| `bochs-3.1-usb-uhci-ehci-ohci.exe` | 2,621,440 B (2.5 MiB) | **yes** - exact build, hard to reproduce |
| `config.h` (generated, used for that build) | 28,865 B | **yes** |
| `config.h.in` (upstream template) | 27,953 B | **yes** - base for the diff |
| `config-usb.diff` (config.h.in -> config.h) | 4,652 B | **yes** |
| `bxversion.h` (version stamp of the build) | 372 B | **yes** |
| `vs2019\*.vcxproj`, `bochs.sln` | ~300 KB | **yes** - MSVC project files |
| full `work\duet\bochs_usb` source tree | 110 MB, 2,121 files | no - source + `obj-release` build output |
| `bochs_usb_build.log` | 518 KB | no - build log, reproducible |

Bochs is LGPL-2.1-or-later; the binary is redistributed under that licence. The
source tree is a **3.1.devel snapshot** (see `bxversion.h`: "Bochs x86 Emulator
3.1.devel (local MSVC build)", timestamp 2026-11-21). The exact upstream
snapshot archive was not kept, and the tree also contains local VMX/APIC
diagnostic edits that predate the USB work - so this is *not* a pristine
upstream tree. The committed `config.h`, project files, version stamp and
binary are the reproducible part; the diagnostic source edits are not
reconstructed here. See "Ambiguity" in the top-level `MANIFEST.md`.

## Deliberate configuration

`config-usb.diff` is a semantic diff (line endings normalised) of the generated
`config.h` against the upstream `config.h.in`. The deliberate settings are:

```
#define BX_USE_USB_UHCI_SMF 1
#define BX_USE_USB_OHCI_SMF 1
#define BX_USE_USB_EHCI_SMF 1
#define BX_USE_USB_XHCI_SMF 1     /* compile the xHCI code; runtime support OFF */
#define BX_SUPPORT_PCI      1     /* USB controllers sit on PCI */
#define BX_SUPPORT_USB_UHCI 1
#define BX_SUPPORT_USB_OHCI 1
#define BX_SUPPORT_USB_EHCI 1
#define BX_SUPPORT_USB_XHCI 0
#define BX_SUPPORT_SMP      1     /* the rigs need 2 vCPUs */
#define BX_SUPPORT_CLGD54XX 1     /* the DUET/Clover VGA path */
```

The generated config also enables the debugger (`BX_DEBUGGER 1`), disables the
GUI (`BX_WITH_NOGUI 1`), uses CPU level 6 / x86-64, and enables VMX
(`BX_SUPPORT_VMX 2`). Those were already part of the working rig configuration;
they are visible in the diff so the binary can be explained, not silently
changed.

## Rebuild recipe

1. Obtain a Bochs 3.1.devel source tree and put it at
   `work\duet\bochs_usb` (or any directory whose parent has the same layout as
   the original workspace). The `vs2019` project files use relative paths to
   the source tree; copy the committed `hw\bochs\vs2019\*` back into
   `bochs_usb\vs2019\`.
2. Replace the generated `config.h` with the committed `hw\bochs\config.h`.
   `config-usb.diff` can be used to review the change against `config.h.in`;
   the full `config.h` is authoritative.
3. Open `vs2019\bochs.sln` with Visual Studio 2019 (v142 toolset), select
   `x64` + `Release`, and build the `bochs` project. (`bxhub` is known to fail
   to link on this host with unresolved `vnet_server_c` symbols; it is not
   needed. The main `bochs` target builds.)
4. The executable lands in `obj-release\bochs.exe`. Copy it to
   `hw\bochs\bochs-3.1-usb-uhci-ehci-ohci.exe`.

The prebuilt binary was produced on 2026-12-05 and is 2,621,440 bytes:

```
SHA256  2F03B8D8C2885265C36FAC9967972CB4986B09E8E75029DC42C79662C41E5321
```

`vs2019\build_usb.log` / `build_usb2.log` in the source tree record the exact
MSBuild invocation and warnings. They are not committed.

## Using it

The rig configuration is `tools\bochstest\sse42hv.bochsrc`. The USB probe
runner is `hw\duet\scripts\run_usbdiag.ps1` (it embeds the `usb_uhci` /
`usb_ehci` device lines and a raw disk image). The DUET/CSM image itself was
validated in `work\duet\probe_csm` and `out\Sse42Hv_DUET_csm_final.img`.
