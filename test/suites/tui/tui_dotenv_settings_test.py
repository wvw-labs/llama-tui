#!/usr/bin/env python3
"""T06: LLAMA_TUI_* settings from the .env files must apply.

Before the fix main() read every setting from the environment BEFORE
load_dotenv_files() ran, so values in ~/.config or the project .env were
silently ignored at startup (and /clear re-read the files but never
re-applied the settings). After the fix the .env files load first and
apply_env_settings() reads the environment - startup and /clear alike.
"""
import os
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    with Server("notools_server.py") as url:
        with tempfile.TemporaryDirectory() as tmp:
            with open(os.path.join(tmp, ".env"), "w") as f:
                f.write("LLAMA_TUI_MAX_TOOL_ROUNDS=7\n"
                        "LLAMA_TUI_TOOL_TIMEOUT=42\n")
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        cwd=tmp) as tui:
                tui.pump(1.5)
                tui.send_line("/set")          # prints the current settings
                tui.pump(1.0)
                tui.send_line("/set MAX_TOOL_ROUNDS=9")
                tui.pump(0.8)
                tui.send_line("/clear")        # fresh start: re-reads .env
                tui.pump(1.5)
                tui.send_line("/set")
                tui.pump(1.0)

        text = tui.text
        checks.expect_in(".env loaded", "Loaded .env from .env", text)
        # startup: the .env values must show, not the defaults (300/120)
        checks.expect_in("MAX_TOOL_ROUNDS from .env at startup",
                         "MAX_TOOL_ROUNDS = 7", text)
        checks.expect_in("TOOL_TIMEOUT from .env at startup",
                         "TOOL_TIMEOUT    = 42", text)
        # /clear reinstates the .env values (the runtime override is gone)
        tail = text.rsplit("MAX_TOOL_ROUNDS = ", 1)[-1]
        checks.check("/clear re-applies the .env settings",
                     tail.startswith("7"))
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())