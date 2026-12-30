#!/usr/bin/env python3
"""Regression test for the media-marker wedge (llama.cpp issues #27249,
#21955, #25285).

The server publishes a randomized media_marker via /props. An agent that
curls /props as a tool call gets the marker inside the tool result; if that
raw marker reaches the next request, llama-server rejects it permanently
with HTTP 400 "Failed to tokenize prompt" - and dropping messages never
helps, because the model re-issues the same curl. The client must scrub
media markers from tool results and outgoing message text, so the turn
completes without a single 400."""
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    with Server("mediamarker_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)
            checks.expect_in("connected", "Connected", tui.text)

            # tool-call round: the tool result quotes the server's marker
            tui.send_line("check the server props")
            tui.pump(3.0)
            checks.expect_in("tool round answered", "answer 1", tui.text)
            checks.expect_in("marker scrubbed from tool result",
                             "[media-marker]", tui.text)
            checks.expect_not_in("no raw marker left on screen",
                                 "<__media_zz9x11__>", tui.text)
            checks.expect_not_in("no tokenize error",
                                 "Failed to tokenize prompt", tui.text)
            checks.expect_not_in("no message drops",
                                 "dropped the newest message", tui.text)
            checks.check("turn did not fail",
                         "Request failed" not in tui.text)

            # second turn: the marker-free history must keep working
            tui.send_line("and again")
            tui.pump(2.0)
            checks.expect_in("second turn answered", "answer 2", tui.text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())