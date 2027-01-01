#!/usr/bin/env python3
"""T17: a ThreadSanitizer run over a connect + chat turn comes up clean.

The races fixed here: g_server_tool_names (aux writes, worker reads), the
setenv/getenv pair around /clear, the SseStream err/status/thread_done fields
and the g_messages.size() read in the /compact message. This suite builds the
tsan target and runs a session through it.
"""
import os
import subprocess
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

ROOT = os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
TSAN_BIN = os.path.join(ROOT, "llama-tui-tsan")

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    r = subprocess.run(["make", "-C", ROOT, "tsan"], capture_output=True,
                       text=True, timeout=300)
    checks.check("tsan build", r.returncode == 0)
    if not os.path.exists(TSAN_BIN):
        print(r.stderr[-2000:])
        return checks.summary()

    with Server("mock_server.py") as url:
        with TuiApp("llama-tui-tsan", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(2.0)
            tui.send_line("hi")
            tui.pump(3.0)
            tui.send_line("/quit")
            tui.pump(1.0)
            text = tui.text

    checks.check("no ThreadSanitizer report",
                 "WARNING: ThreadSanitizer" not in text)
    checks.check("no data race summary",
                 "data race" not in text.lower())
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())