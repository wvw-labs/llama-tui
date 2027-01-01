#!/usr/bin/env python3
"""T15: MCP tool calls route to the exact server, not the first prefix match.

With servers "a" and "a_b", the tool "a_b_beta" used to go to "a" (first
prefix match) with the bare name "b_beta". Routing now uses the exact
tool->server map built with the tool list. The mock echoes the name the MCP
server received, so the test reads the routing out of the tool result.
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
    with Server("mcp_dyn_server.py", env={"MCP_TOOL_NAME": "alpha"}) as url_a, \
            Server("mcp_dyn_server.py", env={"MCP_TOOL_NAME": "beta"}) as url_b, \
            Server("mcp_route_chat_server.py") as chat_url:
        with tempfile.TemporaryDirectory() as tmp:
            with open(os.path.join(tmp, "mcp.json"), "w") as f:
                # "a" first on purpose: the old prefix scan picked it for a_b_*
                json.dump({"mcpServers": {
                    "a": {"type": "http", "url": url_a},
                    "a_b": {"type": "http", "url": url_b},
                }}, f)
            with TuiApp("llama-tui-dynamic", url=chat_url, cols=COLS,
                        rows=ROWS, cwd=tmp) as tui:
                tui.pump(2.5)
                tui.send_line("go")
                tui.pump(4.0)
                text = tui.text

    checks.expect_in("routed to a_b (bare name beta)", "tool:beta", text)
    checks.check("not routed to a (b_beta)", "tool:b_beta" not in text)
    checks.expect_in("turn completed", "routed.", text)

    # built-in kaper: a server named "grep" with tool "search" would produce
    # the built-in name "grep_search" - rejected with a message
    with Server("mcp_dyn_server.py", env={"MCP_TOOL_NAME": "search"}) as url_g, \
            Server("mcp_route_chat_server.py") as chat_url2:
        with tempfile.TemporaryDirectory() as tmp:
            with open(os.path.join(tmp, "mcp.json"), "w") as f:
                json.dump({"mcpServers": {
                    "grep": {"type": "http", "url": url_g}}}, f)
            with TuiApp("llama-tui-dynamic", url=chat_url2, cols=COLS,
                        rows=ROWS, cwd=tmp) as tui:
                tui.pump(2.5)
                tui.send_line("/tools")
                tui.pump(2.0)
                text = tui.text
    checks.expect_in("built-in kaper rejected with a message",
                     "grep_search' collides", text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())