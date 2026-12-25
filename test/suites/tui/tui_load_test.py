#!/usr/bin/env python3
"""Tests session resume: /save writes a .json state file next to the .md
export, and --load (startup) / /load (runtime) bring a session back - from
the JSON state file as well as from the markdown export.
"""
import glob
import json
import os
import re
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30

STATE_RE = re.compile(r"State: (chats/\S+\.json)")


def latest(tmp, pattern):
    files = sorted(glob.glob(os.path.join(tmp, pattern)),
                   key=os.path.getmtime)
    return files[-1] if files else None


def main() -> int:
    checks = Checks()

    with tempfile.TemporaryDirectory() as tmp:
        with Server("mock_server.py") as url:
            # --- save a session: two turns, then /save
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        cwd=tmp) as tui:
                tui.pump(1.0)
                tui.send_line("first question")
                tui.pump(2.0)
                tui.send_line("second question")
                tui.pump(2.0)
                tui.send_line("/save")
                tui.pump(0.5)
                screen = tui.screen_text()
                checks.expect_in("/save: state file announced",
                                 "State: chats/", screen)
                md_path = latest(tmp, "chats/*/*.md")
                checks.check("/save: markdown written", md_path is not None)

            state_path = latest(tmp, "chats/*/*.json")
            checks.check("/save: json state written", state_path is not None)
            if not state_path:
                return checks.summary()

            with open(state_path, encoding="utf-8") as f:
                state = json.load(f)
            checks.check("state file: messages array",
                         isinstance(state.get("messages"), list) and
                         len(state["messages"]) == 8)
            roles = [m.get("role") for m in state["messages"]]
            checks.check("state file: roles in order",
                         roles[:4] == ["user", "assistant", "tool", "assistant"] and
                         len(roles) == 8)

            # --- resume at startup via --load <json>
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        args=["--load", state_path]) as tui:
                tui.pump(1.0)
                checks.expect_in("--load: loaded announced",
                                 "Loaded 8 messages from", tui.screen_text())
                # the resumed history is used: the next turn works and the
                # request carries the old messages
                tui.send_line("and now?")
                tui.pump(2.0)
                checks.expect_in("--load: turn answered",
                                 "The server time is now.", tui.screen_text())

            # --- resume at runtime via /load (json and md)
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        cwd=tmp) as tui:
                tui.pump(1.0)
                tui.send_line("/load " + state_path)
                tui.pump(0.5)
                checks.expect_in("/load json: loaded announced",
                                 "Loaded 8 messages from", tui.screen_text())

                tui.send_line("/clear")
                tui.pump(0.3)
                tui.send_line("/load " + md_path)
                tui.pump(0.5)
                screen = tui.screen_text()
                checks.expect_in("/load md: loaded announced",
                                 "Loaded 8 messages from", screen)
                # markdown round trip kept the tool structure
                tui.send_line("continue")
                tui.pump(2.0)
                checks.expect_in("/load md: turn answered",
                                 "The server time is now.",
                                 tui.screen_text())

                # bad path
                tui.send_line("/load /nonexistent/file.json")
                tui.pump(0.5)
                checks.expect_in("/load bad path: error",
                                 "/load: cannot read", tui.screen_text())

                # no argument -> usage
                tui.send_line("/load")
                tui.pump(0.4)
                checks.expect_in("/load without argument: usage shown",
                                 "Usage: /load <path>", tui.screen_text())

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())