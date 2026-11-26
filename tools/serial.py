#!/usr/bin/env python3
"""Drive the VitalWatch QEMU serial console over its Unix socket.

Usage:
  serial.py [--wait SECONDS] [--send "text"] [--log FILE]

Connects to /tmp/vw-serial.sock, optionally sends text (with trailing CR),
then reads whatever the guest prints for --wait seconds (default 5).
Appends everything read to --log if given, and prints it to stdout.
"""
import argparse
import socket
import sys
import time

SOCK = "/tmp/vw-serial.sock"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--wait", type=float, default=5.0)
    ap.add_argument("--send", default=None)
    ap.add_argument("--log", default=None)
    args = ap.parse_args()

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(SOCK)
    s.settimeout(0.5)

    if args.send is not None:
        s.sendall(args.send.encode() + b"\r")

    out = bytearray()
    deadline = time.time() + args.wait
    while time.time() < deadline:
        try:
            chunk = s.recv(65536)
            if chunk:
                out += chunk
                deadline = time.time() + min(args.wait, 3.0)  # extend on activity
        except socket.timeout:
            pass
    s.close()

    text = out.decode(errors="replace")
    if args.log:
        with open(args.log, "a") as f:
            f.write(text)
    sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
