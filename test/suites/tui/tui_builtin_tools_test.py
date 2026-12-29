#!/usr/bin/env python3
"""Test for the client's own built-in tools.

When the llama-server offers no built-ins via /tools (mock returns []),
llama-tui offers read_file, write_file, edit_file, exec_shell_command,
file_glob_search, grep_search and get_info itself - executed per call via
`docker exec -i <LLAMA_TUI_MCP_DOCKER container> sh -c ...` (tested here
with a fake docker on PATH that just execs the command, so the file tools
operate on the test's working directory).
"""
import json
import os
import stat
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30

FAKE_DOCKER = """#!/bin/sh
# Minimal docker stand-in: docker exec -i <container> cmd args...
shift            # docker
shift            # exec
[ "$1" = "-i" ] && shift
shift            # container name
exec "$@"
"""


def main() -> int:
    checks = Checks()
    with Server("notools_server.py") as llama_url:
        with tempfile.TemporaryDirectory() as tmp:
            bindir = os.path.join(tmp, "bin")
            os.makedirs(bindir, exist_ok=True)
            docker = os.path.join(bindir, "docker")
            with open(docker, "w") as f:
                f.write(FAKE_DOCKER)
            os.chmod(docker, os.stat(docker).st_mode | stat.S_IXUSR |
                     stat.S_IXGRP | stat.S_IXOTH)
            with open(os.path.join(tmp, "a.txt"), "w") as f:
                f.write("hello world\nfoo bar baz\n")
            with open(os.path.join(tmp, "b.txt"), "w") as f:
                f.write("nothing here\n")
            with open(os.path.join(tmp, "big.txt"), "w") as f:
                f.write("x" * (200 * 1024))  # > the 128 KB tool-output cap

            env = {"PATH": bindir + os.pathsep + os.environ["PATH"],
                   "LLAMA_TUI_MCP_DOCKER": "sandbox"}
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, env=env, cwd=tmp) as tui:
                tui.pump(2.5)

                tui.send_line("/tools")
                tui.pump(1.5)
                tui.send_line("/tools built-in exec_shell_command")
                tui.pump(1.0)
                tui.send_line("echo builtin-works")
                tui.pump(0.8)
                tui.send("\n")          # skip the optional timeout param
                tui.pump(1.5)
                tui.send_line("/tools built-in read_file")
                tui.pump(1.0)
                tui.send_line("a.txt")
                tui.pump(0.8)
                tui.send("\n")          # start_line (optional)
                tui.pump(0.8)
                tui.send("\n")          # end_line (optional)
                tui.pump(1.5)
                tui.send_line("/tools built-in file_glob_search")
                tui.pump(1.0)
                tui.send_line("*.txt")
                tui.pump(0.8)
                tui.send("\n")          # path (optional)
                tui.pump(0.8)
                tui.send("\n")          # max_depth (optional)
                tui.pump(1.5)
                tui.send_line("/tools built-in grep_search")
                tui.pump(1.0)
                tui.send_line("foo")
                tui.pump(0.8)
                tui.send("\n")          # path
                tui.pump(0.8)
                tui.send("\n")          # include
                tui.pump(0.8)
                tui.send("\n")          # ignore_case
                tui.pump(1.5)
                tui.send_line("/tools built-in write_file")
                tui.pump(1.0)
                tui.send_line("c.txt")
                tui.pump(0.8)
                tui.send_line("written content")
                tui.pump(1.5)
                tui.send_line("/tools built-in edit_file")
                tui.pump(1.0)
                tui.send_line("c.txt")
                tui.pump(0.8)
                tui.send_line("written")
                tui.pump(0.8)
                tui.send_line("edited")
                tui.pump(1.5)
                # edit_file miss: old_text not found -> file untouched
                tui.send_line("/tools built-in edit_file")
                tui.pump(1.0)
                tui.send_line("c.txt")
                tui.pump(0.8)
                tui.send_line("not-there")
                tui.pump(0.8)
                tui.send_line("x")
                tui.pump(1.5)
                # write_file into a missing directory -> loud failure
                tui.send_line("/tools built-in write_file")
                tui.pump(1.0)
                tui.send_line("nodir/x.txt")
                tui.pump(0.8)
                tui.send_line("data")
                tui.pump(1.5)
                # glob into a missing directory -> loud failure, not "(no matches)"
                tui.send_line("/tools built-in file_glob_search")
                tui.pump(1.0)
                tui.send_line("*.txt")
                tui.pump(0.8)
                tui.send_line("nodir")
                tui.pump(0.8)
                tui.send("\n")
                tui.pump(1.5)
                tui.send_line("/tools built-in get_info")
                tui.pump(1.5)
                # read_file with a line range
                tui.send_line("/tools built-in read_file")
                tui.pump(1.0)
                tui.send_line("a.txt")
                tui.pump(0.8)
                tui.send_line("2")
                tui.pump(0.8)
                tui.send_line("2")
                tui.pump(1.5)
                # exec_shell_command: non-zero exit is reported
                tui.send_line("/tools built-in exec_shell_command")
                tui.pump(1.0)
                tui.send_line("exit 3")
                tui.pump(0.8)
                tui.send("\n")
                tui.pump(1.5)
                # grep_search with a non-matching include filter
                tui.send_line("/tools built-in grep_search")
                tui.pump(1.0)
                tui.send_line("hello")
                tui.pump(0.8)
                tui.send("\n")
                tui.pump(0.8)
                tui.send_line("*.md")
                tui.pump(0.8)
                tui.send("\n")
                tui.pump(1.5)
                # write_file overwrites, edit_file replaces every occurrence
                tui.send_line("/tools built-in exec_shell_command")
                tui.pump(1.0)
                tui.send_line("printf 'xx\\nxx\\n' > d.txt")
                tui.pump(0.8)
                tui.send("\n")
                tui.pump(1.5)
                tui.send_line("/tools built-in edit_file")
                tui.pump(1.0)
                tui.send_line("d.txt")
                tui.pump(0.8)
                tui.send_line("xx")
                tui.pump(0.8)
                tui.send_line("yy")
                tui.pump(1.5)
                tui.send_line("/tools built-in write_file")
                tui.pump(1.0)
                tui.send_line("c.txt")
                tui.pump(0.8)
                tui.send_line("second")
                tui.pump(1.5)
                tui.send_line("/tools built-in read_file")
                tui.pump(1.0)
                tui.send_line("c.txt")
                tui.pump(0.8)
                tui.send("\n")
                tui.pump(0.8)
                tui.send("\n")
                tui.pump(1.5)
                # a 200 KB file hits the TOOL_OUTPUT_KB cap (default 128)
                tui.send_line("/tools built-in read_file")
                tui.pump(1.0)
                tui.send_line("big.txt")
                tui.pump(0.8)
                tui.send("\n")
                tui.pump(0.8)
                tui.send("\n")
                tui.pump(2.0)

            text = tui.text
            checks.expect_in("built-ins listed", "read_file [builtin]", text)
            checks.expect_in("built-ins: exec listed", "exec_shell_command [builtin]", text)
            checks.expect_in("built-ins: grep listed", "grep_search [builtin]", text)
            checks.expect_in("built-ins: get_info listed", "get_info [builtin]", text)
            checks.expect_in("built-ins count (7 + read_image + 3 skills tools)",
                             "built-in (11 tools)", text)
            checks.expect_in("exec: command asked", "command (string, required)", text)
            checks.expect_in("exec: optional timeout asked", "timeout (integer, optional)", text)
            checks.expect_in("exec: result", "builtin-works", text)
            checks.expect_in("read_file: result", "hello world", text)
            checks.expect_in("glob: results", "a.txt", text)
            checks.expect_in("glob: second file", "b.txt", text)
            checks.expect_in("grep: match with line number", "a.txt:2:foo bar baz", text)
            checks.expect_in("write_file: result", "wrote 15 bytes to c.txt", text)
            checks.expect_in("edit_file: result", "replaced 1 occurrence(s) in c.txt", text)
            checks.expect_in("get_info: cwd shown", "container cwd:", text)
            checks.expect_in("read_file range: call", 
                             'Tool call: built-in.read_file {"path":"a.txt","start_line":2,"end_line":2}',
                             text)
            checks.expect_in("read_file range: only line 2", "<- foo bar baz", text)
            checks.expect_in("exec: non-zero exit reported", "<- exit 3", text)
            checks.expect_in("grep: include filter can miss", "(no matches)", text)
            checks.expect_in("edit_file: replaces every occurrence",
                             "replaced 2 occurrence(s) in d.txt", text)
            checks.expect_in("write_file: overwrite", 
                             'Tool call: built-in.write_file {"path":"c.txt","content":"second"}',
                             text)
            checks.expect_in("write_file: overwrite verified by read", "<- second", text)
            # the caps themselves: TOOL_READ_KB=1 / TOOL_WRITE_KB=1 with a
            # 2 KB file - the markers survive the 4000-char display
            # truncation this way
            with open(os.path.join(tmp, "mid.txt"), "w") as f:
                f.write("y" * 2048)
            env2 = {"PATH": bindir + os.pathsep + os.environ["PATH"],
                    "LLAMA_TUI_MCP_DOCKER": "sandbox",
                    "LLAMA_TUI_TOOL_READ_KB": "1",
                    "LLAMA_TUI_TOOL_WRITE_KB": "1"}
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, env=env2, cwd=tmp) as tui9:
                tui9.pump(2.5)
                tui9.send_line("/tools built-in read_file")
                tui9.pump(1.0)
                tui9.send_line("mid.txt")
                tui9.pump(0.8)
                tui9.send("\n")
                tui9.pump(0.8)
                tui9.send("\n")
                tui9.pump(1.5)
                # the same cap limits write_file content: 2 KB > 1 KB cap,
                # rejected before anything is written
                tui9.send_line("/tools built-in write_file")
                tui9.pump(1.0)
                tui9.send_line("big2.txt")
                tui9.pump(0.8)
                tui9.send("z" * 2048)
                tui9.pump(0.8)
                tui9.send("\n")
                tui9.pump(1.5)
            checks.expect_in("read cap: 1 KB cap truncates",
                             "truncated to 1 KB", tui9.text)
            checks.expect_in("write cap: oversized write rejected early",
                             "content too large: 2048 bytes > 1 KB cap", tui9.text)
            checks.check("tool cap: rejected write left no file",
                         not os.path.exists(os.path.join(tmp, "big2.txt")))
            # exec_shell_command caps in a fresh run (the long input lines
            # race with tui9's accumulated state otherwise)
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, env=env2, cwd=tmp) as tui10:
                tui10.pump(2.5)
                # oversized command text rejected early...
                tui10.send_line("/tools built-in exec_shell_command")
                tui10.pump(1.0)
                tui10.send_line("echo " + "x" * 2000)
                tui10.pump(0.8)
                tui10.send("\n")
                tui10.pump(1.5)
                # ...and a script writing data is not bothered by any per-file
                # limit: 4 KB written fine despite the 1 KB write cap
                tui10.send_line("/tools built-in exec_shell_command")
                tui10.pump(1.0)
                tui10.send_line("dd if=/dev/zero of=ul.bin bs=1024 count=4 2>&1; echo rc=$?")
                tui10.pump(0.8)
                tui10.send("\n")
                tui10.pump(2.0)
            checks.expect_in("exec cap: oversized command rejected early",
                             "command too large: 2005 bytes > 1 KB cap", tui10.text)
            checks.expect_in("exec: script writes不受 ulimit干扰", "rc=0", tui10.text)
            with open(os.path.join(tmp, "d.txt")) as f:
                checks.check("edit_file: multi-replace file content", f.read() == "yy\nyy\n")
            # the files really changed (fake docker runs on the host fs here);
            # c.txt was overwritten with "second" by the later write_file step
            with open(os.path.join(tmp, "c.txt")) as f:
                checks.check("write_file: overwrite content", f.read() == "second")
            checks.expect_in("edit_file miss: reported", "old_text not found in c.txt", text)
            import re as _re
            _norm = _re.sub(r"\s+", "", _re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", text))
            checks.check("write_file bad dir: early guard fires",
                         "directorynodirdoesnotexistorisnotwritable" in _norm)
            # edit_file on a missing file: early guard, no read/write attempt
            tui_extra = None
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, env=env, cwd=tmp) as tui10:
                tui10.pump(2.5)
                tui10.send_line("/tools built-in edit_file")
                tui10.pump(1.0)
                tui10.send_line("ghost.txt")
                tui10.pump(0.8)
                tui10.send_line("a")
                tui10.pump(0.8)
                tui10.send_line("b")
                tui10.pump(1.5)
            checks.expect_in("edit_file missing file: early guard",
                             "error: ghost.txt: no such file", tui10.text)
            checks.expect_in("glob bad dir: loud failure", "search failed", text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())