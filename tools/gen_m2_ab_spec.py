#!/usr/bin/env python3
"""Emit the JOB 2 A/B spec: 4 arms x N runs of the WinPE probe.

Arms (all on the same pristine media 55FD134B..., same KD-off config, same
900 s budget, same 1280x800x32 VGA capture):

  base   A1 off, A2 off   (pre-V32 interrupt pipeline + pre-V32 logging)
  a1     A1 on,  A2 off
  a2     A1 off, A2 on
  both   A1 on,  A2 on    (== the shipped v32 behaviour)

The arm -> container mapping is part of the spec so the evidence records which
binary each run actually loaded.
"""
import json
import sys

ARMS = [
    ("base", "lb_m2_win_base.bin"),
    ("a1",   "lb_m2_win_a1.bin"),
    ("a2",   "lb_m2_win_a2.bin"),
    ("both", "lb_m2_win_a1a2.bin"),
]

N = int(sys.argv[1]) if len(sys.argv) > 1 else 4
SECONDS = int(sys.argv[2]) if len(sys.argv) > 2 else 900

jobs = []
for arm, lb in ARMS:
    for i in range(1, N + 1):
        jobs.append({
            "mode": "WinPE",
            "tag": "m2%s%d" % (arm, i),
            "seconds": SECONDS,
            "baseConfig": "bc_w_run_shell3.txt",
            "master": "winpe_m2_pristine.img",
            "lb": lb,
            "efi": lb,
            "diskMode": "volatile",
            "frames": True,
            "kd": False,
        })

print(json.dumps(jobs, indent=2))
