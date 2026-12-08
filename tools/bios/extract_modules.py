#!/usr/bin/env python3
"""Carve the ROM into its recoverable modules and write a manifest."""
import os, json, struct, hashlib

from rompath import ROM  # noqa: E402  (see rompath.py)
OUT = os.environ.get("BIOS_MODULES",
                      os.path.join(os.path.dirname(os.path.abspath(__file__)), "modules"))
d = open(ROM,'rb').read()
os.makedirs(OUT, exist_ok=True)

def wr(name, off, size, note):
    blob = d[off:off+size]
    p = os.path.join(OUT, name)
    open(p,'wb').write(blob)
    return {'file': name, 'rom_offset': '0x%06X' % off, 'size': size,
            'size_hex': '0x%X' % size, 'sha256': hashlib.sha256(blob).hexdigest().upper()[:32],
            'note': note}

man = []
man.append(wr('00_asus_header.bin', 0x00000, 0x0C0,
   'ASUS/AMI ROM header: "ASUSTEK", dword 0x0001067A (Penryn CPUID) at +0x3C and +0x84, '
   'BCD date 0x09282010 at +0x38 / 0x20100928 at +0x74'))
man.append(wr('01_capsule.raw', 0x000C0, 0x7E751-0x000C0,
   'High-entropy container (H=7.818 first 128K, H=7.995 rest). NOT decompressed. '
   'Presumed to hold the compressed AMIBIOS8 module set (setup, POST, ACPI, ...).'))
man.append(wr('02_blob_B8000.bin', 0xB8000, 0x8000,
   '32 KiB high-entropy blob appended to the 0xB0000 bank (H=7.9483). Not decompressed.'))
man.append(wr('03_cpu16_module.bin', 0xB0000, 0x8000,
   '16-bit real/unreal-mode module: header at +0, entry at +0x60, PM far-thunk +0x82..+0x88, '
   'E9 rel16 service table at +0x100 (44 entries). Contains the complete early CPU MSR init '
   '(MTRR, APIC_BASE, MISC_ENABLE, PERFMON, thermal). No MSR 0x3A.'))
man.append(wr('04_blob_C0000.bin', 0xC0000, 0x1000,
   '4 KiB high-entropy blob before the PE module. Not decompressed.'))
man.append(wr('05_pe_module.bin', 0xC1000, 0x8900,
   'PE32 module. MZ, e_lfanew=0xB8 -> PE at +0xB8; Machine 0x014C, 2 sections, '
   'ImageBase 0, SizeOfImage 0x8900, .text RVA 0x200/0x6AE0, .data RVA 0x6CE0/0x1C20. '
   'Followed by 0x2000 bytes of 0xFF.'))
man.append(wr('06_oem_id_block.bin', 0xCB900, 0xCFFFF-0xCB900,
   'AMI/OEM identification block: "$ASUSAMI$", "P5G41T-M-LX", "1101", '
   '"06/08/2012-10:18:22", "Eaglelake", "ASUS", "rombuild420" at 0xCC0D0..; '
   '"AMIBIOSC" at 0xCFFEA'))
man.append(wr('07_amiebblk_module.bin', 0xE0000, 0x892C,
   '"AMIEBBLK" name[8] + 0x2C-byte AMI header, then a BYTE-IDENTICAL copy of '
   '05_pe_module.bin (0x8900 bytes) at 0xE002C. Ends exactly at 0xE892C; 0xFF follows.'))
man.append(wr('08_bootblock_F.bin', 0xF0000, 0x10000,
   'Boot block (64 KiB): ROM-ID "P5G41TM ROM" at +0x40, service jump table at +0x70 '
   '(49 E9 rel16 entries), "AMIBIOSC" at +0x39C, AMIBIOSC scanner at +0x3B4, '
   '16-bit code, compressed blob 0xF7000..0xFBFFF, "$IIS$BTS"/"A1527000" at +0xFFD6'))
man.append(wr('09_blob_F7000.bin', 0xF7000, 0x5000,
   '20 KiB high-entropy blob inside the boot block (H=7.9910). Not decompressed.'))
man.append(wr('10_reset_tail.bin', 0xFF000, 0x1000,
   'Reset vector at +0xFF0: EA AA FF 00 F0  (jmp F000:FFAA); date "06/08/12" at +0xFF5; '
   'bytes 00 FC 00; far-jump thunk E9 C3 00 at 0xFFFAA'))

json.dump({'rom': 'P5G41T-M-LX-ASUS-1101.ROM',
           'rom_size': len(d),
           'rom_sha256': hashlib.sha256(d).hexdigest().upper(),
           'modules': man}, open(os.path.join(OUT,'manifest.json'),'w'), indent=2)

for m in man:
    print("  %-26s %s  %8d  %s" % (m['file'], m['rom_offset'], m['size'], m['note'][:60]))
print("\nwrote %s and manifest.json" % OUT)
