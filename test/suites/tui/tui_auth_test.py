#!/usr/bin/env python3
"""API-key handling: every request (info fetch, chat stream, tools) carries
the bearer token. Against auth_server.py (all endpoints 401 without the key):

- no key at all            -> "Connection failed", app stays usable
- wrong key                -> same
- LLAMA_TUI_API_KEY        -> connects, chat turn works
- /set API_KEY=... at runtime, then /connect -> connects
"""
import sys

import os

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    with Server("auth_server.py") as url:
        # ---- no key: connection fails, app survives
        with TuiApp(url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)
            checks.expect_in("no key: connection failed", "Connection failed", tui.text)
            checks.check("no key: app alive", tui.alive)
            tui.send_line("/props")
            tui.pump(0.5)
            checks.expect_in("no key: /props fails too", "Connection failed", tui.text)

        # ---- wrong key: same
        with TuiApp(url=url, env={"LLAMA_TUI_API_KEY": "wrong"}, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)
            checks.expect_in("wrong key: connection failed", "Connection failed", tui.text)

        # ---- correct key via env: connects and chats
        with TuiApp(url=url, env={"LLAMA_TUI_API_KEY": "s3cret"}, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)
            checks.expect_in("env key: connected", "Connected", tui.text)
            tui.send_line("hello")
            tui.pump(1.5)
            checks.expect_in("env key: chat works", "authed answer", tui.text)

        # ---- correct key set at runtime, then reconnect
        with TuiApp(url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)
            tui.send_line("/set API_KEY=s3cret")
            tui.pump(0.3)
            checks.expect_in("set key: acknowledged", "API_KEY set", tui.text)
            tui.send_line("/connect")
            tui.pump(1.0)
            checks.expect_in("set key: reconnect works", "Connected", tui.text)
            tui.send_line("hi")
            tui.pump(1.5)
            checks.expect_in("set key: chat works", "authed answer", tui.text)

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())