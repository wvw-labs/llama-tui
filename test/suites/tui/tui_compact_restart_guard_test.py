#!/usr/bin/env python3
"""T07: a failed COMPACT=2 restart must not disable compaction for good.

compact_restart_session() sets g_compact_in_restart while it runs and only
cleared it on the success path. When the continuation prompt came back empty
(it returned false early), the flag stayed set: trim_history_if_needed()
then skipped every later turn, so the session ran without compaction until
restart. After the fix (RAII guard) the fallback repeats on every turn.
"""
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    with Server("compactfail_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.5)
            tui.send_line("go")
            tui.pump(3.0)
            tui.send_line("again")
            tui.pump(3.0)

        text = tui.text
        checks.expect_in("first turn answered", "done after round.", text)
        checks.expect_in("restart fell back once",
                         "Continuation prompt empty", text)
        # before the fix the flag stayed set and the second turn never
        # triggered the restart again
        checks.check("fallback repeats on the next turn (guard reset)",
                     text.count("Continuation prompt empty") >= 2)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())