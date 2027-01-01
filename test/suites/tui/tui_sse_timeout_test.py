#!/usr/bin/env python3
"""T10: SSE failures must not collapse into "HTTP 0".

http_sse() checked the HTTP status before the curl result: with no response
at all (server holds the connection, connect refused) st == 0 and the user
got "Request failed: HTTP 0" - the timeout/abort/connect messages were
unreachable. The rc handling now comes first.
"""
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    with Server("ssehang_server.py", env={"HANG_SECS": "10"}) as url:
        env = {"LLAMA_TUI_SSE_TIMEOUT": "2"}
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                    env=env) as tui:
            tui.pump(1.5)
            tui.send_line("hello")
            tui.pump(5.0)
            text = tui.text

    checks.expect_in("stream timeout reported as such",
                     "Stream timeout: no response within 2 s", text)
    checks.check("no bare HTTP 0", "HTTP 0" not in text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())