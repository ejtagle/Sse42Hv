"""Generate out\\Sse42Hv_DUET_probe.txt from the duetfinal Bochs probe."""
import json
import os
import re

ROOT = r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
TAG = "duetfinal"
DIR = os.path.join(ROOT, r"work\duet\probe", TAG)
OUT = os.path.join(ROOT, r"out\Sse42Hv_DUET_probe.txt")

meta = json.load(open(os.path.join(DIR, "RESULT.json"), "r", encoding="latin-1"))
vga = open(os.path.join(DIR, "vga_%s.txt" % TAG), "r", encoding="latin-1").read()
com1 = open(os.path.join(DIR, "com1_%s.out" % TAG), "r", encoding="latin-1",
            errors="replace").read()
com2b = open(os.path.join(DIR, "com2_%s.out" % TAG), "rb").read()
com2 = com2b.decode("latin-1")

vga_lines = [ln.rstrip() for ln in vga.splitlines()[:30]]

com2_ours = [ln.rstrip("\r") for ln in com2.splitlines()
             if ln.startswith("Sse42Hv")]

idx = com2.find("Loading files...")
if idx >= 0:
    tail = com2[idx:]
    bar = tail.count("\x1b[22;03H")
    marker = ("found \"Loading files...\" at COM2 byte offset %d\n"
              "progress-bar writes after it: %d\n"
              "tail snippet: %s" % (idx, bar, tail[:260].replace("\n", " ")))
else:
    marker = "** \"Loading files...\" NOT FOUND **"

com1_keep = []
for ln in com1.splitlines():
    if ("Sse42Hv launcher:" in ln or
            "InstallProtocolInterface: 4E9F1A2C-7B33-4D08-9C55-AABBCCDDEEFF" in ln or
            re.search(r"Loading driver at .*bootmgfw\.efi", ln)):
        com1_keep.append(ln.strip())

text = """Sse42Hv_DUET.img - Bochs/SeaBIOS legacy-BIOS probe evidence
probe tag: {tag}   wall: {wall} s   stop: {stop}
image sha256: {imghash}
boot copy sha256 after the run: {diskhash}  (the boot itself writes the NV store;
the delivered file is rebuilt pristine and re-hashed after this probe)

=== VGA TEXT DUMP (0xB8000 as captured by the instrumented Bochs) ===
{vga}

=== COM2 (DUET ConOut terminal): launcher + driver + bootmgfw ===
{com2}

=== bootmgfw progress marker (Windows Boot Manager, after the driver) ===
{marker}

=== COM1 (DxeCore debug): load ordering ===
{com1}
""".format(
    tag=TAG,
    wall=meta["wall_s"],
    stop=meta["stop_reason"],
    imghash=meta["image_sha256"],
    diskhash=meta["disk_sha256"],
    vga="\n".join(vga_lines),
    com2="\n".join(com2_ours),
    marker=marker,
    com1="\n".join("  " + x for x in com1_keep),
)

with open(OUT, "w", encoding="ascii", newline="\r\n") as f:
    f.write(text)
print("wrote", OUT, len(text), "bytes")
