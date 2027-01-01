#!/usr/bin/env python3
"""T05: a permanent HTTP 400 must not destroy the chat history.

Before the fix every 400 counted as "poisoned message": the client dropped
messages from msgs AND g_messages (up to 8), sending 5, 4, 3, 2, 1 messages
until the loaded history was gone. After the fix only parse/tokenize errors
heal, only messages of the running turn are dropped, and g_messages changes
only when a retry succeeds - so with a permanent 400 the history before the
turn stays byte-identical.
"""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30

MSGS = [
    {"role": "user", "content": "frage eins"},
    {"role": "assistant", "content": "antwort eins"},
    {"role": "user", "content": "frage zwei"},
    {"role": "assistant", "content": "antwort zwei"},
]


def main() -> int:
    checks = Checks()
    with Server("always400_server.py") as url:
        with tempfile.TemporaryDirectory() as tmp:
            os.makedirs(os.path.join(tmp, "chats"))
            state_path = os.path.join(tmp, "chats", "sess.json")
            with open(state_path, "w") as f:
                json.dump({"version": 1, "messages": MSGS}, f)
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        cwd=tmp) as tui:
                tui.pump(1.5)
                tui.send_line("/load chats/sess.json")
                tui.pump(1.5)
                tui.send_line("dritte frage")
                tui.pump(4.0)
                tui.send_line("/save")
                tui.pump(1.0)
            text = tui.text
            checks.expect_in("turn failed after the heal budget",
                             "Request failed", text)
            # the heal drops must not empty the in-memory history: /save has
            # something to save (before the fix the drops resized g_messages
            # down and /save reported "Nothing to save")
            checks.expect_not_in("history not emptied in memory",
                                 "Nothing to save", text)
            # the saved state must still hold the four original messages
            import glob
            saved = sorted(glob.glob(os.path.join(tmp, "chats", "**", "*.json"),
                                     recursive=True),
                           key=os.path.getmtime)[-1]
            with open(saved) as f:
                state = json.load(f)
            checks.check("save produced a new file", saved != state_path)
            checks.check("history intact after permanent 400",
                         state.get("messages") == MSGS)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())