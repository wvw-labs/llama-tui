#!/usr/bin/env python3
"""T03: SIGPIPE must not kill the app.

write_file pipes 100 KB through the container's stdin. The dir guard makes
the child exit immediately (directory does not exist), so the pipe write
gets EPIPE. Without SIG_IGN the whole app dies with signal 13 (exit 141)
and the terminal stays in raw mode.
"""
import os
import stat
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30

FAKE_DOCKER = """#!/bin/sh
shift            # docker
shift            # exec
[ "$1" = "-i" ] && shift
shift            # container name
exec "$@"
"""


def main() -> int:
    checks = Checks()
    with Server("notools_server.py") as url:
        with tempfile.TemporaryDirectory() as tmp:
            bindir = os.path.join(tmp, "bin")
            os.makedirs(bindir, exist_ok=True)
            docker = os.path.join(bindir, "docker")
            with open(docker, "w") as f:
                f.write(FAKE_DOCKER)
            os.chmod(docker, os.stat(docker).st_mode | stat.S_IXUSR |
                     stat.S_IXGRP | stat.S_IXOTH)
            env = {"PATH": bindir + os.pathsep + os.environ["PATH"],
                   "LLAMA_TUI_MCP_DOCKER": "sandbox"}
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS,
                        rows=ROWS, env=env, cwd=tmp) as tui:
                # Wait for the connection instead of a fixed pump: under
                # parallel suite load 2.5 s can expire before the app is up,
                # and commands sent while connecting are dropped.
                tui.wait_for("Connected", timeout=20)
                # 100 KB to a directory that does not exist: the child exits
                # before reading stdin -> EPIPE on the pipe write
                tui.send_line("/tools built-in write_file")
                tui.pump(1.0)
                tui.send_line("/nonexistent/x")
                tui.pump(0.8)
                tui.send("a\n" * 25000)   # 100000 bytes
                tui.pump(0.5)
                tui.send("\n")
                # Wait for the tool result instead of a fixed pump: under
                # parallel suite load the fixed schedule missed the window.
                tui.wait_for("write failed (exit 1)", timeout=30)
                # the app must still be alive and usable
                tui.send_line("/props")
                tui.wait_for("mock-model", timeout=15)

            text = tui.text
            checks.expect_in("tool error shown", "write failed (exit 1)", text)
            checks.expect_in("tool error names the missing directory",
                             "directory /nonexistent does not exist", text)
            checks.expect_in("app survived (props answered)", "mock-model", text)
            if checks.failed:
                # Diagnose-Hilfe: ohne dies sieht man im CI-Log nur den
                # Check-Namen, nicht was der App-Stream tatsächlich enthielt.
                print("--- tui.text tail on failure ---")
                print(text[-3000:])
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())