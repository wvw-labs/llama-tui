#!/usr/bin/env python3
"""Test for the thinking-loop guard.

loopreason_server streams reasoning that cycles through six sentences and
never reaches an answer. The guard must:
  1. detect the repetition and cut the reasoning off (info line on screen),
  2. send the nudge "Genug nachgedacht, jetzt wird gearbeitet." in a
     follow-up request (the mock only answers properly when it sees it),
  3. then let the direct answer through.
"""
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    with Server("loopreason_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)
            tui.send_line("go")
            # Loop phase trips after ~24 units (~0.3 s) + abort polling
            # (200 ms slices) + the follow-up round.
            tui.pump(5.0)

        text = tui.text
        checks.expect_in("loop guard announced", "Thinking loop detected", text)
        checks.expect_in("model nudged and answered directly",
                         "direct answer after nudge", text)
        checks.check("looping reasoning was cut off (no LOOP-ANSWER-NEVER-SEEN)",
                     "LOOP-ANSWER-NEVER-SEEN" not in text)
        checks.check("nudge reached the model (no NUDGE-MISSING)",
                     "NUDGE-MISSING" not in text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())