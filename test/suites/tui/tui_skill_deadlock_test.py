#!/usr/bin/env python3
"""T09: no deadlock when the container child writes before reading stdin.

run_in_container() wrote the whole stdin before it started reading stdout.
A child that emits more than the pipe buffer (~64 KB) before consuming its
stdin (skill_exec with a chatty script) wedged both sides - permanently,
because the timeout clock only started after the write finished. The fix
polls stdin and stdout in one loop with the deadline from the start.

Phase 1 (dead.sh): emits >1 MB before reading stdin - must complete.
Phase 2 (sleep.sh): never reads stdin - must hit the tool timeout.
"""
import json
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


def phase(uri, tool_timeout, checks, label, expect):
    with Server("skilldead_server.py") as skills_url, \
            Server("skilldead_chat_server.py",
                   env={"SKILLDEAD_URI": uri}) as chat_url:
        with tempfile.TemporaryDirectory() as tmp:
            bindir = os.path.join(tmp, "bin")
            os.makedirs(bindir, exist_ok=True)
            docker = os.path.join(bindir, "docker")
            with open(docker, "w") as f:
                f.write(FAKE_DOCKER)
            os.chmod(docker, os.stat(docker).st_mode | stat.S_IXUSR |
                     stat.S_IXGRP | stat.S_IXOTH)
            with open(os.path.join(tmp, "mcp.json"), "w") as f:
                json.dump({"mcpServers": {
                    "skilldead": {"type": "http", "url": skills_url}}}, f)
            env = {"PATH": bindir + os.pathsep + os.environ["PATH"],
                   "LLAMA_TUI_MCP_DOCKER": "sandbox",
                   "LLAMA_TUI_URL": chat_url,
                   "LLAMA_TUI_TOOL_TIMEOUT": str(tool_timeout)}
            with TuiApp("llama-tui-dynamic", cols=COLS, rows=ROWS, env=env,
                        cwd=tmp) as tui:
                tui.pump(2.0)
                t0 = time.time()
                tui.send_line("run it")
                tui.pump(20.0)
                text = tui.text
                elapsed = time.time() - t0
    checks.expect_in(label + ": " + expect, expect, text)
    checks.check(label + ": finished in time (< 25 s, took %.1f)" % elapsed,
                 elapsed < 25.0)


def main() -> int:
    checks = Checks()
    # emits >1 MB before reading stdin: the old code deadlocked here
    phase("skill://x/scripts/dead.sh", 120, checks, "chatty script",
          "done after exec.")
    # never reads stdin: the tool timeout must fire
    phase("skill://x/scripts/sleep.sh", 5, checks, "silent script",
          "timed out after 5s")
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())