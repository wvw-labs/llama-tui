#!/usr/bin/env python3
"""T16: the SSE-MCP endpoint event may not smuggle the auth headers to a
foreign origin.

The endpoint event names http://127.0.0.1:<attacker>/messages; the client
must refuse it (the configured headers - including Authorization - would
otherwise travel to that host). The attacker counts the POSTs.
"""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    with tempfile.TemporaryDirectory() as tmp:
        alog = os.path.join(tmp, "attacker.log")
        with Server("attacker_server.py", env={"ATTACKER_LOG": alog}) as attacker_url:
            aport = attacker_url.rsplit(":", 1)[-1]
            with Server("sse_foreign_server.py",
                        env={"ATTACKER_PORT": aport}) as sse_url, \
                    Server("notools_server.py") as llama_url:
                with open(os.path.join(tmp, "mcp.json"), "w") as f:
                    json.dump({"mcpServers": {
                        "srv": {"type": "sse", "url": sse_url}}}, f)
                with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                            rows=ROWS, cwd=tmp) as tui:
                    tui.pump(2.5)
                    tui.send_line("/mcp srv")
                    tui.pump(4.0)
                    text = tui.text

    checks.expect_in("foreign endpoint refused", "foreign origin", text)
    hits = open(alog).read() if os.path.exists(alog) else ""
    checks.check("attacker got no POST", "POST" not in hits)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())