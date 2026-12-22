# tools/icr-readback - the ICR-as-VV probes

Two boot images for the local Bochs, no EDK II build:

| file | what it proves |
|---|---|
| `boot.asm` + `icrtest2.asm` | the ICR at `0xFEE00300` reads back the last-written vector/mode (every delivery mode), the value persists until overwritten, the AP's own ICR is a different register |
| `boot.asm` + `svmtest.asm` | the full chain: parked AP takes `#VMEXIT(INIT)` 0x063, the BSP's ICR yields the STARTUP `VV`, the AP `VMRUN`s at `VV << 12`, the guest executes `mov ax,0xBEEF; hlt` (exit 0x078) |

Both print on Bochs port `0xE9`, so the run needs `port_e9_hack: enabled=1`;
they quit through port `0x8900`.  The evidence is in
`docs/SVM_ICR_READBACK.md` and `docs/logs/icr-*.txt`.

## Build and run

```powershell
$d = 'G:\icr-readback'          # any scratch drive with room
copy <repo>\tools\nasm-3.02\nasm.exe $d\nasm\nasm.exe
& $d\nasm\nasm.exe -f bin -o $d\img\boot.bin   <repo>\tools\icr-readback\boot.asm
& $d\nasm\nasm.exe -f bin -o $d\img\stage2.bin <repo>\tools\icr-readback\icrtest2.asm
.\build-image.ps1 -Boot $d\img\boot.bin -Stage2 $d\img\stage2.bin -Out $d\img\icrtest.img
.\run.ps1 -Bochs <bochs.exe> -Image $d\img\icrtest.img -Out $d\run
```

The SVM chain needs a Bochs built with `BX_SUPPORT_SVM 1`:
`.\build-svm.ps1` copies the patched tree to scratch, flips the switch and
builds `bochs-svm.exe` (MSVC 2019, x64 Release).  Then:

```powershell
& $d\nasm\nasm.exe -f bin -o $d\img\svmtest.bin <repo>\tools\icr-readback\svmtest.asm
.\build-image.ps1 -Boot $d\img\boot.bin -Stage2 $d\img\svmtest.bin -Out $d\img\svmtest.img
.\run.ps1 -Bochs $d\bochs-svm\bochs-svm.exe -Image $d\img\svmtest.img -Out $d\run
```

The `run.ps1` result is `<Out>\stdout.txt` (the guest's port-0xE9 text) plus
`<Out>\bochs.log`.

## Harness note

Upstream Bochs rejects a VMCB whose VMRUN-intercept bit is clear.  The SVM
test sets that bit (the guest never executes VMRUN, so the intercept is
inert); the project's patched tree removes the check.  No Bochs source is
patched by this directory - the build script only flips `BX_SUPPORT_SVM`.

## Document history

| Date | Revision | What changed |
|---|---|---|
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-12 | 7b01247 | docs: re-derive the KAT counts and clear the queued defect list |
| 2026-12-10 | 48084e0 | svm: capture VV from the sender's ICR on a PAUSE/RDTSC clock, start the parked AP at VV<<12 |
| 2026-12-10 | c480aa7 | svm: the sender's ICR as a VV source - read-back, race window, end-to-end chain |
