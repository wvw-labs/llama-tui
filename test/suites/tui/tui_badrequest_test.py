#!/usr/bin/env python3
"""Regression test for bad-request self-healing.

badrequest_server rejects requests in llama-server style:
- POISON in the body  -> HTTP 400, nlohmann empty-input parse error
- MALFORMED in the body -> HTTP 500, missing-closing-quote parse error
- history ending with an assistant(tool_calls) message -> HTTP 400
  "Cannot continue an assistant message that contains tool calls."

The tool-call flow produces the hard case: the poisoned tool result is
dropped, which leaves the dangling assistant message behind - the client
must drop that too (or avoid it pre-emptively) and still answer, instead of
leaving the session broken until /clear."""
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    with Server("badrequest_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)
            checks.expect_in("connected", "Connected", tui.text)

            # turn 1: tool call round, then a plain answer
            tui.send_line("hello")
            tui.pump(2.0)
            checks.expect_in("tool round answered", "answer 1", tui.text)

            # turn 2: the tool result carries POISON -> 400; dropping it
            # leaves a dangling assistant(tool_calls) -> "Cannot continue";
            # both must be dropped and the turn must still answer
            tui.send_line("work")
            tui.pump(3.0)
            checks.expect_in("dangling tool_calls drop announced",
                             "Dropped dangling assistant message", tui.text)
            checks.expect_in("poisoned turn answered", "answer 2", tui.text)
            checks.check("no permanent failure",
                         "Request failed" not in tui.text)

            # malformed body reported as HTTP 500: same self-healing
            tui.send_line("tell me MALFORMED")
            tui.pump(2.0)
            checks.expect_in("500 retry answered", "answer 3", tui.text)

        # permanent 400 on every tool-result request: the model re-issues the
        # same tool call after each drop, so the drop budget must be turn-wide
        # and end the turn instead of looping until the tool-round limit
        with Server("persist400_server.py") as url400:
            with TuiApp("llama-tui-dynamic", url=url400, cols=COLS, rows=ROWS) as tui:
                tui.pump(1.0)
                tui.send_line("what time is it")
                tui.pump(4.0)
                import re
                # the raw PTY output contains screen redraws, so count the
                # unique retry numbers instead of message occurrences
                nums = [int(m) for m in re.findall(r"retrying \((\d+)/8\)", tui.text)]
                checks.check("drop budget bounds the retries (<=8)",
                             bool(nums) and max(nums) <= 8)
                checks.check("turn ends with a failure",
                             "Request failed" in tui.text)
                checks.check("no tool-round-limit runaway",
                             "Tool round limit" not in tui.text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())