"""Headless protocol smoke test for noterm-agent.

Drives the agent interactively over stdin/stdout: one blank-line-framed noml
request at a time, one compact noml reply per request. A shell needs time to
fork/exec and echo, so after `write` we poll `pump`/`screen` until the echoed
text shows up (bounded) instead of assuming a single pump sees everything.
No TTY needed.
"""
import select
import subprocess
import sys
import time

BIN = sys.argv[1] if len(sys.argv) > 1 else "noterm-agent/dist/noterm-agent"


def frame(*fields):
    return "{\n" + "\n".join("  " + field for field in fields) + "\n}\n\n"


proc = subprocess.Popen(
    [BIN],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
)

replies = []
sent = 0


def send(request):
    global sent
    proc.stdin.write(request.encode())
    proc.stdin.flush()
    sent += 1


def recv(timeout=5):
    ready, _, _ = select.select([proc.stdout], [], [], timeout)
    if not ready:
        raise RuntimeError("timeout waiting for reply")
    line = proc.stdout.readline().decode("utf-8", "replace").strip()
    if not line:
        raise RuntimeError("empty reply")
    replies.append(line)
    return line


try:
    send(frame("op: 'status'"))
    r_status = recv()

    send(frame("op: 'new'", "shell: '/bin/sh'"))
    r_new = recv()

    send(frame("op: 'write'", "data: 'echo agent-ok\\n'"))
    r_write = recv()

    # The shell may not have produced output yet when the first pump runs.
    # Keep pumping until the screen snapshot contains the echoed command.
    r_pump = ""
    r_screen = ""
    for _ in range(50):
        send(frame("op: 'pump'"))
        r_pump = recv()
        send(frame("op: 'screen'"))
        r_screen = recv()
        if "agent-ok" in r_screen:
            break
        time.sleep(0.1)

    send(frame("op: 'list'"))
    r_list = recv()

    send(frame("op: 'close'", "index: 1"))
    r_close = recv()

    send(frame("op: 'switch'", "index: 0"))
    r_switch = recv()

    send(frame("op: 'scroll'", "delta: 1"))
    r_scroll = recv()

    send(frame("op: 'status'"))
    r_final = recv()

    send(frame("op: 'quit'"))
    r_quit = recv()

    proc.stdin.close()
    rc = proc.wait(timeout=5)
    err = proc.stderr.read().decode("utf-8", "replace")
except (RuntimeError, subprocess.TimeoutExpired, BrokenPipeError, OSError) as exc:
    print("FAIL driver error: " + str(exc))
    try:
        proc.kill()
    except Exception:
        pass
    sys.exit(1)

out = "\n".join(replies)
checks = [
    ("exit 0", rc == 0),
    ("one reply per request", len(replies) == sent),
    ("no parse errors", "invalid noml" not in out),
    ("status response", "'status', ok: true" in r_status),
    ("new response", "'new', ok: true" in r_new),
    ("write response", "'write', ok: true" in r_write),
    ("pump response", "'pump', ok: true" in r_pump),
    ("screen echo", "agent-ok" in r_screen),
    ("list response", "'list', ok: true" in r_list),
    ("close response", "'close', ok: true" in r_close),
    ("switch response", "'switch', ok: true" in r_switch),
    ("scroll response", "'scroll', ok: true" in r_scroll),
    ("final status", "'status', ok: true" in r_final),
    ("quit response", "'quit', ok: true" in r_quit),
]

ok = True
for name, passed in checks:
    print(("PASS " if passed else "FAIL ") + name)
    ok = ok and passed

if not ok:
    print("---- replies ----")
    print(out)
    print("---- stderr ----")
    print(err)
sys.exit(0 if ok else 1)
