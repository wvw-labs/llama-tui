#!/usr/bin/env python3
"""Logging: LLAMA_TUI_LOG sinks (file / stderr / off), default location under
XDG_STATE_HOME, -v/-vv verbosity (TRACE adds the SSE wire dump), and the
content of the log: startup, turn start/end, tool calls.
"""
import os
import sys
import tempfile
from urllib.parse import urlparse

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
            checks.expect_in("turn duration", "duration=", body)
            checks.expect_in("session uptime", "session end: uptime=", body)
            checks.check("no wire dump at INFO", "sse data:" not in body)

            # ---- T13: -v (DEBUG) logs the http.cpp lines too. Before the
            # ODR fix the header's anonymous namespace gave http.cpp its own
            # State (level INFO, never inited) and its DEBUG lines vanished.
            log_v = os.path.join(tmp, "llv.log")
            envv = {"LLAMA_TUI_LOG": log_v, "LLAMA_TUI_URL": url}
            with TuiApp("llama-tui-dynamic", args=["-p", "hi", "-v"], cols=100,
                        rows=30, env=envv, cwd=tmp) as tui:
                tui.pump(4.0)
            bodyv = open(log_v).read() if os.path.exists(log_v) else ""
            checks.expect_in("T13: http.cpp DEBUG line present", "http GET", bodyv)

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
                tui.send_line("/run queued-prompt")
                tui.pump(2.5)
            body6 = open(log6).read() if os.path.exists(log6) else ""
            checks.expect_in("command logged", "command: /props", body6)
            checks.expect_in("command logged (set)", "command: /set COMPACT=1", body6)
            checks.expect_in("event logged (tool)", "event tool:", body6)
            checks.expect_in("event logged (toolres)", "event toolres:", body6)
            checks.expect_in("queue push logged", "queue: queued", body6)
            checks.expect_in("queue run logged", "queue: running", body6)

            # ---- tool timeout: TOOL_TIMEOUT=1 + a slow command -> WARN line
            bindir = os.path.join(tmp, "bin")
            os.makedirs(bindir, exist_ok=True)
            docker = os.path.join(bindir, "docker")
            with open(docker, "w") as f:
                f.write("#!/bin/sh\nshift; shift\n[ \"$1\" = -i ] && shift\nshift\nexec \"$@\"\n")
            os.chmod(docker, 0o755)
            log7 = os.path.join(tmp, "ll7.log")
            with Server("notools_server.py") as url7:
                env7 = {"LLAMA_TUI_LOG": log7, "LLAMA_TUI_URL": url7,
                    "LLAMA_TUI_TOOL_TIMEOUT": "1",
                        "LLAMA_TUI_MCP_DOCKER": "sandbox",
                        "PATH": bindir + os.pathsep + os.environ["PATH"]}
                with TuiApp("llama-tui-dynamic", cols=100, rows=30, env=env7,
                            cwd=tmp) as tui:
                    tui.pump(2.0)
                    tui.send_line("/tools built-in exec_shell_command")
                    tui.pump(0.8)
                    tui.send_line("sleep 3")
                    tui.pump(0.5)
                    tui.send("\n")   # skip the optional timeout param
                    tui.pump(4.0)
            body7 = open(log7).read() if os.path.exists(log7) else ""
            checks.expect_in("tool timeout logged", "tool timeout:", body7)

            # ---- T02: API key never in plaintext, log file 0600, URL secrets masked
            log8 = os.path.join(tmp, "ll8.log")
            env8 = {"LLAMA_TUI_LOG": log8, "LLAMA_TUI_URL": url}
            with TuiApp("llama-tui-dynamic", args=["-vvv"], cols=100, rows=30,
                        env=env8, cwd=tmp) as tui:
                tui.pump(2.0)
                tui.send_line("/set API_KEY=sk-SECRET123")
                tui.pump(0.5)
                tui.send_line("/props")
                tui.pump(1.0)
            body8 = open(log8).read() if os.path.exists(log8) else ""
            checks.expect_in("masked set command logged", "/set API_KEY=****", body8)
            checks.check("api key not in log (-vvv)", "sk-SECRET123" not in body8)
            checks.check("log file mode 0600",
                         (os.stat(log8).st_mode & 0o777) == 0o600)

            # URL userinfo + query token masked in logged URLs
            log9 = os.path.join(tmp, "ll9.log")
            parsed = urlparse(url)
            uurl = "%s://%s:SECRETU@%s:%d%s?token=SECRETQ" % (
                parsed.scheme, "user", parsed.hostname, parsed.port, parsed.path)
            env9 = {"LLAMA_TUI_LOG": log9, "LLAMA_TUI_URL": uurl}
            with TuiApp("llama-tui-dynamic", args=["-p", "hi"], cols=100,
                        rows=30, env=env9, cwd=tmp) as tui:
                tui.pump(4.0)
            body9 = open(log9).read() if os.path.exists(log9) else ""
            checks.expect_in("url userinfo masked", "user:***@", body9)
            checks.check("url password not in log", "SECRETU" not in body9)
            checks.check("url query token not in log", "SECRETQ" not in body9)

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