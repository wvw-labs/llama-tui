#!/usr/bin/env python3
"""T19: non-streaming LLM requests (the COMPACT=3 summary) use SSE_TIMEOUT.

http_request() used the passed timeout for the idle deadline; the summary ran
with TOOL_TIMEOUT (1 s in this test) and died before the slow mock answered.
Now the summary/resume requests run with SSE_TIMEOUT (30 s).
"""
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    with Server("slowllm_server.py", env={"DELAY_SECS": "3"}) as url:
        env = {"LLAMA_TUI_TOOL_TIMEOUT": "1",
               "LLAMA_TUI_SSE_TIMEOUT": "30",
               "LLAMA_TUI_COMPACT": "3"}
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                    env=env) as tui:
            tui.pump(1.5)
            # a history big enough for the tiny n_ctx (20) to trim something
            for msg in ["hello one", "hello two", "hello three", "hello four"]:
                tui.send_line(msg)
                tui.pump(0.6)
            tui.send_line("/compact")
            tui.pump(6.0)
            text = tui.text

    # the summary itself lands in the history (system message), not on screen;
    # the info line reports the summarized compaction
    checks.expect_in("slow summary applied", "summarized and dropped", text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())