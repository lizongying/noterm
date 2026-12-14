"""Deeper PTY integration checks for noterm (no display required)."""
import fcntl
import os
import pty
import re
import select
import signal
import struct
import sys
import termios
import time

BIN = sys.argv[1] if len(sys.argv) > 1 else "noterm-tui/dist/noterm-tui"

pid, fd = pty.fork()
if pid == 0:
    os.environ["SHELL"] = "/bin/sh"
    os.environ["TERM"] = "xterm-256color"
    os.execv(BIN, [BIN])

buf = bytearray()
results = []


def drain(seconds):
    end = time.time() + seconds
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.05)
        if not r:
            continue
        try:
            chunk = os.read(fd, 65536)
        except OSError:
            return
        if not chunk:
            return
        buf.extend(chunk)


def send(data):
    os.write(fd, data)


def mark():
    return len(buf)


def since(pos):
    return bytes(buf[pos:]).decode("utf-8", "replace")


def check(name, cond, detail=""):
    results.append((name, bool(cond), detail))


def resize(rows, cols):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
    os.kill(pid, signal.SIGWINCH)


drain(1.2)

# 1. Wide chars + SGR pass through the VT engine intact.
p = mark()
send("printf '\\033[31mred\\033[0m 中文 END\\n'\r".encode())
drain(0.7)
out = since(p)
check("wide-char render", "中文" in out and "END" in out)
check("sgr passthrough", "\x1b[31m" in out or ";31m" in out)

# 2. Scrollback via Shift+PgUp shows the offset marker in the status bar.
p = mark()
send(b"seq 1 120\r")
drain(0.8)
send(b"\x1b[5;2~")
drain(0.5)
out = since(p)
check("scroll indicator", "↑" in out and "1" in out, repr(out[-200:]))

# 3. Mouse wheel scrolls while no app grabs the mouse.
p = mark()
send(b"\x1b[<64;10;8M")
drain(0.5)
out = since(p)
check("mouse wheel redraw", "\x1b[" in out and len(out) > 200)

# 4. Resize is propagated: status bar moves to the new last row.
p = mark()
resize(30, 100)
drain(0.8)
out = since(p)
check("resize redraw", "[30;1H" in out, repr(out[-120:]))

# 5. Binary garbage in the input path must not crash the UI.
send(b"\x00\x01\x7f\x1b]0;x\x07")
drain(0.5)
send(b"\x1b[<0;5;6M\x1b[<0;7;6m")
drain(0.5)

# 6. Second tab, switch back, close it, then quit.
p = mark()
send(b"\x0e")
drain(0.7)
check("new tab", "2:" in since(p))
send(b"\x1b1")
drain(0.4)
send(b"\x17")  # Ctrl+W closes tab 1 (the second one)
drain(0.6)
p = mark()
send(b"\x0e")
drain(0.5)
open_tab2 = "2:" in since(p)
check("close+reopen tab", open_tab2, repr(since(p)[-200:]))

send(b"\x11")
drain(0.8)
exited = False
for _ in range(20):
    try:
        got, status = os.waitpid(pid, os.WNOHANG)
    except ChildProcessError:
        exited = True
        break
    if got == pid:
        exited = True
        break
    time.sleep(0.05)
check("quit", exited)
if not exited:
    os.kill(pid, signal.SIGKILL)

ok = True
for name, passed, detail in results:
    print(("PASS " if passed else "FAIL ") + name)
    if not passed and detail:
        print("   " + detail[:400])
    ok = ok and passed
sys.exit(0 if ok else 1)