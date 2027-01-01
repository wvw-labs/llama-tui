#!/usr/bin/env python3
"""T08: mid-turn compaction must work inside long tool turns.

Before the fix trim_messages() could not find a cut point when the kept
tail was one long chain of assistant(tool_calls)/tool messages (the turn
had not produced a plain assistant message yet): it returned 0 and the
request grew with every round. The fix aligns the cut to tool-call groups
and keeps the turn's messages intact.

The mock runs 30 tool rounds against n_ctx=1000 with prompt_n=900, so the
mid-turn compaction fires on every round. Checks (via LLAMA_TUI_DEBUG_REQUESTS):
- the turn completes,
- every request stays bounded,
- every tool_call id has a matching tool result in the same request,
- no message pair is duplicated (group kept twice).
"""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def check_requests(path, checks):
    reqs = []
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line:
                reqs.append(json.loads(line))
    checks.check("requests were captured", len(reqs) >= 30)
    worst = 0
    for i, r in enumerate(reqs):
        msgs = r.get("messages", [])
        worst = max(worst, len(msgs))
        tc_ids = set()
        tool_ids = []
        for m in msgs:
            role = m.get("role")
            if role == "assistant":
                for tc in m.get("tool_calls", []):
                    tc_ids.add(tc.get("id"))
            elif role == "tool":
                tool_ids.append(m.get("tool_call_id"))
        # every tool result belongs to an assistant tool_call in the request
        checks.check("request %d: tool results paired" % i,
                     all(t in tc_ids for t in tool_ids))
        # every tool_call has its result (no dangling group)
        checks.check("request %d: tool_calls answered" % i,
                     all(tc in tool_ids for tc in tc_ids))
        # no duplicated consecutive identical message (group kept twice)
        dup = any(msgs[j] == msgs[j - 1] for j in range(1, len(msgs)))
        checks.check("request %d: no duplicated message" % i, not dup)
    # untrimmed the request would grow to 62 messages (30 rounds * 2 + user);
    # the budget (n_ctx=1000 -> ~1800 chars) keeps it around 40
    checks.check("request size stays bounded (<= 40 messages, worst %d)" % worst,
                 worst <= 40)


def main() -> int:
    checks = Checks()
    with Server("toolrounds_server.py") as url:
        with tempfile.TemporaryDirectory() as tmp:
            dbg = os.path.join(tmp, "requests.jsonl")
            env = {"LLAMA_TUI_DEBUG_REQUESTS": dbg}
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        cwd=tmp, env=env) as tui:
                tui.pump(1.5)
                tui.send_line("go")
                tui.pump(15.0)
                text = tui.text
            checks.expect_in("turn completed after 30 rounds",
                             "answer after 30 rounds.", text)
            check_requests(dbg, checks)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())