#!/usr/bin/env python3
"""Duplex serial console for the VitalWatch QEMU VM.

The per-command tools/serial.py workflow breaks down with continuous
producers: its read loop extends on activity, so a session with
always-on sensors never idles out and commands/logging interleave
badly. This tool is the session-oriented replacement:

  * a reader thread appends EVERYTHING the guest prints to --log
    (and echoes to stdout unless --quiet), for as long as it runs;
  * commands are fed by appending lines to --cmdfile: a driver (a
    human, a script, the demo recording) appends a line, console.py
    sends it to the guest followed by CR. The command file is tailed
    from its end at startup, so pre-staged content is not replayed;
  * --send "text" (repeatable) fires one-shot commands right after
    connecting, like serial.py.

Usage:
  console.py --log vm/output/session.log --cmdfile /tmp/vw-cmd
  # in another shell:
  echo '/data/vitalwatch/watchdogd &' >> /tmp/vw-cmd
  echo '/data/vitalwatch/fault_inject kill alarmd' >> /tmp/vw-cmd

Runs until --duration seconds elapse or it is stopped (SIGTERM /
SIGINT / Ctrl-C). Exit code 0 on a clean stop.
"""
import argparse
import os
import signal
import socket
import sys
import threading
import time

SOCK = "/tmp/vw-serial.sock"


def connect_with_retry(path: str, timeout_s: float) -> socket.socket:
    deadline = time.time() + timeout_s
    while True:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            s.connect(path)
            return s
        except OSError:
            s.close()
            if time.time() >= deadline:
                raise
            time.sleep(0.5)


def reader(sock: socket.socket, logf, quiet: bool, stop: threading.Event):
    while not stop.is_set():
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            continue
        except OSError:
            break
        if not chunk:
            break
        if logf is not None:
            logf.write(chunk)
            logf.flush()
        if not quiet:
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
    stop.set()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--sock", default=SOCK)
    ap.add_argument("--log", default=None,
                    help="append all guest output to this file")
    ap.add_argument("--cmdfile", default=None,
                    help="tail this file; each appended line is sent + CR")
    ap.add_argument("--send", action="append", default=[],
                    help="send this text (+ CR) once after connecting")
    ap.add_argument("--duration", type=float, default=0.0,
                    help="stop after N seconds (default: run until killed)")
    ap.add_argument("--connect-timeout", type=float, default=30.0)
    ap.add_argument("--quiet", action="store_true",
                    help="do not echo guest output to stdout")
    args = ap.parse_args()

    stop = threading.Event()
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
    signal.signal(signal.SIGINT, lambda *_: stop.set())

    sock = connect_with_retry(args.sock, args.connect_timeout)
    sock.settimeout(0.5)

    logf = open(args.log, "ab") if args.log else None
    rt = threading.Thread(target=reader, args=(sock, logf, args.quiet, stop),
                          daemon=True)
    rt.start()

    for text in args.send:
        sock.sendall(text.encode() + b"\r")

    # Tail the command file from its current end: only lines appended
    # after startup are sent, one CR-terminated line at a time.
    cmd_offset = 0
    cmd_partial = b""
    if args.cmdfile:
        try:
            cmd_offset = os.path.getsize(args.cmdfile)
        except OSError:
            cmd_offset = 0

    deadline = time.time() + args.duration if args.duration > 0 else None
    while not stop.is_set():
        if deadline is not None and time.time() >= deadline:
            break
        if args.cmdfile:
            try:
                size = os.path.getsize(args.cmdfile)
            except OSError:
                size = cmd_offset
            if size > cmd_offset:
                with open(args.cmdfile, "rb") as f:
                    f.seek(cmd_offset)
                    data = f.read()
                cmd_offset = size
                cmd_partial += data
                while b"\n" in cmd_partial:
                    line, cmd_partial = cmd_partial.split(b"\n", 1)
                    try:
                        sock.sendall(line.rstrip(b"\r") + b"\r")
                    except OSError:
                        stop.set()
                        break
            elif size < cmd_offset:  # file truncated/rotated: start over
                cmd_offset = 0
                cmd_partial = b""
        time.sleep(0.1)

    stop.set()
    try:
        sock.close()
    except OSError:
        pass
    rt.join(timeout=2.0)
    if logf is not None:
        logf.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
