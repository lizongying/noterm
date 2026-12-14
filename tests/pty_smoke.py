"""Headless PTY smoke test for noterm.

Spawns noterm on a real pseudo-terminal, checks the tab bar renders, types a
shell command, opens a second tab, switches back, and quits with Ctrl+Q.
"""
import os
import pty
import re
import select
import signal
import sys
import time

BIN = sys.argv[1] if len(sys.argv) > 1 else "noterm/dist/noterm"

pid, fd = pty.fork()
if pid == 0:
    os.environ["SHELL"] = "/bin/sh"
    os.environ["TERM"] = "xterm-256color"
    os.execv(BIN, [BIN])

buf = bytearray()


def drain(seconds):
    end = time.time() + seconds
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.05)
        if not r:
            continue
        try:
            chunk = os.read(fd, 65536)
        except OSError:
            return False
        if not chunk:
            return False
        buf.extend(chunk)
    return True


def send(data):
    os.write(fd, data)


drain(1.2)
send(b"echo noterm-smoke-ok\r")
drain(0.8)

text = buf.decode("utf-8", "replace")
plain = re.sub(r"\x1b\[[0-9;?]*[a-zA-Z]|\x1b\][^\x07]*\x07|\x1b.", "", text)

checks = []
checks.append(("tab bar", "noterm 0.3.0" in plain))
checks.append(("shell output", "noterm-smoke-ok" in plain))

send(b"\x0e")  # Ctrl+N
drain(0.6)
send(b"\x1b1")  # Alt+1 back to first tab
drain(0.5)
text2 = buf.decode("utf-8", "replace")
checks.append(("second tab", "2:" in text2))

send(b"\x11")  # Ctrl+Q
drain(0.8)

exited = False
for _ in range(20):
    try:
        got, _status = os.waitpid(pid, os.WNOHANG)
    except ChildProcessError:
        exited = True
        break
    if got == pid:
        exited = True
        break
    time.sleep(0.05)
checks.append(("quit", exited))
if not exited:
    os.kill(pid, signal.SIGKILL)

tail = buf[-1200:].decode("utf-8", "replace")
ok = True
for name, passed in checks:
    print(("PASS " if passed else "FAIL ") + name)
    ok = ok and passed
if not ok:
    print("---- tail ----")
    print(tail)
sys.exit(0 if ok else 1)