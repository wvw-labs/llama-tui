#!/usr/bin/env python3
"""T12: headless output is sanitized on a tty, raw on a pipe.

A hostile server streams OSC/CSI sequences; on a terminal they must not
reach the screen (title hijack, clear screen, colours), on a pipe the raw
bytes are the next program's business. stderr (tool results, errors,
status) is always sanitized. Multi-byte UTF-8 survives the filtering.
"""
import os
import pty
import subprocess
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server

ROOT = os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
BIN = os.path.join(ROOT, "llama-tui-dynamic")


def run_pty(url):
    """Run -p with stdout on a pty; return (exit_code, output bytes)."""
    pid, fd = pty.fork()
    if pid == 0:
        os.execv(BIN, [BIN, "-p", "go", url])
        os._exit(127)
    out = b""
    while True:
        try:
            data = os.read(fd, 65536)
        except OSError:
            break
        if not data:
            break
        out += data
    _, status = os.waitpid(pid, 0)
    os.close(fd)
    return os.WEXITSTATUS(status), out


def main() -> int:
    checks = Checks()
    with Server("esc_server.py") as url:
        # --- tty: escapes stripped, text and UTF-8 intact
        rc, out = run_pty(url)
        checks.check("tty run exits 0", rc == 0)
        text = out.decode("utf-8", "replace")
        # the OSC payload stays as inert text (ESC/BEL are what drive the
        # terminal); the answer must be intact around it
        checks.expect_in("tty: answer present", "hello", text)
        checks.expect_in("tty: answer continues", "world", text)
        checks.expect_in("tty: UTF-8 survives", "grüen édone", text)
        checks.check("tty: no ESC left", b"\x1b" not in out)
        checks.check("tty: no BEL left", b"\x07" not in out)
        checks.check("tty: no CSI colour left", b"\x1b[31m" not in out)

        # --- pipe: raw bytes pass through
        r = subprocess.run([BIN, "-p", "go", url], capture_output=True, timeout=30)
        checks.check("pipe run exits 0", r.returncode == 0)
        checks.check("pipe: ESC preserved", b"\x1b" in r.stdout)
        checks.check("pipe: PWNED preserved", b"PWNED" in r.stdout)
        # stderr is always sanitized: the tool result carried escapes
        checks.check("stderr sanitized (tool result)",
                     b"RED" in r.stderr and b"\x1b[31m" not in r.stderr)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())