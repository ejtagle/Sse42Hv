#!/usr/bin/env python3
r"""Client-side test for the Bochs remote debugger channel.

This one client speaks to both implementations of the channel:

  * Windows: a named pipe, default ``\\.\pipe\bochsdbg``
  * POSIX:   a Unix domain socket, default ``/tmp/bochsdbg``

The protocol is byte-identical, which is the point of the port:

  * after accepting a connection the server writes ``<bochs:0> `` (10 bytes);
  * the client sends one command line (``r\n``);
  * the server writes the reply, then the next ``<bochs:N> `` prompt;
  * a client may disconnect after one command; the next connection is
    accepted and starts again at ``<bochs:0> ``.

Usage:
    python3 .github/scripts/dbg-channel-smoke.py --path /tmp/bochsdbg

Exit code 0 only if both the first controller and the reconnect controller
complete a command and see the expected prompt framing.
"""

import argparse
import os
import re
import socket
import sys
import time

PROMPT = re.compile(rb"<bochs:\d+> ")


def default_path():
    if os.name == "nt":
        return r"\\.\pipe\bochsdbg"
    return os.environ.get("BX_DBG_PIPE") or "/tmp/bochsdbg"


def open_channel(path, timeout=10.0):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        try:
            if os.name == "nt":
                return open(path, "r+b", buffering=0)
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.settimeout(timeout)
            sock.connect(path)
            return sock
        except OSError as exc:  # server not listening yet
            last = exc
            time.sleep(0.1)
    raise SystemExit("cannot connect to %s: %s" % (path, last))


def recv(f, n=1):
    return f.read(n) if os.name == "nt" else f.recv(n)


def send(f, data):
    if os.name == "nt":
        f.write(data)
        f.flush()
    else:
        f.sendall(data)


def read_until(f, marker, timeout=10.0):
    data = b""
    deadline = time.time() + timeout

    def seen():
        if hasattr(marker, "search"):
            return marker.search(data) is not None
        return marker in data

    while not seen():
        if time.time() > deadline:
            break
        chunk = recv(f)
        if not chunk:
            break
        data += chunk
    return data


def one_command(f, label, errors):
    prompt = read_until(f, b"<bochs:0> ")
    print("%s: first prompt  %r" % (label, prompt))
    if prompt != b"<bochs:0> ":
        errors.append("%s: first prompt is not the 10-byte '<bochs:0> '" % label)

    send(f, b"r\n")
    reply = read_until(f, PROMPT, timeout=10.0)
    match = PROMPT.search(reply)
    print("%s: reply %d bytes, next prompt %r"
          % (label, len(reply), match.group(0) if match else None))
    if match is None:
        errors.append("%s: reply did not end with a '<bochs:N> ' prompt" % label)
    if b"rax" not in reply.lower() and b"rip" not in reply.lower():
        errors.append("%s: reply is not the 'r' register dump" % label)
    return reply


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--path", default=default_path())
    args = parser.parse_args()

    print("channel: %s (%s)"
          % (args.path, "named pipe" if os.name == "nt" else "Unix socket"))
    errors = []

    first = open_channel(args.path)
    reject_commands = [b"n\n", b"r\n"]  # first controller sends "n" then "r"
    prompt = read_until(first, b"<bochs:0> ")
    print("controller 1: first prompt %r" % prompt)
    if prompt != b"<bochs:0> ":
        errors.append("controller 1: first prompt is not '<bochs:0> '")
    send(first, b"n\n")
    # "n" is the single-step command; the reply ends at the next prompt.
    step_reply = read_until(first, PROMPT, timeout=10.0)
    if PROMPT.search(step_reply) is None:
        errors.append("controller 1: 'n' reply has no '<bochs:N> ' prompt")
    first.close()

    second = open_channel(args.path)
    reply = one_command(second, "controller 2", errors)
    # Re-accept must not reset the prompt counter: the second controller sees
    # '<bochs:0> ' as its "go" signal but the command's reply prompt continues
    # the session's numbering.
    if PROMPT.search(reply) and PROMPT.search(reply).group(0) == b"<bochs:0> ":
        errors.append("controller 2: prompt counter restarted; re-accept reset it")
    second.close()

    print()
    if errors:
        print("CHANNEL SMOKE: FAIL")
        for error in errors:
            print("  " + error)
        return 1
    print("CHANNEL SMOKE: PASS - re-accept-per-command works and the framing "
          "is identical on this platform")
    return 0


if __name__ == "__main__":
    sys.exit(main())
