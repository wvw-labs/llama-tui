#!/usr/bin/env python3
"""T22: grep_search keeps extended regex with an include filter, and works
when path is a file.

Before: the include branch ran plain grep (basic regex - "foo|bar" matched
nothing) and "cd -- <path>" failed when path was a file.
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
shift
shift
[ "$1" = "-i" ] && shift
shift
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
            with open(os.path.join(tmp, "a.txt"), "w") as f:
                f.write("foo bar\nnothing\n")
            with open(os.path.join(tmp, "b.txt"), "w") as f:
                f.write("baz|qux\n")
            env = {"PATH": bindir + os.pathsep + os.environ["PATH"],
                   "LLAMA_TUI_MCP_DOCKER": "sandbox"}
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        cwd=tmp, env=env) as tui:
                tui.pump(2.5)
                # alternation with include (extended regex required)
                tui.send_line("/tools built-in grep_search")
                tui.pump(1.0)
                tui.send_line("foo|baz")
                tui.pump(0.8)
                tui.send_line(".")
                tui.pump(0.8)
                tui.send_line("*.txt")
                tui.pump(0.8)
                tui.send_line("false")
                tui.pump(1.5)
                t1 = tui.text
                # path is a single file
                tui.send_line("/tools built-in grep_search")
                tui.pump(1.0)
                tui.send_line("baz")
                tui.pump(0.8)
                tui.send_line(os.path.join(tmp, "b.txt"))
                tui.pump(0.8)
                tui.send_line("")
                tui.pump(0.8)
                tui.send_line("false")
                tui.pump(1.5)
                t2 = tui.text

    checks.expect_in("alternation matches with include", "foo bar", t1)
    checks.expect_in("alternation matches b.txt too", "baz|qux", t1)
    checks.expect_in("file as path works", "baz|qux", t2)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())