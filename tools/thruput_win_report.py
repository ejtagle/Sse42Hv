#!/usr/bin/env python3
"""Extract the guest-side markers from a Windows WinPE run.

Three independent guest-side facts, so a contended wall clock cannot be
mistaken for throughput:

  * exit accounting:   [Sse42Hv] exit-summary why=<phase> total=N r3=.. sampled0=..
  * workload counter:  [Sse42Hv] rip-sample#<N> ... (the emulated-SSE4.2 count)
  * guest emulated clock: the LAST tick stamp in the Bochs log divided by the
    configured IPS (bc_*.txt `ips=`).  Bochs's tick counter advances with
    emulated instructions, so this is the guest's own clock, comparable across
    arms even when the wall clock is contended.

Usage:
  python tools/thruput_win_report.py <tag> [<tag> ...] --root <workspace>
"""
import argparse
import glob
import os
import re
import sys


def find(root, tag, pattern):
    hits = glob.glob(os.path.join(root, "symbols", "kd", tag, pattern))
    return hits[0] if hits else None


def parse_com2(path):
    out = {
        "exit_summary": {},     # why -> full line
        "rip_sample_max": 0,
        "rip_sample_hot": [],
        "sipi_lines": [],
        "triple": [],
        "shell_marker": None,
    }
    if not path:
        return out
    with open(path, "r", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            m = re.search(r"exit-summary why=(\S+) total=(\d+)", line)
            if m:
                out["exit_summary"][m.group(1)] = (int(m.group(2)), line)
            m = re.search(r"rip-sample#(\d+) ", line)
            if m:
                out["rip_sample_max"] = max(out["rip_sample_max"], int(m.group(1)))
            if "rip-sample#" in line and "hits=" in line:
                m = re.search(r"rip=(\S+) hits=(\d+)", line)
                if m:
                    out["rip_sample_hot"].append((int(m.group(2)), m.group(1)))
            if "SIPI vec=" in line:
                out["sipi_lines"].append(line)
            if "TRIPLE FAULT" in line or "triple fault" in line:
                out["triple"].append(line)
            if "X:\\Windows\\System32" in line:
                out["shell_marker"] = line
    out["rip_sample_hot"].sort(reverse=True)
    return out


def last_tick(bochs_log):
    if not bochs_log:
        return None
    tick = None
    with open(bochs_log, "r", errors="replace") as f:
        for line in f:
            m = re.match(r"^(\d+)", line)
            if m:
                tick = int(m.group(1))
    return tick


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("tags", nargs="+")
    ap.add_argument("--root", default=None)
    ap.add_argument("--ips", type=float, default=400e6)
    args = ap.parse_args()

    root = args.root or os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
    for tag in args.tags:
        com2 = find(root, tag, "com2_*.out")
        blog = find(root, tag, "bochs_*.log")
        res = find(root, tag, "RESULT.json")
        info = parse_com2(com2)
        tick = last_tick(blog)
        print(f"=== {tag} ===")
        print(f"  com2     : {com2}")
        print(f"  bochslog : {blog}")
        if tick:
            print(f"  guest_emulated_s = {tick / args.ips:.1f}   (last tick {tick})")
        for why, (total, line) in sorted(info["exit_summary"].items()):
            print(f"  exit-summary {why}: total={total}")
            print(f"      {line.strip()}")
        if info["rip_sample_max"]:
            print(f"  rip-sample max: {info['rip_sample_max']:,}")
            for hits, rip in info["rip_sample_hot"][:4]:
                print(f"      hot rip={rip} hits={hits:,}")
        print(f"  SIPI lines: {len(info['sipi_lines'])}")
        for line in info["sipi_lines"][:4]:
            print(f"      {line.strip()[:150]}")
        if info["triple"]:
            print(f"  !! triple-fault lines: {len(info['triple'])}")
            for line in info["triple"][:2]:
                print(f"      {line.strip()[:150]}")
        if res and os.path.exists(res):
            try:
                import json
                with open(res) as f:
                    r = json.load(f)
                keys = ("exit_code", "wall_s", "stop_reason", "guest_uptime_s")
                flat = {k: r.get(k) for k in keys if k in r}
                print(f"  RESULT   : {flat}")
            except Exception as exc:      # noqa: BLE001 - diagnostic tool
                print(f"  RESULT   : unreadable ({exc})")
        print()


if __name__ == "__main__":
    main()
