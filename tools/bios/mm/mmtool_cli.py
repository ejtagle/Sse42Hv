#!/usr/bin/env python3
"""Run MMTool 3.26 with a hard timeout and full stdio capture.

MMTool.EXE is a GUI-subsystem PE (Subsystem=2) but it uses the inherited
std handles when it is given a command line, so stdout/stderr redirect fine.
When it is given no usable argument it dereferences NULL and dies with
STATUS_ACCESS_VIOLATION (0xC0000005) -- see logs/01_noargs.

Usage:
  python mmtool_cli.py --tag NAME [--timeout 12] [--keys "1,2,3,ESC"] -- <args...>

  --keys : comma separated characters to feed on stdin, one every 400 ms.
           ESC is written as the literal token ESC (0x1b).
           "WAIT" inserts a 1.2 s pause instead of a keystroke.

Writes  logs/<tag>.stdout.txt / logs/<tag>.stderr.txt / logs/<tag>.meta.json
and prints a one-screen summary.
"""
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
LOG = os.path.join(HERE, "logs")
EXE = os.environ.get("MMTOOL326", r"C:\bios\tt\MMTOOL326.exe")

KEYS = {"ESC": b"\x1b", "ENTER": b"\r", "SPACE": b" "}


def main(argv):
    tag = None
    timeout = 12.0
    keys = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--tag":
            tag = argv[i + 1]; i += 2
        elif a == "--timeout":
            timeout = float(argv[i + 1]); i += 2
        elif a == "--keys":
            keys = argv[i + 1].split(","); i += 2
        elif a == "--":
            i += 1; break
        else:
            break
    args = argv[i:]
    if tag is None:
        print("--tag is required"); return 2
    os.makedirs(LOG, exist_ok=True)

    t0 = time.time()
    p = subprocess.Popen([EXE] + args, cwd=HERE,
                         stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE)
    # feed the scripted keys while the process runs
    for k in keys:
        time.sleep(0.45)
        if k == "WAIT":
            time.sleep(1.2)
            continue
        try:
            p.stdin.write(KEYS.get(k, k.encode()))
            p.stdin.flush()
        except Exception:
            break
    killed = False
    try:
        out, err = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        p.kill()
        out, err = p.communicate()
        killed = True
    elapsed = time.time() - t0

    rc = p.returncode
    rc_hex = "0x%08X" % (rc & 0xFFFFFFFF) if rc is not None and rc < 0 else str(rc)
    outp = os.path.join(LOG, tag + ".stdout.txt")
    errp = os.path.join(LOG, tag + ".stderr.txt")
    open(outp, "wb").write(out)
    open(errp, "wb").write(err)
    meta = {
        "tag": tag, "exe": EXE, "args": args, "keys": keys,
        "timeout_s": timeout, "elapsed_s": round(elapsed, 2),
        "killed_on_timeout": killed, "returncode": rc, "returncode_hex": rc_hex,
        "stdout_bytes": len(out), "stderr_bytes": len(err),
        "stdout_file": outp, "stderr_file": errp,
    }
    json.dump(meta, open(os.path.join(LOG, tag + ".meta.json"), "w"), indent=2)

    print("== %s ==" % tag)
    print("   argv        : %s" % json.dumps([EXE] + args))
    print("   exit        : %s   killed_on_timeout=%s   elapsed=%.2fs" % (rc_hex, killed, elapsed))
    print("   stdout      : %d B -> %s" % (len(out), outp))
    print("   stderr      : %d B -> %s" % (len(err), errp))
    if out:
        print("   --- stdout ---")
        sys.stdout.write(out.decode("latin1"))
        if not out.endswith(b"\n"):
            print()
    if err:
        print("   --- stderr ---")
        sys.stdout.write(err.decode("latin1"))
        if not err.endswith(b"\n"):
            print()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
