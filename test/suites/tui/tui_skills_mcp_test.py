#!/usr/bin/env python3
"""SEP-2640 skills over MCP: discovery (skills/list merged into skills_list),
loading (skills_read via resources/read on the origin server) and script
execution (skill_exec fetches scripts/hello.sh and runs it in the container).

Against skills_server.py (declares io.modelcontextprotocol/skills with
directoryRead) plus mcp_http_server.py (declares no extension) and a fake
docker on PATH.
"""
import json
import os
import stat
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 40

FAKE_DOCKER = """#!/bin/sh
shift            # docker
shift            # exec
[ "$1" = "-i" ] && shift
shift            # container name
exec "$@"
"""


def main() -> int:
    checks = Checks()
    with Server("skills_mcp_server.py") as skills_url, \
            Server("mcp_http_server.py") as plain_url, \
            Server("notools_server.py") as llama_url:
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
                    "skillsrv": {"type": "http", "url": skills_url},
                    "plain": {"type": "http", "url": plain_url},
                }}, f)

            env = {"PATH": bindir + os.pathsep + os.environ["PATH"],
                   "LLAMA_TUI_MCP_DOCKER": "sandbox"}
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, env=env, cwd=tmp) as tui:
                tui.pump(2.5)

                # ---- discovery: skills_list merges the MCP skill
                tui.send_line("/tools built-in skills_list")
                tui.pump(1.5)
                checks.expect_in("mcp skill listed", "hello (skillsrv)", tui.text)
                checks.expect_in("skill uri shown", "skill://hello/SKILL.md", tui.text)
                checks.expect_in("description shown", "Greet someone", tui.text)
                checks.expect_in("supporting files listed",
                                 "skill://hello/scripts/hello.sh", tui.text)

                # ---- loading: skills_read via resources/read (server+uri)
                tui.send_line("/tools built-in skills_read")
                tui.pump(0.6)
                tui.send_line("")                      # name: skip
                tui.pump(0.4)
                tui.send_line("skillsrv")              # server
                tui.pump(0.4)
                tui.send_line("skill://hello/SKILL.md")  # uri
                tui.pump(1.5)
                checks.expect_in("skill content loaded", "# hello", tui.text)
                checks.expect_in("supporting file referenced", "scripts/hello.sh", tui.text)

                # ---- loading by server+name (uri resolved via skills/list)
                tui.send_line("/tools built-in skills_read")
                tui.pump(0.6)
                tui.send_line("hello")                 # name
                tui.pump(0.4)
                tui.send_line("skillsrv")              # server
                tui.pump(0.4)
                tui.send_line("")                      # uri: skip
                tui.pump(1.5)
                checks.expect_in("name resolution loads skill", "# hello", tui.text)

                # ---- script execution in the container
                tui.send_line("/tools built-in skill_exec")
                tui.pump(0.6)
                tui.send_line("skillsrv")              # server
                tui.pump(0.4)
                tui.send_line("skill://hello/scripts/hello.sh")  # uri
                tui.pump(0.4)
                tui.send_line('["world"]')             # args -> $1
                tui.pump(2.0)
                checks.expect_in("script ran in container", "hello world", tui.text)

                # ---- unknown server
                tui.send_line("/tools built-in skills_read")
                tui.pump(0.6)
                tui.send_line("")                      # name: skip
                tui.pump(0.4)
                tui.send_line("nope")                   # server
                tui.pump(0.4)
                tui.send_line("skill://x/SKILL.md")     # uri
                tui.pump(1.0)
                checks.expect_in("unknown server rejected",
                                 "unknown MCP server 'nope'", tui.text)

                # ---- server without the extension
                tui.send_line("/tools built-in skills_read")
                tui.pump(0.6)
                tui.send_line("")
                tui.pump(0.4)
                tui.send_line("plain")
                tui.pump(0.4)
                tui.send_line("skill://hello/SKILL.md")
                tui.pump(1.0)
                checks.expect_in("no extension: clear error",
                                 "does not declare the skills extension", tui.text)

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())