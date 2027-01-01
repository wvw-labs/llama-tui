#!/usr/bin/env python3
"""T14: /mcp reload rebuilds the tool list the model sees.

Before, only g_mcp was replaced: g_tools (sent with every chat request) kept
the MCP tools of the old config until /connect - a removed server stayed
visible to the model, a new one invisible. The mock echoes the tool names of
the request in its answer, so the test reads the list the model got.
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
    with Server("mcp_dyn_server.py", env={"MCP_TOOL_NAME": "alpha_tool"}) as url_a, \
            Server("mcp_dyn_server.py", env={"MCP_TOOL_NAME": "beta_tool"}) as url_b, \
            Server("mcp_dyn_server.py") as llama_url:
        with tempfile.TemporaryDirectory() as tmp:
            cfg_path = os.path.join(tmp, "mcp.json")
            with open(cfg_path, "w") as f:
                json.dump({"mcpServers": {"srv": {"type": "http",
                                                  "url": url_a}}}, f)
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, cwd=tmp) as tui:
                tui.pump(2.5)
                tui.send_line("hi")          # first turn: alpha in the list
                tui.pump(2.5)
                first = tui.text
                checks.expect_in("before reload: alpha tool sent",
                                 "srv_alpha_tool", first)
                # swap the config and reload
                with open(cfg_path, "w") as f:
                    json.dump({"mcpServers": {"srv": {"type": "http",
                                                      "url": url_b}}}, f)
                tui.send_line("/mcp reload")
                tui.pump(2.0)
                tui.send_line("hi")          # second turn: beta, no alpha
                tui.pump(2.5)
                second = tui.text.rsplit("tools:", 1)[-1]

            checks.expect_in("after reload: beta tool sent",
                             "srv_beta_tool", second)
            checks.check("after reload: alpha tool gone",
                         "srv_alpha_tool" not in second)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())