#!/usr/bin/env python3
"""Tests the headless / pipe mode: llama-tui -p "PROMPT" [URL] and piped
stdin run one agentic turn without a terminal - the assistant response
streams to stdout, tool progress goes to stderr, and the process exits.

Runs against mock_server.py (first request -> tool call, then final answer
"The server time is now.").
"""
import os
import subprocess
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server

ROOT = os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
BIN = os.path.join(ROOT, "llama-tui-dynamic")

ANSWER = "The server time is now."


def run(url, args, stdin=None):
    return subprocess.run([BIN, *args, url], input=stdin,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=30)


def main() -> int:
    checks = Checks()

    with Server("mock_server.py") as url:
        # --- 1. -p PROMPT: tool round runs, final answer on stdout
        r = run(url, ["-p", "what time is it"])
        checks.check("-p: exit code 0", r.returncode == 0)
        checks.expect_in("-p: answer streamed to stdout",
                         ANSWER, r.stdout.decode())
        checks.expect_in("-p: tool call reported on stderr",
                         "tool: get_time", r.stderr.decode())
        checks.expect_in("-p: tool result on stderr", "<-", r.stderr.decode())
        checks.check("-p: stdout carries nothing else",
                     r.stdout.decode().strip() == ANSWER)

        # --- 2. piped stdin without -p: stdin becomes the context
        r = run(url, [], stdin=b"diff --git a/x b/x\n+bug()\n")
        checks.check("piped stdin: exit code 0", r.returncode == 0)
        checks.expect_in("piped stdin: answer on stdout",
                         ANSWER, r.stdout.decode())

        # --- 3. the shell-primitive combination: pipe + -p
        r = run(url, ["-p", "review this diff"],
                stdin=b"diff --git a/x b/x\n+bug()\n")
        checks.check("pipe + -p: exit code 0", r.returncode == 0)
        checks.expect_in("pipe + -p: answer on stdout",
                         ANSWER, r.stdout.decode())

        # --- 4. connection failure -> exit 1 with a stderr message
        r = run("http://127.0.0.1:1", ["-p", "hi"])
        checks.check("dead server: exit code 1", r.returncode == 1)
        checks.expect_in("dead server: stderr explains",
                         "connection failed", r.stderr.decode())

        # --- 4b. argument errors -> exit 2
        r = subprocess.run([BIN, "-p"], input=b"", stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, timeout=10)
        checks.check("-p without argument: exit code 2", r.returncode == 2)
        r = subprocess.run([BIN, "--load"], input=b"", stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, timeout=10)
        checks.check("--load without argument: exit code 2", r.returncode == 2)
        r = subprocess.run([BIN, "-x"], input=b"", stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, timeout=10)
        checks.check("unknown option: exit code 2", r.returncode == 2)

        # --- 5. --load in headless mode resumes a saved state file
        state = {
            "version": 1,
            "messages": [
                {"role": "user", "content": "earlier question"},
                {"role": "assistant", "content": "earlier answer"},
            ],
        }
        import json as _json
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "state.json")
            with open(path, "w", encoding="utf-8") as f:
                _json.dump(state, f)
            r = run(url, ["-p", "continue", "--load", path])
            checks.check("--load headless: exit code 0", r.returncode == 0)
            checks.expect_in("--load headless: answer on stdout",
                             ANSWER, r.stdout.decode())

            # --- 6. --load with a missing file -> exit 1
            r = run(url, ["-p", "hi", "--load", "/nonexistent/state.json"])
            checks.check("--load missing file: exit code 1", r.returncode == 1)
            checks.expect_in("--load missing file: stderr explains",
                             "cannot read", r.stderr.decode())

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())