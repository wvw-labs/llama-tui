#!/usr/bin/env python3
"""Regression test for bad-request self-healing.

badrequest_server rejects every request whose body contains a poison marker:
POISON -> HTTP 400 with an nlohmann parse error, MALFORMED -> HTTP 500 with
a missing-closing-quote error (llama-server reports a malformed body as 500
when it never reaches the JSON parser). The client must drop the poisoned
message, retry and answer - and the session must keep working afterwards,
not stay broken until /clear."""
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

            # clean first turn
            tui.send_line("hello")
            tui.pump(1.5)
            checks.expect_in("first turn answered", "answer 1", tui.text)

            # poisoned turn: the request carries POISON -> HTTP 400 parse
            # error; the client must drop the message and retry
            tui.send_line("tell me POISON")
            tui.pump(2.0)
            checks.expect_in("drop announced",
                             "dropped the newest message", tui.text)
            checks.expect_in("retry answered", "answer 2", tui.text)
            checks.check("no permanent failure",
                         "Request failed: HTTP 400" not in tui.text)

            # the session keeps working: a later clean turn is answered
            tui.send_line("again")
            tui.pump(1.5)
            checks.expect_in("chat not permanently broken",
                             "answer 3", tui.text)

            # malformed body reported as HTTP 500 (missing closing quote):
            # same self-healing must kick in
            tui.send_line("tell me MALFORMED")
            tui.pump(2.0)
            checks.expect_in("500 drop announced",
                             "dropped the newest message", tui.text)
            checks.expect_in("500 retry answered", "answer 4", tui.text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())