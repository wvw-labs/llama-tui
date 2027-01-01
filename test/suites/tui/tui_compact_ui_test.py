#!/usr/bin/env python3
"""T18: the UI stays responsive while COMPACT=3 summarizes.

compact_messages() ran the LLM request with g_msg_mtx held - the UI froze
(send, /save, /load, even CTRL+C). Now the history is snapshotted, the
summary runs without the lock, and the result is applied only if the history
did not change in the meantime.
"""
import json
import os
import sys
import time

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


class Handler:
    pass


def main() -> int:
    checks = Checks()
    # a chat mock whose non-streaming summary takes 3 s
    with Server("slowllm_server.py", env={"DELAY_SECS": "3"}) as url:
        env = {"LLAMA_TUI_COMPACT": "3"}
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                    env=env) as tui:
            tui.pump(1.5)
            for msg in ["alpha one", "alpha two", "alpha three", "alpha four"]:
                tui.send_line(msg)
                tui.pump(0.5)
            tui.send_line("/compact")
            time.sleep(1.0)  # the summary is in flight now
            # the UI must answer while the lock-free summary runs
            tui.send_line("/help")
            tui.pump(0.8)
            text = tui.text
            checks.check("UI answered during compaction",
                         "Keys:" in text or "/quit" in text)
            tui.pump(4.0)
            text = tui.text

    checks.expect_in("compaction finished after the summary",
                     "summarized and dropped", text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())