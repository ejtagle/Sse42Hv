"""Convert a binary file into a C array header."""
import sys

src, dst, name = sys.argv[1], sys.argv[2], sys.argv[3]
data = open(src, "rb").read()
lines = [f"// generated from {src} ({len(data):,} bytes)", f"static const unsigned char {name}[] = {{"]
for i in range(0, len(data), 16):
    chunk = data[i:i + 16]
    lines.append("  " + ", ".join(f"0x{b:02X}" for b in chunk) + ",")
lines.append("};")
lines.append(f"static const unsigned long {name}_size = {len(data)}UL;")
open(dst, "w", newline="\n").write("\n".join(lines) + "\n")
print(f"wrote {dst}: {len(data):,} bytes -> {name}[{len(data)}]")
