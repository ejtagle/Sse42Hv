"""AMIBIOS8 ("AMI95") module set: the ABC header and the part chain.

Reverse-engineered from coreboot/bios_extract ``src/ami.c`` (Luc Verhaegen,
Anthony Borisow) and verified against this ROM; see docs/ASUS_AMI_MSR3A_VTX_TRACE.md
§14.

An AMIBIOS8 image carries a small "ABC" header:

    +0x00  char[8]  "AMIBIOSC"
    +0x08  char[4]  version, e.g. "0800"
    +0x0C  u16      CRC length
    +0x0E  u32      CRC32
    +0x12  u16      BeginLo   \\
    +0x14  u16      BeginHi   /  first part as a real-mode seg:off pointer

and the modules ("parts") form a singly linked list backwards through the image.
Each part starts with a 20-byte (0x14) header:

    +0x00  u16  PrePartLo   \\  previous part, seg:off (16-byte paragraphs);
    +0x02  u16  PrePartHi   /  0xFFFF in either half marks the last part
    +0x04  u16  CSize          header length / size for uncompressed parts
    +0x06  u8   PartID         AMI95 module id (04 = Setup Client, 11 = P6
                              Microcode, 1B = SLAB, 20 = PCI AddOn ROM, ...)
    +0x07  u8   IsComprs       0x80 = *not* compressed; 0x00 = LH5 compressed
    +0x08  u32  RealCS         load address, or PCI vendor/device, or language id
    +0x0C  u32  ROMSize        payload length in the image (packed length)
    +0x10  u32  ExpSize        length after decompression
    +0x14  ...  payload        LH5 stream when compressed, else raw bytes

Note the inverted flag: ``IsComprs & 0x80`` means STORED.  Parts 0x40 and 0x60
(AMD CIM-X north/south bridge binaries) are always stored whatever the flag says.
"""
import struct

PART_NAMES = {
    0x00: "POST", 0x01: "Setup Server", 0x02: "RunTime", 0x03: "DIM",
    0x04: "Setup Client", 0x05: "Remote Server", 0x06: "DMI Data",
    0x07: "Green PC", 0x08: "Interface", 0x09: "MP", 0x0A: "Notebook",
    0x0B: "Int-10", 0x0C: "ROM-ID", 0x0D: "Int-13", 0x0E: "OEM Logo",
    0x0F: "ACPI Table", 0x10: "ACPI AML", 0x11: "P6 Microcode",
    0x12: "Configuration", 0x13: "DMI Code", 0x14: "System Health",
    0x15: "Memory Sizing", 0x16: "Memory Test", 0x17: "Debug",
    0x18: "ADM (Display MGR)", 0x19: "ADM Font", 0x1A: "Small Logo",
    0x1B: "SLAB", 0x1C: "BCP Info", 0x1D: "Dual Logo", 0x1E: "Intel OSB",
    0x20: "PCI AddOn ROM", 0x21: "Multilanguage", 0x22: "UserDefined",
    0x23: "ASCII Font", 0x24: "BIG5 Font", 0x25: "OEM Logo", 0x26: "Debugger",
    0x27: "Debugger Port", 0x28: "BMC Output", 0x29: "MBI File", 0x2A: "User ROM",
    0x2B: "PXE Code", 0x2C: "AMI Font", 0x2D: "Battery Refresh", 0x2E: "User ROM",
    0x2F: "Serial Redirection", 0x30: "Font Database", 0x31: "OEM Logo Data",
    0x32: "Graphic Logo Code", 0x33: "Graphic Logo Data", 0x34: "Action Logo Code",
    0x35: "Action Logo Data", 0x36: "Virus", 0x37: "Online Menu",
    0x38: "Lang1 as ROM", 0x39: "Lang2 as ROM", 0x3A: "Lang3 as ROM",
    0x40: "AMD CIM-X NB binary", 0x60: "AMD CIM-X SB binary", 0x70: "OSD Bitmaps",
    0x80: "Image Info", 0xAB: "CompuTrace backdoor",
    0xF0: "Asrock Backup Util or Windows SLIC", 0xF9: "Asrock AMD AHCI DLL",
    0xFA: "Asrock LOGO GIF", 0xFB: "Asrock LOGO JPG", 0xFC: "Asrock LOGO JPG",
    0xFD: "Asrock LOGO PCX - Instant boot",
}


def part_name(pid):
    return PART_NAMES.get(pid, "?")


class Part(object):
    __slots__ = ("index", "offset", "pre", "csize", "part_id", "is_comprs",
                 "real_cs", "rom_size", "exp_size")

    def __init__(self, index, offset, fields):
        (self.index, self.offset, self.pre, self.csize, self.part_id,
         self.is_comprs, self.real_cs, self.rom_size, self.exp_size) = \
            (index, offset) + fields

    @property
    def stored(self):
        """True when the payload is stored verbatim (flag bit 7 set, or a CIM-X part)."""
        if self.part_id in (0x40, 0x60):
            return True
        return bool(self.is_comprs & 0x80)

    @property
    def data_offset(self):
        """STORED parts carry a 12-byte header, compressed parts a 20-byte one."""
        return self.offset + (0x0C if self.stored else 0x14)

    def stored_size(self, image):
        """Size of a stored payload.  A CSize of 0x0000/0xFFFF means the real
        32-bit size sits in the 8-byte record immediately before the header."""
        if self.csize not in (0, 0xFFFF):
            return self.csize
        if self.offset >= 8:
            return struct.unpack_from("<I", image, self.offset - 8)[0]
        return 0

    def payload_size(self, image=None):
        if self.stored:
            return self.stored_size(image) if image is not None else self.csize
        return self.rom_size

    def payload(self, image):
        n = self.payload_size(image)
        return image[self.data_offset:self.data_offset + n]

    def name(self):
        return part_name(self.part_id)

    def __repr__(self):
        return ("<Part %02X %s @%06X pre=%04X:%04X stored=%s packed=%d exp=%d>"
                % (self.part_id, self.name(), self.offset, self.pre >> 16,
                   self.pre & 0xFFFF, self.stored, self.payload_size, self.exp_size))


def find_abc(image):
    """Return (offset, dict) for the 'AMIBIOSC' ABC header, or (None, None)."""
    start = 0
    while True:
        i = image.find(b"AMIBIOSC", start)
        if i < 0:
            return None, None
        start = i + 1
        if i + 0x18 > len(image):
            continue
        sig, version, crc_len, crc32, begin_lo, begin_hi = struct.unpack_from("<8s4sHIHH", image, i)
        if not (all(32 <= c < 127 for c in version) or version[:3] == b"AMI"):
            continue
        return i, {"version": version.decode("latin1").rstrip("\x00"),
                   "crc_len": crc_len, "crc32": crc32,
                   "begin_lo": begin_lo, "begin_hi": begin_hi}


def load_base(image, abc):
    """Where the image is mapped in the 1 MiB real-mode space.

    An AMI95 part link is a real-mode seg:off pointer into that space, not a
    file offset.  The image occupies the top of it: base = 0x100000 - size
    (0 for 1 MiB, 0x80000 for the 512 KiB G31/G41 builds).  The ABC header's
    own first link says whether this image's links are physical or already
    image-relative.  Same rule as hw/bios/vtx_rom_analyse.c AmiLoadBase.
    """
    size = len(image)
    if size > 0x100000:
        return 0
    base = 0x100000 - size
    first = (abc["begin_hi"] << 4) + abc["begin_lo"]
    if first < size:
        return 0
    if first >= base and first - base < size:
        return base
    return 0


def part_offset(lo, hi, image_len, base=0):
    """seg:off -> file offset.  1 MiB images use 16-byte paragraphs."""
    if image_len > 0x100000:
        return (hi << 16) + lo
    raw = (hi << 4) + lo
    if raw < base:
        return None
    raw -= base
    if raw >= image_len:
        return None
    return raw


def walk_parts(image, limit=0x80):
    """Follow the part chain from the ABC header.  Returns (abc_offset, abc, parts)."""
    abc_off, abc = find_abc(image)
    if abc is None:
        raise ValueError("no AMIBIOSC ABC header in the image")
    base = load_base(image, abc)
    offset = part_offset(abc["begin_lo"], abc["begin_hi"], len(image), base)
    parts = []
    seen = set()
    for index in range(limit):
        if offset is None or offset in seen or offset + 0x14 > len(image):
            break
        seen.add(offset)
        pre_lo, pre_hi, csize, pid, comp, real_cs, rom_size, exp_size = \
            struct.unpack_from("<HHHBBIII", image, offset)
        pre = pre_lo | (pre_hi << 16)
        part = Part(index, offset, (pre, csize, pid, comp, real_cs, rom_size, exp_size))
        parts.append(part)
        if pre_lo == 0xFFFF or pre_hi == 0xFFFF:
            break
        offset = part_offset(pre_lo, pre_hi, len(image), base)
    return abc_off, abc, parts
