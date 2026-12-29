#!/usr/bin/env python3
"""Tests for context compaction.

1. ctxexhaust_server rejects a request as context-exhausted (HTTP 400):
   the client must drop old messages, retry and get an answer - not just
   show "Request failed".
2. ctxtrim_server has a tiny context (n_ctx=512) and always reports a
   prompt_n above the 80% threshold: after each turn the history must be
   compacted (old messages dropped), so the request sizes in the capture
   stop growing.
"""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30
MSG = "x" * 600  # long enough that the 921-char budget keeps ~2 messages


def main() -> int:
    checks = Checks()

    # --- 1. server-side context exhaustion -> trim + retry ----------------
    # LLAMA_TUI_COMPACT_RESTART=0: this suite tests the mid-round trim+retry
    # and the plain end-of-turn trimming; the session restart at the
    # threshold is covered by tui_compact_restart_test.py.
    with Server("ctxexhaust_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                    env={"LLAMA_TUI_COMPACT_RESTART": "0"}) as tui:
            tui.pump(1.0)
            for _ in range(3):
                tui.send_line(MSG)
                tui.pump(2.0)

        text = tui.text
        checks.expect_in("context exhaustion announced",
                         "Context exhausted - dropped", text)
        checks.expect_in("round retried and answered",
                         "recovered after trim", text)
        checks.check("no raw request failure",
                     "Request failed: HTTP 400" not in text)

    # --- 2. end-of-turn compaction with a tiny context --------------------
    with tempfile.TemporaryDirectory() as tmp:
        cap = os.path.join(tmp, "capture.jsonl")
        env = {"CONTEXT_CAPTURE": cap, "LLAMA_TUI_COMPACT_RESTART": "0"}
        with Server("ctxtrim_server.py", env=env) as url:
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
                tui.pump(1.0)
                for _ in range(4):
                    tui.send_line(MSG)
                    tui.pump(2.0)

        checks.expect_in("compaction announced", "Context limit reached", tui.text)

        counts = []
        with open(cap, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line:
                    counts.append(len(json.loads(line)["messages"]))
        # Without compaction the requests would grow: [1, 3, 5, 7].
        # With it: turn 1 -> [u1]; turn 2 -> [u1,a1,u2]; after turn 2 the
        # history is trimmed to [a1,u2,a2] (the 921-char budget keeps ~3
        # messages), so turns 3+ stay at 4 messages.
        checks.check(f"history compacted between turns (request sizes {counts})",
                     counts == [1, 3, 4, 4])

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())