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
    # LLAMA_TUI_COMPACT=1 (simple): this suite tests the mid-round trim+retry
    # and the plain end-of-turn trimming; the session restart at the
    # threshold is covered by tui_compact_restart_test.py.
    with Server("ctxexhaust_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                    env={"LLAMA_TUI_COMPACT": "1"}) as tui:
            tui.pump(1.0)
            # distinct messages: an identical resend replaces the previous
            # identical turn (see the resend fix), so the history only grows
            # with distinct texts
            for i in range(3):
                tui.send_line(MSG + str(i))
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
        env = {"CONTEXT_CAPTURE": cap}
        with Server("ctxtrim_server.py", env=env) as url:
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        env={"LLAMA_TUI_COMPACT": "1"}) as tui:
                tui.pump(1.0)
                for i in range(4):
                    tui.send_line(MSG + str(i))
                    tui.pump(2.0)

        counts = []
        with open(cap, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line:
                    counts.append(len(json.loads(line)["messages"]))
        # trim_messages only kicks in from 4 messages on and keeps the tail
        # within the ~921-char budget (here: ~2 messages), so the history
        # oscillates instead of growing unbounded: t1 [u1] (1), t2 [u1,a1,u2]
        # (3), trim -> t3 [.., u3] (4), trim -> t4 [.., u4] (4), ...
        checks.check(f"history trimmed between turns (request sizes {counts})",
                     counts == [1, 3, 4, 4])

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())