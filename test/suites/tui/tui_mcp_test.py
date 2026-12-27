#!/usr/bin/env python3
"""Test for the mcp.json MCP support.

- http server (type "http", streamable HTTP): tools listed, tool called.
- sse server (type inferred from the "/sse" URL, HTTP+SSE transport):
  tools listed, tool called.
- stdio servers (type "stdio"): always per call in a fresh process inside
  the LLAMA_TUI_MCP_DOCKER container (`docker exec -i <container> ...`,
  tested here with a fake docker on PATH). Without the env var the stdio
  servers refuse to run (second run): llama-tui never runs them directly
  on the host.
- /mcp lists the configured servers; /mcp reload re-reads mcp.json.
"""
import json
import os
import stat
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

MOCKS = os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..", "mocks"))
COLS, ROWS = 100, 30

FAKE_DOCKER = """#!/bin/sh
# Minimal docker stand-in for `docker exec -i <container> [-e K=V] cmd args...`
# Appends every invocation's argv to $FAKE_DOCKER_LOG so the test can
# verify what llama-tui passed (container, -e env pairs, command).
if [ -n "$FAKE_DOCKER_LOG" ]; then echo "$@" >> "$FAKE_DOCKER_LOG"; fi
shift            # docker
shift            # exec
[ "$1" = "-i" ] && shift
shift            # container name
while [ $# -gt 0 ]; do
  case "$1" in
    -e*) shift ;;
    *) break ;;
  esac
done
exec "$@"
"""


def write_config(tmp, llama_url, mcp_url, sse_url):
    stdio_script = os.path.join(MOCKS, "mcp_stdio_server.py")
    config = {"mcpServers": {
        "demo": {"type": "http", "url": mcp_url + "/mcp"},
        # no "type": the URL ends in /sse -> SSE transport (the standard)
        "live": {"url": sse_url + "/sse"},
        "calc": {"command": sys.executable, "args": [stdio_script],
                 "env": {"MOCK_VAR": "1"}},
    }}
    with open(os.path.join(tmp, "mcp.json"), "w") as f:
        json.dump(config, f)


def main() -> int:
    checks = Checks()
    with Server("mock_server.py") as llama_url, \
         Server("mcp_http_server.py") as mcp_url, \
         Server("mcp_sse_server.py") as sse_url:
        with tempfile.TemporaryDirectory() as tmp:
            # fake docker so the docker-exec path is exercised without docker
            bindir = os.path.join(tmp, "bin")
            os.makedirs(bindir, exist_ok=True)
            docker = os.path.join(bindir, "docker")
            with open(docker, "w") as f:
                f.write(FAKE_DOCKER)
            os.chmod(docker, os.stat(docker).st_mode | stat.S_IXUSR |
                     stat.S_IXGRP | stat.S_IXOTH)
            write_config(tmp, llama_url, mcp_url, sse_url)

            # --- run 1: LLAMA_TUI_MCP_DOCKER set -> stdio via docker exec
            docker_log = os.path.join(tmp, "docker-argv.log")
            env = {"PATH": bindir + os.pathsep + os.environ["PATH"],
                   "LLAMA_TUI_MCP_DOCKER": "mcp-sandbox",
                   "FAKE_DOCKER_LOG": docker_log}
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, env=env, cwd=tmp) as tui:
                tui.pump(3.0)
                tui.send_line("/tools")
                tui.pump(3.0)
                tui.send_line("/tools demo")
                tui.pump(2.0)
                tui.send_line("/tools live")
                tui.pump(2.0)
                tui.send_line("/tools live greet")
                tui.pump(1.5)
                tui.send_line("World")
                tui.pump(2.5)
                tui.send_line("/tools demo add")
                tui.pump(2.0)
                tui.send_line("2")
                tui.pump(1.0)
                tui.send_line("40")
                tui.pump(2.0)
                tui.send_line("/tools calc echo")
                tui.pump(2.0)
                tui.send_line("hello mcp")
                tui.pump(2.5)
                # isError result from the http server
                tui.send_line("/tools demo fail")
                tui.pump(1.5)
                tui.send_line("/mcp")
                tui.pump(1.5)
                tui.send_line("/mcp reload")
                tui.pump(1.5)

            text = tui.text
            checks.expect_in("startup: config announced", "MCP: 3 server(s) from", text)
            checks.expect_in("level 1: http server listed", "demo (3 tools)", text)
            checks.expect_in("level 1: sse server listed", "live (2 tools)", text)
            checks.expect_in("level 1: stdio server listed", "calc (2 tools)", text)
            checks.expect_in("level 2: http server tools", "demo_add [mcp]", text)
            checks.expect_in("level 2: http server tool desc", "Add two integers.", text)
            checks.expect_in("level 2: sse server tools", "live_greet [mcp]", text)
            checks.expect_in("sse call: param asked", "name (string, required)", text)
            checks.expect_in("sse call: executed",
                             'Tool call: live.live_greet {"name":"World"}', text)
            checks.expect_in("sse call: result", "<- Hello, World!", text)
            checks.expect_in("http call: params asked", "a (integer, required)", text)
            checks.expect_in("http call: executed",
                             'Tool call: demo.demo_add {"a":2,"b":40}', text)
            checks.expect_in("http call: result", "<- 42", text)
            checks.expect_in("docker stdio call: executed",
                             'Tool call: calc.calc_echo {"text":"hello mcp"}', text)
            checks.expect_in("docker stdio call: result", "echo: hello mcp", text)
            checks.expect_in("isError result shown", "<- Error: boom", text)
            checks.expect_in("/mcp: http target", "demo (http)  -  " + mcp_url + "/mcp", text)
            checks.expect_in("/mcp: stdio target shows container",
                             "calc (stdio)  -  docker exec mcp-sandbox: ", text)
            checks.expect_in("/mcp reload", "MCP: 3 server(s) from", text)
            checks.expect_in("/mcp: sse target", "live (sse)  -  " + sse_url + "/sse", text)
            # the env pair really reached docker exec
            with open(docker_log) as f:
                argv_log = f.read()
            checks.expect_in("docker exec: env passed", "-eMOCK_VAR=1", argv_log)
            checks.expect_in("docker exec: container passed", "mcp-sandbox", argv_log)

            # --- run 2: no LLAMA_TUI_MCP_DOCKER -> stdio servers refuse
            # (they never run directly on the host); http/sse still work.
            # Config rewritten with an explicit "type": "sse".
            config2 = {"mcpServers": {
                "demo": {"type": "http", "url": mcp_url + "/mcp"},
                "live": {"type": "sse", "url": sse_url + "/sse"},
                "calc": {"command": sys.executable,
                         "args": [os.path.join(MOCKS, "mcp_stdio_server.py")]},
            }}
            with open(os.path.join(tmp, "mcp.json"), "w") as f:
                json.dump(config2, f)
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, cwd=tmp) as tui2:
                tui2.pump(3.0)
                tui2.send_line("/tools")
                tui2.pump(2.0)
                tui2.send_line("/tools live greet")
                tui2.pump(1.5)
                tui2.send_line("Explicit")
                tui2.pump(2.0)
                tui2.send_line("/tools calc echo")
                tui2.pump(1.5)
                tui2.send_line("direct")
                tui2.pump(2.0)
                tui2.send_line("/mcp")
                tui2.pump(1.5)
            text2 = tui2.text
            checks.expect_in("no docker: stdio error announced",
                             "needs LLAMA_TUI_MCP_DOCKER", text2)
            checks.expect_in("no docker: http server still listed",
                             "demo (3 tools)", text2)
            checks.expect_in("no docker: stdio call fails",
                             "MCP calc: stdio server needs LLAMA_TUI_MCP_DOCKER",
                             text2)
            checks.expect_in("no docker: /mcp marks stdio",
                             "calc (stdio)  -  (needs LLAMA_TUI_MCP_DOCKER)", text2)
            checks.expect_in("explicit sse type works",
                             "<- Hello, Explicit!", text2)

            # --- run 3: broken mcp.json -> parse error announced, app lives
            with open(os.path.join(tmp, "mcp.json"), "w") as f:
                f.write("{not json")
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, cwd=tmp) as tui3:
                tui3.pump(2.5)
            checks.expect_in("broken mcp.json: error announced",
                             "MCP: mcp.json:", tui3.text)
            checks.expect_in("broken mcp.json: still connected",
                             "Connected:", tui3.text)

            # --- runs 4-6: invalid configs via LLAMA_TUI_MCP_CONFIG
            invalid = {
                "no-key.json": ('{"foo": {}}', 'no "mcpServers" object'),
                "no-command.json": ('{"mcpServers": {"x": {"type": "stdio"}}}',
                                    'needs "command"'),
                "no-url.json": ('{"mcpServers": {"x": {"type": "http"}}}',
                                'needs "url"'),
                "bad-type.json": ('{"mcpServers": {"x": {"type": "carrier-pigeon", "command": "x"}}}',
                                  'unknown type "carrier-pigeon"'),
            }
            for fname, (content, expect) in invalid.items():
                with open(os.path.join(tmp, fname), "w") as f:
                    f.write(content)
                env = {"LLAMA_TUI_MCP_CONFIG": os.path.join(tmp, fname)}
                with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                            rows=ROWS, cwd=tmp, env=env) as tui4:
                    tui4.pump(2.5)
                # the screen wraps long lines and inserts ANSI codes:
                # strip them and fold whitespace before comparing
                import re as _re
                norm = _re.sub(r"\s+", "",
                               _re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", tui4.text))
                checks.check("invalid config " + fname + ": error",
                             _re.sub(r"\s+", "", expect) in norm)
                checks.expect_in("invalid config " + fname + ": app lives",
                                 "Connected:", tui4.text)

            # --- run 7: the ~/.config/llama-tui/mcp.json fallback
            # (no ./mcp.json in the cwd, so the home fallback is what loads)
            os.remove(os.path.join(tmp, "mcp.json"))
            home = os.path.join(tmp, "home")
            cfgdir = os.path.join(home, ".config", "llama-tui")
            os.makedirs(cfgdir, exist_ok=True)
            with open(os.path.join(cfgdir, "mcp.json"), "w") as f:
                json.dump({"mcpServers": {
                    "demo": {"type": "http", "url": mcp_url + "/mcp"}}}, f)
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, cwd=tmp,
                        env={"HOME": home}) as tui5:
                tui5.pump(2.5)
                tui5.send_line("/mcp")
                tui5.pump(1.5)
            checks.expect_in("home fallback: config found",
                             "MCP: 1 server(s) from " + cfgdir + "/mcp.json",
                             tui5.text)
            checks.expect_in("home fallback: server listed",
                             "demo (http)  -  " + mcp_url + "/mcp", tui5.text)

            # --- run 8: home + project configs merge; the project file's
            # definition of a duplicate server wins, with a warning
            with open(os.path.join(cfgdir, "mcp.json"), "w") as f:
                json.dump({"mcpServers": {
                    "demo": {"type": "http", "url": mcp_url + "/mcp"},
                    "home-only": {"type": "http", "url": mcp_url + "/mcp"}}}, f)
            with open(os.path.join(tmp, "mcp.json"), "w") as f:
                json.dump({"mcpServers": {
                    "demo": {"type": "sse", "url": sse_url + "/sse"},
                    "calc": {"command": sys.executable,
                             "args": [os.path.join(MOCKS, "mcp_stdio_server.py")]}}}, f)
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, cwd=tmp,
                        env={"HOME": home}) as tui6:
                tui6.pump(2.5)
                tui6.send_line("/mcp")
                tui6.pump(1.5)
            import re as _re
            norm6 = _re.sub(r"\s+", "",
                            _re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", tui6.text))
            checks.check("merge: both files loaded",
                         _re.sub(r"\s+", "", "MCP: 3 server(s) from " + cfgdir + "/mcp.json + mcp.json") in norm6)
            checks.check("merge: duplicate overridden with warning",
                         _re.sub(r"\s+", "", 'server "demo" from mcp.json overrides ' + cfgdir + "/mcp.json") in norm6)
            checks.expect_in("merge: duplicate overridden with warning",
                             'server "demo" from mcp.json overrides', tui6.text)
            checks.expect_in("merge: project demo wins (sse)",
                             "demo (sse)  -  " + sse_url + "/sse", tui6.text)
            checks.expect_in("merge: home-only server kept",
                             "home-only (http)  -  " + mcp_url + "/mcp", tui6.text)
            checks.expect_in("merge: project calc kept", "calc (stdio)", tui6.text)

            # --- run 9: ./.mcp.json is accepted like ./mcp.json
            os.remove(os.path.join(tmp, "mcp.json"))
            with open(os.path.join(tmp, ".mcp.json"), "w") as f:
                json.dump({"mcpServers": {
                    "demo": {"type": "http", "url": mcp_url + "/mcp"}}}, f)
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, cwd=tmp) as tui7:
                tui7.pump(2.5)
            checks.expect_in(".mcp.json accepted", "MCP: 1 server(s) from .mcp.json",
                             tui7.text)

            # --- run 10: ./.env feeds the app config (LLAMA_TUI_MCP_DOCKER)
            # and /clear reinstates everything like a fresh start
            os.remove(os.path.join(tmp, ".mcp.json"))
            with open(os.path.join(tmp, "mcp.json"), "w") as f:
                json.dump({"mcpServers": {
                    "demo": {"type": "http", "url": mcp_url + "/mcp"},
                    "calc": {"command": sys.executable,
                             "args": [os.path.join(MOCKS, "mcp_stdio_server.py")]}}}, f)
            with open(os.path.join(tmp, ".env"), "w") as f:
                f.write("# llama-tui config\n"
                        'LLAMA_TUI_MCP_DOCKER="env-container"\n')
            with TuiApp("llama-tui-dynamic", url=llama_url, cols=COLS,
                        rows=ROWS, cwd=tmp) as tui8:
                tui8.pump(2.5)
                tui8.send_line("/mcp")
                tui8.pump(1.5)
                tui8.send_line("/clear")
                tui8.pump(2.5)
            text8 = tui8.text
            checks.expect_in(".env loaded", "Loaded .env from .env (1 var(s))", text8)
            checks.expect_in(".env feeds LLAMA_TUI_MCP_DOCKER",
                             "docker exec env-container: ", text8)
            # /clear re-announces the MCP servers (fresh-start semantics)
            checks.check("/clear reinstates MCP servers",
                         text8.count("MCP: 2 server(s) from mcp.json") >= 2)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())