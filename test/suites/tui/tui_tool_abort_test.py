#!/usr/bin/env python3
"""T23: CTRL+C must end a running tool call.

The tool call (exec_shell_command "sleep 30" in the container) used to run
to the tool timeout (120 s default) no matter what: the abort flag was only
honoured by the HTTP layer, not by the container processes. After the fix
the poll loop kills the child as soon as CTRL+C is seen.
"""
import os
import stat
import sys
import tempfile
import time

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
    with Server("slowtool_server.py") as url:
        with tempfile.TemporaryDirectory() as tmp:
            bindir = os.path.join(tmp, "bin")
            os.makedirs(bindir)
            docker = os.path.join(bindir, "docker")
            with open(docker, "w") as f:
                f.write(FAKE_DOCKER)
            os.chmod(docker, os.stat(docker).st_mode | stat.S_IXUSR |
                     stat.S_IXGRP | stat.S_IXOTH)
            env = {"PATH": bindir + os.pathsep + os.environ["PATH"],
                   "LLAMA_TUI_MCP_DOCKER": "sandbox", "LLAMA_TUI_URL": url}
            with TuiApp("llama-tui-dynamic", cols=COLS, rows=ROWS, env=env,
                        cwd=tmp) as tui:
                tui.pump(1.5)
                tui.send_line("go")
                tui.pump(2.0)          # the tool call is running (sleep 30)
                t0 = time.time()
                tui.send("\x03")       # CTRL+C
                tui.pump(4.0)          # the tool must die well before 30 s
                elapsed = time.time() - t0
                text = tui.text
                alive = tui.alive()

    checks.expect_in("tool call announced", "exec_shell_command", text)
    checks.expect_in("abort reported", "aborted", text)
    checks.check("turn ended quickly (< 10 s, not the 30 s sleep)",
                 elapsed < 10.0)
    checks.check("tool result never arrived", "done after tool" not in text)
    checks.check("app still alive", alive)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())