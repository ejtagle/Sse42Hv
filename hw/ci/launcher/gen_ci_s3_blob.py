"""Assemble CiS3Resume.nasm and emit CiS3Blob.h (the same generated-header
pattern as hw/svm/gen_ap_park_blob.py): the launcher embeds the blob as const
bytes, so the rig firmware cannot depend on a file that is not in the repo.

Usage:  python gen_ci_s3_blob.py [--nasm <path to nasm.exe>]
"""
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
NASM = pathlib.Path(
    r"C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\tools\nasm-3.02\nasm.exe")
if "--nasm" in sys.argv:
    NASM = pathlib.Path(sys.argv[sys.argv.index("--nasm") + 1])

src = HERE / "CiS3Resume.nasm"
bin_path = HERE / "CiS3Resume.bin"
subprocess.run([str(NASM), "-f", "bin", "-o", str(bin_path), str(src)], check=True)
blob = bin_path.read_bytes()
if len(blob) != 0x1F0:
    raise SystemExit(f"unexpected blob size {len(blob):#x} (expected 0x1F0)")

lines = []
lines.append("/** @file")
lines.append("  GENERATED - do not edit.  Source: CiS3Resume.nasm")
lines.append("  Generator: gen_ci_s3_blob.py (NASM 3.02, -f bin, org 0).")
lines.append("")
lines.append("  The launcher's real-mode S3 resume path: copied to a reserved page")
lines.append("  below 1 MiB, published as the guest's own FACS waking vector, and")
lines.append("  entered by the hypervisor after the S3 reset.")
lines.append("**/")
lines.append("")
lines.append("#ifndef __CI_S3_BLOB_H__")
lines.append("#define __CI_S3_BLOB_H__")
lines.append("")
lines.append("STATIC CONST UINT8  mCiS3ResumeBlob[] = {")
for off in range(0, len(blob), 12):
    chunk = blob[off:off + 12]
    lines.append("  " + " ".join(f"0x{b:02X}," for b in chunk) +
                 f"   // 0x{off:03X}")
lines.append("};")
lines.append("")
lines.append("#define CI_S3_RESUME_BLOB_SIZE  (sizeof (mCiS3ResumeBlob))")
lines.append("#define CI_S3_RESUME_MAGIC_OFF  0x1F0")
lines.append("#define CI_S3_RESUME_MAGIC      0x334E4753u   // 'S','3','G','N'")
lines.append("")
lines.append("#endif // __CI_S3_BLOB_H__")
(HERE / "CiS3Blob.h").write_text("\n".join(lines) + "\n", encoding="utf-8")
bin_path.unlink()
print(f"blob {len(blob):,} bytes -> CiS3Blob.h")
