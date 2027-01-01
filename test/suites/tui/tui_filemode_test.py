#!/usr/bin/env python3
"""T04: write_file/edit_file must not mangle file modes, symlinks or big files.

- mktemp created 0600 and mv replaced the target: a 755 script lost its x
  bit, new files were only readable by the container user, symlinks were
  replaced by regular files.
- edit_file read via cat with a 32 MB cap and wrote back the TRUNCATED
  content for bigger files.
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


def mode(p):
    return stat.S_IMODE(os.stat(p).st_mode)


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
            # fixtures
            script = os.path.join(tmp, "run.sh")
            with open(script, "w") as f:
                f.write("#!/bin/sh\necho old line\n")
            os.chmod(script, 0o755)
            target = os.path.join(tmp, "target.txt")
            with open(target, "w") as f:
                f.write("old\n")
            link = os.path.join(tmp, "link.txt")
            os.symlink("target.txt", link)
            big = os.path.join(tmp, "big.txt")
            with open(big, "w") as f:
                f.write("HEADER\n" + "x" * (33 * 1024 * 1024) + "\nFOOTER\n")

            env = {"PATH": bindir + os.pathsep + os.environ["PATH"],
                   "LLAMA_TUI_MCP_DOCKER": "sandbox",
                   "LLAMA_TUI_TOOL_WRITE_KB": "40000"}
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS,
                        rows=ROWS, env=env, cwd=tmp) as tui:
                tui.pump(2.5)
                # edit_file on a 755 script: mode must stay 755
                tui.send_line("/tools built-in edit_file")
                tui.pump(1.0)
                tui.send_line("run.sh")
                tui.pump(0.8)
                tui.send_line("echo old line")
                tui.pump(0.8)
                tui.send_line("echo new line")
                tui.pump(2.0)
                # write_file through a symlink: the link must survive
                tui.send_line("/tools built-in write_file")
                tui.pump(1.0)
                tui.send_line("link.txt")
                tui.pump(0.8)
                tui.send_line("through-link")
                tui.pump(0.8)
                tui.send("\n")
                tui.pump(2.0)
                # write_file for a new file: umask default (0644 at umask 022)
                tui.send_line("/tools built-in write_file")
                tui.pump(1.0)
                tui.send_line("fresh.txt")
                tui.pump(0.8)
                tui.send_line("fresh content")
                tui.pump(0.8)
                tui.send("\n")
                tui.pump(2.0)
                # edit_file on a 33 MB file: must refuse instead of writing
                # the truncated content back
                tui.send_line("/tools built-in edit_file")
                tui.pump(1.0)
                tui.send_line("big.txt")
                tui.pump(0.8)
                tui.send_line("HEADER")
                tui.pump(0.8)
                tui.send_line("HEADER2")
                tui.pump(4.0)

            text = tui.text
            checks.check("edit_file keeps 755", mode(script) == 0o755)
            checks.expect_in("edit_file worked", "replaced 1 occurrence(s) in run.sh", text)
            checks.check("symlink stays a symlink", os.path.islink(link))
            with open(target) as f:
                checks.check("symlink target got the content", f.read() == "through-link")
            checks.check("new file is 0644 at umask 022",
                         mode(os.path.join(tmp, "fresh.txt")) == 0o644)
            checks.expect_in("33 MB edit refused", "too large", text)
            with open(big) as f:
                head = f.read(64)
            checks.check("big file untouched", head.startswith("HEADER\nxxx"))
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())