# toolchain/ - every external tool the build needs, pinned

The repository builds with tools that are **not** in git (they are large
upstream source trees or binary distributions, excluded by `.gitignore`). This
file is the missing half of the build recipe: for each tool, the exact version,
where it lives on the build host, its hash, and whether we patch it.

Rule: **tools are never vendored here.** They are pinned by version + hash, and
the one local modification we needed is carried as a patch.

## Summary

| tool | version | host path | modified by us? | artifact SHA256 |
|---|---|---|---|---|
| ACPICA / IASL | `ACPI_CA_VERSION 0x20260930` (release 20260930) | `edkenv\acpica` (source) | **yes - 1 file** | `iasl.exe` `739C597B...A5DF9` |
| NASM | 3.02 (built 20260628) | `tools\nasm-3.02\nasm.exe`, source `edkenv\nasm` | no | `04EC2385...28F51` |
| Python (EDK2 BaseTools) | 2.7.18 (MSC v.1500, 64-bit) | `work\duet\py27` | no | `python.exe` `9856AEB5...7F43A4` |
| Perl (EDK2 build scripts) | Strawberry Perl 5.42.3.1-64bit | `tools\perl` | no | `perl.exe` `D4FA3A6E...473F42` |
| GNU m4 | 1.4.18 | `edkenv\gnu-m4` | no | - |
| flex | 2.6.16 | `edkenv\flex` | no | - |
| bison | 3.8.2 | `edkenv\bison` | no | - |
| MSVC / MSBuild | VS2019 BuildTools, MSVC 14.29.30133 | `C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools` | no | - |
| Bochs | 3.1.devel | see [`../bochs/README.md`](../bochs/README.md) | **yes - 40 files modified, 7 added** | `2F03B8D8...E5321` |

## How "pristine" was established

All seven source trees in the supplied baseline archive
`ttt.zip` (SHA256 `90EE8BB2FDEE2F8A97FD1DD3BB2A6F6E7DFF5019714B0880F4BCFDEA557D56C`)
were compared to the working copies with a full recursive SHA256 per relative
path:

| tree | baseline files | working files | content-different | only in baseline | only in working |
|---|---|---|---|---|---|
| `acpica` | 1988 | 1988 | **1** | 0 | 0 |
| `nasm` | 20173 | 20174 | **0** | 0 | 0 |
| `flex` | 384 | 384 | **0** | 0 | 0 |
| `bison` | 339 | 339 | **0** | 0 | 0 |
| `gnu-m4` | 2608 | 2608 | **0** | 0 | 0 |

So of the toolchain only **ACPICA** was modified. `nasm`, `flex`, `bison` and
`gnu-m4` are byte-identical to the supplied baselines - for those, pinning the
version and hash is all that is needed.

## ACPICA / IASL

* version: `source/include/acpixf.h` -> `#define ACPI_CA_VERSION 0x20260930`
  (ACPICA release 20260930)
* tree: `edkenv\acpica` (1988 files)
* patch: [`patches/0001-acpica-msvc-snprintf.patch`](patches/0001-acpica-msvc-snprintf.patch)

### What the patch fixes

`source/include/platform/acwin64.h` unconditionally maps `snprintf` to the
legacy MSVC `_snprintf`:

```c
#define snprintf        _snprintf
```

`_snprintf` does **not** NUL-terminate on truncation, and since MSVC 2015
(`_MSC_VER >= 1900`) the C runtime provides a conforming `snprintf`, so the
macro shadows it. ACPICA formats path and message strings through `snprintf`;
the IASL build then produces truncated or unterminated strings. The patch
guards the legacy mapping:

```c
#if _MSC_VER < 1900
#define snprintf        _snprintf
#endif
```

It is one hunk, three lines, and applies to a clean ACPICA 20260930 tree
(verified with `git -c core.autocrlf=false apply --check -p1`). The file is
CRLF in the upstream archive; the patch preserves that.

### Building iasl.exe

`tools/build_iasl.cmd` (already committed) is the recipe:

1. recompiles every `source/compiler/*.c`, `source/common/*.c`,
   `source/components/*.c` (minus the `dt*` disassembler-compiler modules) plus
   `source/os_specific/service_layers/oswinxf.c`;
2. defines `ACPI_ASL_COMPILER`, `ACPI_APPLICATION`, `WIN64`;
3. links `iasl.exe` and installs it as
   `edkenv\edk2\BaseTools\Bin\Win32\iasl.exe`.

Properties of the script worth knowing:

* it does **not** pin a version - it compiles whatever is in `edkenv\acpica`,
  which is why the version pin above matters;
* it lists sources by directory glob, not an explicit file list, so it adapts
  to ACPICA renames but silently changes content if upstream moves files;
* it must be run from a Visual Studio environment (`cl`/`link` on `PATH`);
  the resulting architecture follows that environment. The installed name is
  `Win32\` because that is the directory EDK2 looks in;
* it writes only into `edkenv\edk2`; the second copy used by the Clover build
  (`cloverbuild\edk2\BaseTools\Bin\Win32\iasl.exe`) has to be copied by hand.

Built artifact, identical in all three locations found on this host
(`edkenv\edk2\...\iasl.exe`, `cloverbuild\edk2\...\iasl.exe`,
`iasl_stage\iasl.exe`):

```
SHA256  739C597BCEE4563F18D13E73B2051BB661707713E6154CF5712A1B7EEF4A5DF9
size    1,035,776 bytes
```

### Is iasl needed for our build?

**Not for the hypervisor/DUET build; yes for Clover.**

* `DuetPkg` contains **0** `.asl` files, and no `INF`/`DSC`/`FDF` in our
  `Sse42HvDxe` or `DuetPkg` build inputs references `.asl`, `iasl` or
  `AslCompiler` - the EDK2 build never invokes it.
* The Clover tree carries 13 `.asl` files, so the Clover build does need
  `iasl.exe` in `BaseTools\Bin\Win32`.

In other words the ACPICA patch is required for **Clover's** ACPI tables, not
for the DUET path. It is worth keeping pinned anyway: it is the only patched
tool in the toolchain, and the failure mode (unterminated strings) is silent.

## NASM

* binary: `tools\nasm-3.02\nasm.exe`, version 3.02 (built 20260628)
  SHA256 `04EC2385879F7E1C45DBE76C4020970555DE48EEB97C23F59620EDE061328F51`
* `tools\nasm-3.02\ndisasm.exe`
  SHA256 `81F1DE14F5B2B4C443CC148897B6102FFF67202789EFCA82C5B6E1B8B9C81E17`
* source tree: `edkenv\nasm` (20173 files, **pristine**)
* used because EDK2 assembles X64 `.asm` sources with `nasm -f win64`
  (13 `.asm` in `DuetPkg`, 28 in `MdePkg`); it is resolved from `PATH`, so
  `tools\nasm-3.02` must be on it during the EDK2 build.

## Python 2.7

`work\duet\py27` - Python 2.7.18, `MSC v.1500 64 bit (AMD64)`.
SHA256 of `python.exe` `9856AEB5A4CFCD3E768AE183CBB330BFDCF1A2FE4C9634BB1A59BA53047F43A4`.
EDK2 `edk2-stable201808` BaseTools are Python 2 only; the build uses
`EDK_TOOLS_BIN=work\duet\bt32` (32-bit BaseTools binaries built against
`python27.dll`).

## Strawberry Perl

`tools\perl` - Strawberry Perl 5.42.3.1-64bit, `perl.exe`
SHA256 `D4FA3A6EBE78F5F60E185CF7D7809A7DD8C541739CA4A7BC8687C75548473F42`.
Used by the EDK2 build scripts (`build.exe` runs Perl helpers during FDF/FV
generation).

## GNU m4, flex, bison

`edkenv\gnu-m4` (1.4.18), `edkenv\flex` (2.6.16), `edkenv\bison` (3.8.2) -
all **byte-identical to the supplied baseline**. They are only needed to
regenerate ACPICA's lexer/parser from `source/compiler/*.l` / `*.y`
(`generate/` and the autotools path). Our MSVC build of `iasl` compiles the
pre-generated `aslcompilerlex.c` / `aslcompilerparse.c` and never invokes them,
so they are documented for completeness rather than required.

## Microsoft toolchain

* VS2019 BuildTools, MSVC 14.29.30133 (v142), MSBuild at
  `C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\MSBuild\Current\Bin\MSBuild.exe`
* Bochs: `msbuild vs2019\bochs.vcxproj /p:Configuration=Release /p:Platform=x64 /m`
* EDK2/DUET: `call vcvarsall.bat x86_amd64` then
  `build -p DuetPkg\DuetPkgX64.dsc -a X64 -t VS2015x86 -b DEBUG -n 8`
  (see `work\duet\build_duet.cmd`; the `VS2015x86` tag with the v142
  compiler is intentional and matches the committed build logs)

Both are installed software, not vendored trees, so they are pinned by version
only.

## Reproducing the toolchain

1. Unpack / obtain each upstream tree at the version in the summary table.
2. Apply `patches/0001-acpica-msvc-snprintf.patch` to the ACPICA tree.
3. Run `tools\build_iasl.cmd` from a VS environment and check that the result
   matches `739C597B...A5DF9`.
4. Put `tools\nasm-3.02` on `PATH`; point the EDK2 build at
   `work\duet\py27` and `work\duet\bt32`; Perl from `tools\perl`.

## History notes

* The Bochs baseline in the summary table is upstream commit `8012eb41a`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-06 | 3489272 | hw: recover the Bochs source modifications as a five-patch series |
