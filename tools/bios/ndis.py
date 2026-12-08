#!/usr/bin/env python3
"""dis.py START LEN [bits] [origin]  -> ndisasm listing of ROM slice.
   origin defaults to START (linear file offset == segment:offset*16 view)."""
import sys, os, subprocess, tempfile
from rompath import ROM  # noqa: E402  (see rompath.py)
NDIS = os.environ.get("NDISASM", os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))),
                       "tools", "nasm-3.02", "ndisasm.exe"))
d = open(ROM,'rb').read()

start = int(sys.argv[1], 0)
ln    = int(sys.argv[2], 0)
bits  = sys.argv[3] if len(sys.argv)>3 else '16'
orig  = int(sys.argv[4],0) if len(sys.argv)>4 else start

slice_ = d[start:start+ln]
tmp = os.path.join(tempfile.gettempdir(), "slice.bin")
open(tmp,'wb').write(slice_)
r = subprocess.run([NDIS,'-b',bits,'-o','0x%X'%orig,tmp], capture_output=True, text=True)
sys.stdout.write(r.stdout)
if r.stderr.strip(): sys.stderr.write(r.stderr)
