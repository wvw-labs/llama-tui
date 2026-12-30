#!/usr/bin/env python3
"""Logging: LLAMA_TUI_LOG sinks (file / stderr / off), default location under
XDG_STATE_HOME, -v/-vv verbosity (TRACE adds the SSE wire dump), and the
content of the log: startup, turn start/end, tool calls.
"""
import os
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp


def main() -> int:
    checks = Checks()
    with Server("mock_server.py") as url:
        with tempfile.TemporaryDirectory() as tmp:
            log = os.path.join(tmp, "ll.log")

            # ---- default level INFO to an explicit file, headless turn
            env = {"LLAMA_TUI_LOG": log, "LLAMA_TUI_URL": url,
                   "XDG_STATE_HOME": tmp + "/state"}
            with TuiApp("llama-tui-dynamic", args=["-p", "hi"], cols=100,
                        rows=30, env=env, cwd=tmp) as tui:
                tui.pump(4.0)
            body = open(log).read() if os.path.exists(log) else ""
            checks.expect_in("startup line", "startup: url=", body)
            checks.expect_in("turn start", "turn start: messages=1", body)
            checks.expect_in("tool call logged", "tool: get_time", body)
            checks.expect_in("turn end", "turn end: completed=1", body)
            checks.check("no wire dump at INFO", "sse data:" not in body)

            # ---- -vv adds the SSE wire dump
            log2 = os.path.join(tmp, "ll2.log")
            env2 = {"LLAMA_TUI_LOG": log2, "LLAMA_TUI_URL": url}
            with TuiApp("llama-tui-dynamic", args=["-vv", "-p", "hi"], cols=100,
                        rows=30, env=env2, cwd=tmp) as tui:
                tui.pump(4.0)
            body2 = open(log2).read() if os.path.exists(log2) else ""
            checks.expect_in("wire dump at TRACE", "sse data:", body2)

            # ---- default location: XDG_STATE_HOME/llama-tui/llama-tui.log
            env5 = {"LLAMA_TUI_URL": url, "XDG_STATE_HOME": tmp + "/state"}
            with TuiApp("llama-tui-dynamic", args=["-p", "hi"], cols=100,
                        rows=30, env=env5, cwd=tmp) as tui:
                tui.pump(4.0)
            default_log = os.path.join(tmp, "state", "llama-tui", "llama-tui.log")
            checks.check("default log path created", os.path.exists(default_log))

            # ---- stderr sink: log lines on stderr in headless mode
            env3 = {"LLAMA_TUI_LOG": "stderr", "LLAMA_TUI_URL": url}
            with TuiApp("llama-tui-dynamic", args=["-p", "hi"], cols=100,
                        rows=30, env=env3, cwd=tmp) as tui:
                tui.pump(4.0)
                checks.expect_in("stderr sink", "turn start:", tui.text)

            # ---- commands and UI events land in the log (pty run)
            log6 = os.path.join(tmp, "ll6.log")
            env6 = {"LLAMA_TUI_LOG": log6, "LLAMA_TUI_URL": url}
            with TuiApp("llama-tui-dynamic", args=["-v"], cols=100, rows=30,
                        env=env6, cwd=tmp) as tui:
                tui.pump(2.0)
                tui.send_line("/props")
                tui.pump(1.0)
                tui.send_line("/set COMPACT=1")
                tui.pump(0.5)
                tui.send_line("hi")   # tool round -> tool/toolres events
                tui.pump(2.5)
            body6 = open(log6).read() if os.path.exists(log6) else ""
            checks.expect_in("command logged", "command: /props", body6)
            checks.expect_in("command logged (set)", "command: /set COMPACT=1", body6)
            checks.expect_in("event logged (tool)", "event tool:", body6)
            checks.expect_in("event logged (toolres)", "event toolres:", body6)

            # ---- off: no file at the default path
            env4 = {"LLAMA_TUI_LOG": "off", "LLAMA_TUI_URL": url,
                    "XDG_STATE_HOME": tmp + "/state2"}
            with TuiApp("llama-tui-dynamic", args=["-p", "hi"], cols=100,
                        rows=30, env=env4, cwd=tmp) as tui:
                tui.pump(4.0)
            checks.check("off: no default log",
                         not os.path.exists(os.path.join(tmp, "state2",
                                                         "llama-tui",
                                                         "llama-tui.log")))

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())