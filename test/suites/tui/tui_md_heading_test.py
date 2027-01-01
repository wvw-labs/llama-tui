#!/usr/bin/env python3
"""T21: the markdown re-import keeps content headings as content.

Every "## ..." line used to start a new message, so an answer containing
"## Zusammenfassung" split into a bogus role and the rest of the answer.
Only "## system|user|assistant|tool" separates messages now.
"""
import os
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30

MD = """## user
first question

## assistant
Here is the answer.

## Zusammenfassung
This heading is content, not a role.

## user
second question
"""


def main() -> int:
    checks = Checks()
    with Server("mock_server.py") as url:
        with tempfile.TemporaryDirectory() as tmp:
            md_path = os.path.join(tmp, "chat.md")
            with open(md_path, "w") as f:
                f.write(MD)
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        cwd=tmp) as tui:
                tui.pump(1.5)
                tui.send_line("/load " + md_path)
                tui.pump(1.5)
                text = tui.text

    # 3 role sections (the "## Zusammenfassung" line is content inside the
    # assistant message); before the fix it became a 4th, bogus role
    checks.expect_in("load reports 3 messages", "Loaded 3 messages", text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())