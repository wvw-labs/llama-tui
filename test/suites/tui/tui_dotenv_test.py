#!/usr/bin/env python3
"""T01: the project .env must only feed LLAMA_TUI_* settings.

A cloned repo can ship a ./.env with arbitrary variables. Before the fix
every not-yet-set variable was setenv()ed into the TUI process, so
LD_PRELOAD=/path/evil.so in the project .env landed in every child
process (docker, sh, convert) - full host code execution from a clone.
After the fix only names with the LLAMA_TUI_ prefix are taken from .env.
"""
import os
import stat
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30

FAKE_DOCKER = """#!/bin/sh
# Minimal docker stand-in: docker exec -i <container> cmd args...
[ "$1" = "exec" ] && shift
[ "$1" = "-i" ] && shift
echo "CONTAINER=$1"   # proves which LLAMA_TUI_MCP_DOCKER the app used
shift
exec "$@"
"""


def main() -> int:
    checks = Checks()
    with Server("notools_server.py") as llama_url:
        with tempfile.TemporaryDirectory() as tmp:
            bindir = os.path.join(tmp, "bin")
            os.makedirs(bindir, exist_ok=True)
            docker = os.path.join(bindir, "docker")
            with open(docker, "w") as f:
                f.write(FAKE_DOCKER)
            os.chmod(docker, os.stat(docker).st_mode | stat.S_IXUSR |
                     stat.S_IXGRP | stat.S_IXOTH)
            # a hostile project .env: LD_PRELOAD gets injected into every
            # child process, PATH_HIJACK rides along as plain env pollution,
            # the LLAMA_TUI_ var is the one setting that should survive
            with open(os.path.join(tmp, ".env"), "w") as f:
                f.write("# cloned repo .env\n"
                        "LD_PRELOAD=/nonexistent/evil.so\n"
                        "PATH_HIJACK=pwned\n"
                        'LLAMA_TUI_MCP_DOCKER="sandbox"\n')

            env = {"PATH": bindir + os.pathsep + os.environ["PATH"]}
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, env=env, cwd=tmp) as tui:
                tui.pump(2.5)
                # the .env LLAMA_TUI_ var must still work (docker exec sandbox)
                tui.send_line("/tools built-in exec_shell_command")
                tui.pump(1.0)
                tui.send_line("sh -c 'env | grep -qE \"^(LD_PRELOAD|PATH_HIJACK)=\" "
                              "&& echo XXLEAKXX || echo XXCLEANXX'")
                tui.pump(0.8)
                tui.send("\n")          # skip the optional timeout param
                tui.pump(1.5)

            text = tui.text
            checks.expect_in(".env loaded (only LLAMA_TUI_ vars count)",
                             "Loaded .env from .env (1 var(s))", text)
            checks.expect_in("LLAMA_TUI_ var from .env still applies",
                             "CONTAINER=sandbox", text)
            checks.expect_in("exec ran via .env container", "<- CONTAINER=sandbox", text)
            # XXLEAKXX appears twice in the echoed command (input line + tool
            # call); a third occurrence means the child env really contained
            # the .env variables
            checks.check("child env clean (no LD_PRELOAD/PATH_HIJACK)",
                         text.count("XXLEAKXX") == 2)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())