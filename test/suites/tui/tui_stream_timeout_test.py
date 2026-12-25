#!/usr/bin/env python3
"""Regression test for the chat stream idle timeout.

llama-server sends nothing while it processes a prompt and can stall
mid-stream (context shift, KV swap); like the webui the client must just
wait and only be governed by the overall SSE_TIMEOUT deadline - not by an
idle/low-speed timer. CONNECT_TIMEOUT is set to 1 s here so any leftover
idle-kill path would trip almost immediately; the mock stalls 5 s before
the first byte and 5 s mid-stream.
"""
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    with Server("slowstream_server.py", env={"PREFILL_SILENCE_S": "5"}) as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS, env={
                "LLAMA_TUI_CONNECT_TIMEOUT": "1"}) as tui:
            tui.pump(1.0)
            checks.expect_in("connected", "Connected", tui.text)
            tui.send_line("hello")
            tui.pump(7.5)  # 5 s of silence, then the answer streams in
            checks.expect_in("answer arrives after a silent prefill",
                             "slow stream ok", tui.text)
            checks.expect_not_in("no stream timeout during prefill silence",
                                 "Stream timeout", tui.text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())