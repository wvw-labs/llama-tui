#!/usr/bin/env python3
"""T26: the skills-extension probe must not cache transient failures.

The MCP server is briefly down (HTTP 503 for the first requests): the
probe during the first skills_list fails and - before the fix - was cached
as "not declared" for the rest of the session, so the recovered server's
skill never showed up. After the fix only unambiguous answers are cached
and the next probe re-runs against the recovered server.
"""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 40


def main() -> int:
    checks = Checks()
    with Server("flaky_skills_server.py", env={"FLAKY_FAILS": "4"}) as skills_url, \
            Server("notools_server.py") as llama_url:
        with tempfile.TemporaryDirectory() as tmp:
            with open(os.path.join(tmp, "mcp.json"), "w") as f:
                json.dump({"mcpServers": {
                    "skillsrv": {"type": "http", "url": skills_url},
                }}, f)
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, cwd=tmp) as tui:
                tui.pump(2.5)

                # first probe runs inside the 503 window: no skill yet
                tui.send_line("/tools built-in skills_list")
                tui.pump(2.0)
                checks.expect_not_in("probe during the outage finds nothing",
                                     "hello (skillsrv)", tui.text)

                # the server recovered: the next probe must re-run
                tui.send_line("/tools built-in skills_list")
                tui.pump(2.0)
                checks.expect_in("recovered server's skill listed",
                                 "hello (skillsrv)", tui.text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())