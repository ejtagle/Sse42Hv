"""Assemble the launcher's S3 resume blobs and emit their generated headers
(the same generated-header pattern as hw/svm/gen_ap_park_blob.py): the
launcher embeds the blob as const bytes, so the rig firmware cannot depend on a
file that is not in the repo.

Two blobs, one per ACPI FACS waking-vector form:
  CiS3Resume.nasm   -> CiS3Blob.h    (16-bit real mode: FIRMWARE_WAKING_VECTOR)
  CiS3Resume32.nasm -> CiS3Blob32.h  (32-bit protected mode, paging off:
                                      X_FIRMWARE_WAKING_VECTOR)

Both blobs run THREE suspend/resume cycles: each wake prints the R/V/M markers,
then the blob re-requests S3 from the page parameter block written by the
launcher (page+0x1F4 wake counter, page+0x1F8 PM1a_CNT port, page+0x1FC cycle
limit = 3) after wakes 1 and 2, and prints the literal S3-CYCLES-DONE after
wake 3.  The magic slot at page+0x1F0 is part of the same page layout.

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


def emit(src_name, header_name, guard, title, doc):
    src = HERE / src_name
    bin_path = HERE / src_name.replace(".nasm", ".bin")
    subprocess.run([str(NASM), "-f", "bin", "-o", str(bin_path), str(src)],
                   check=True)
    blob = bin_path.read_bytes()
    if len(blob) != 0x1F0:
        raise SystemExit(
            f"unexpected {src_name} size {len(blob):#x} (expected 0x1F0)")

    lines = []
    lines.append("/** @file")
    lines.append(f"  GENERATED - do not edit.  Source: {src_name}")
    lines.append("  Generator: gen_ci_s3_blob.py (NASM 3.02, -f bin, org 0).")
    lines.append("")
    for line in doc:
        lines.append("  " + line if line else "")
    lines.append("**/")
    lines.append("")
    lines.append(f"#ifndef {guard}")
    lines.append(f"#define {guard}")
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
    lines.append(f"#endif // {guard}")
    (HERE / header_name).write_text("\n".join(lines) + "\n", encoding="utf-8")
    bin_path.unlink()
    print(f"{src_name}: blob {len(blob):,} bytes -> {header_name}")


emit(
    "CiS3Resume.nasm", "CiS3Blob.h", "__CI_S3_BLOB_H__", "real mode",
    [
        "The launcher's real-mode S3 resume path: copied to a reserved page",
        "below 1 MiB, published as the guest's own FACS waking vector, and",
        "entered by the hypervisor after the S3 reset.  It prints R/V/M on",
        "every wake, re-requests S3 from the page parameter block (page+0x1F4",
        "counter, page+0x1F8 PM1a_CNT port, page+0x1FC limit) after wakes 1",
        "and 2, and prints the literal S3-CYCLES-DONE after wake 3.",
    ],
)

emit(
    "CiS3Resume32.nasm", "CiS3Blob32.h", "__CI_S3_BLOB32_H__", "protected mode",
    [
        "The launcher's 32-bit protected-mode S3 resume path (paging disabled),",
        "for an ACPI X_FIRMWARE_WAKING_VECTOR entry: copied to a reserved page",
        "below 1 MiB, published as the guest's own FACS waking vector, and",
        "entered by the firmware/hypervisor after the S3 reset.  It prints",
        "R/V/M on every wake, re-requests S3 from the page parameter block",
        "(page+0x1F4 counter, page+0x1F8 PM1a_CNT port, page+0x1FC limit)",
        "after wakes 1 and 2, and prints the literal S3-CYCLES-DONE after",
        "wake 3.",
    ],
)
