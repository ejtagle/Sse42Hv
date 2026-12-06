@echo -off
echo Sse42Hv: DUET shell up
map -r
fs0:
ls \EFI\BOOT
load \Sse42HvDxe.efi
echo Sse42Hv: driver load returned - starting bootmgfw
\EFI\Microsoft\Boot\bootmgfw.efi
echo Sse42Hv: bootmgfw returned
