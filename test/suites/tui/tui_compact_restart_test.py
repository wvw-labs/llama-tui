#!/usr/bin/env python3
"""The /compact session restart at the context threshold: the model documents
the state in TODO.md (built-in write_file via docker), writes a continuation
prompt, and llama-tui clears the session and continues with that prompt.
COMPACT_RESTART=0 falls back to plain trimming.
"""
import os
import stat
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 40

FAKE_DOCKER = """#!/bin/sh
shift            # docker
shift            # exec
[ "$1" = "-i" ] && shift
shift            # container name
exec "$@"
"""


def run(tmp, env_extra, checks, prefix):
    with Server("rounds_server.py") as url:
        bindir = os.path.join(tmp, prefix + "_bin")
        os.makedirs(bindir, exist_ok=True)
        docker = os.path.join(bindir, "docker")
        with open(docker, "w") as f:
            f.write(FAKE_DOCKER)
        os.chmod(docker, os.stat(docker).st_mode | stat.S_IXUSR |
                 stat.S_IXGRP | stat.S_IXOTH)
        env = {"PATH": bindir + os.pathsep + os.environ["PATH"],
               "LLAMA_TUI_MCP_DOCKER": "sandbox", "LLAMA_TUI_URL": url}
        env.update(env_extra)
        cwd = os.path.join(tmp, prefix)
        os.makedirs(cwd, exist_ok=True)
        with TuiApp("llama-tui-dynamic", cols=COLS, rows=ROWS, env=env,
                    cwd=cwd) as tui:
            tui.pump(2.0)
            tui.send_line("go")
            tui.pump(25.0)
            return tui.text, os.path.join(cwd, "TODO.md")


def main() -> int:
    checks = Checks()
    with tempfile.TemporaryDirectory() as tmp:
        # ---- restart on (default): TODO.md written, session restarted
        text, todo = run(tmp, {}, checks, "a")
        checks.expect_in("restart announced", "Session restarted", text)
        checks.expect_in("continuation prompt shown", "CWD=/work", text)
        checks.check("TODO.md written", os.path.exists(todo))
        if os.path.exists(todo):
            body = open(todo).read()
            checks.expect_in("TODO.md has bullets", "- finish the parser", body)
            checks.expect_in("TODO.md short bullets", "- write tests", body)
        checks.check("two turns ran (original + resumed)",
                     text.count("done after") >= 2)

        # ---- restart off: plain trimming, no TODO.md
        text2, todo2 = run(tmp, {"LLAMA_TUI_COMPACT_RESTART": "0"}, checks, "b")
        checks.check("restart off: no TODO.md", not os.path.exists(todo2))
        checks.expect_in("restart off: no restart line", "done after", text2)
        checks.check("restart off: single turn", text2.count("done after") == 1)

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())