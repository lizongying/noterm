"""Headless protocol smoke test for noterm-agent.

Feeds a batch of blank-line-framed noml requests over stdin and verifies that
stdout contains exactly one compact noml response per request. No TTY needed.
"""
import subprocess
import sys

BIN = sys.argv[1] if len(sys.argv) > 1 else "noterm-agent/dist/noterm-agent"


def frame(*fields):
    return "{\n" + "\n".join("  " + field for field in fields) + "\n}\n\n"


requests = [
    frame("op: 'status'"),
    frame("op: 'new'", "shell: '/bin/sh'"),
    frame("op: 'write'", "data: 'echo agent-ok\\n'"),
    frame("op: 'pump'"),
    frame("op: 'screen'"),
    frame("op: 'list'"),
    frame("op: 'close'", "index: 1"),
    frame("op: 'switch'", "index: 0"),
    frame("op: 'scroll'", "delta: 1"),
    frame("op: 'status'"),
    frame("op: 'quit'"),
]

try:
    proc = subprocess.run(
        [BIN],
        input="".join(requests).encode(),
        capture_output=True,
        timeout=10,
    )
except subprocess.TimeoutExpired:
    print("FAIL agent did not exit after quit")
    sys.exit(1)

out = proc.stdout.decode("utf-8", "replace")
lines = [line for line in out.splitlines() if line.strip()]
checks = []

checks.append(("exit 0", proc.returncode == 0))
checks.append(("one reply per request", len(lines) == len(requests)))
checks.append(("no parse errors", "invalid noml" not in out))
checks.append(("status response", len(lines) > 0 and "'status', ok: true" in lines[0]))
checks.append(("new response", len(lines) > 1 and "'new', ok: true" in lines[1]))
checks.append(("write response", len(lines) > 2 and "'write', ok: true" in lines[2]))
checks.append(("pump response", len(lines) > 3 and "'pump', ok: true" in lines[3]))
checks.append(("screen echo", len(lines) > 4 and "agent-ok" in lines[4]))
checks.append(("list response", len(lines) > 5 and "'list', ok: true" in lines[5]))
checks.append(("close response", len(lines) > 6 and "'close', ok: true" in lines[6]))
checks.append(("switch response", len(lines) > 7 and "'switch', ok: true" in lines[7]))
checks.append(("scroll response", len(lines) > 8 and "'scroll', ok: true" in lines[8]))
checks.append(("final status", len(lines) > 9 and "'status', ok: true" in lines[9]))
checks.append(("quit response", len(lines) > 10 and "'quit', ok: true" in lines[10]))

ok = True
for name, passed in checks:
    print(("PASS " if passed else "FAIL ") + name)
    ok = ok and passed

if not ok:
    print("---- stdout ----")
    print(out)
    print("---- stderr ----")
    print(proc.stderr.decode("utf-8", "replace"))
sys.exit(0 if ok else 1)
