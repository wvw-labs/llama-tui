#!/usr/bin/env python3
"""T11: errors mid-stream and truncated streams are reported.

A `data: {"error": ...}` chunk has no choices and used to be ignored - the
turn counted as successful with an empty answer (headless: empty output,
exit 0). A stream that closes without [DONE] was silently accepted too.
"""
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def phase(mode, checks, label, expect):
    with Server("streamerr_server.py", env={"STREAM_MODE": mode}) as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.5)
            tui.send_line("hello")
            tui.pump(3.0)
            text = tui.text
    checks.expect_in(label, expect, text)


def main() -> int:
    checks = Checks()
    phase("error", checks, "mid-stream error reported",
          "server exploded mid-stream")
    phase("truncated", checks, "truncated stream reported",
          "Stream ended without [DONE] (truncated)")
    phase("ok", checks, "healthy stream unaffected", "partial answer.")
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())