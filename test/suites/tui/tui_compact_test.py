#!/usr/bin/env python3
"""Tests /compact and the COMPACT setting.

Phase 1 (COMPACT=1 simple): /compact drops old messages; no summary
request (stream=false) is made; /set COMPACT=3 switches the mode.
Phase 2 (COMPACT=3 via env): /compact first asks the model for a summary
(stream=false request), keeps it as a system message and drops the rest;
the next chat request carries the summary.
Phase 4: CONTEXT_SIZE is the fallback window when the server reports no
n_ctx via /props (plain OpenAI-compatible APIs) - compaction still trips.
"""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30
MSG = "x" * 600  # long enough that the 921-char budget (n_ctx=512) drops turns


def chat_two_turns(tui):
    tui.send_line("first question " + MSG)
    tui.pump(2.0)
    tui.send_line("second question " + MSG)
    tui.pump(2.0)


def main() -> int:
    checks = Checks()

    # --- phase 1: simple compaction --------------------------------------
    with tempfile.TemporaryDirectory() as tmp:
        cap = os.path.join(tmp, "capture.jsonl")
        env = {"CHAT_CAPTURE": cap, "N_CTX": "512", "LLAMA_TUI_COMPACT": "1"}
        with Server("compact_server.py", env=env) as url:
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        env=env) as tui:
                tui.pump(1.0)
                chat_two_turns(tui)  # 8 messages (2x user+tool+toolresult+answer)

                # too-short history: nothing to do
                tui.send_line("/clear")
                tui.pump(0.3)
                tui.send_line("just one " + MSG)
                tui.pump(2.0)
                tui.send_line("/compact")
                tui.pump(1.0)
                checks.expect_in("short history: nothing to compact",
                                 "Nothing to compact", tui.screen_text())

                chat_two_turns(tui)
                tui.send_line("/compact")
                tui.pump(1.0)
                checks.expect_in("/compact: dropped messages announced",
                                 "Compacted: dropped", tui.screen_text())
                checks.expect_in("/compact: kept count shown",
                                 "kept)", tui.screen_text())

                # the mode toggle is visible in /set
                tui.send_line("/set COMPACT=3")
                tui.pump(0.4)
                checks.expect_in("/set COMPACT: confirmed",
                                 "COMPACT = 3 (LLM auto-compaction)", tui.screen_text())
                tui.send_line("/set COMPACT=1")
                tui.pump(0.4)

        with open(cap, encoding="utf-8") as f:
            reqs = [json.loads(line) for line in f if line.strip()]
        checks.check("simple mode: no summary request",
                     not any(not r.get("stream", True) for r in reqs))

    # --- phase 2: LLM-summarized compaction -------------------------------
    with tempfile.TemporaryDirectory() as tmp:
        cap = os.path.join(tmp, "capture.jsonl")
        env = {"CHAT_CAPTURE": cap, "N_CTX": "512", "LLAMA_TUI_COMPACT": "3"}
        with Server("compact_server.py", env=env) as url:
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        env=env) as tui:
                tui.pump(1.0)
                chat_two_turns(tui)

                tui.send_line("/compact keep the tool work in mind")
                tui.pump(2.0)
                screen = tui.screen_text()
                checks.expect_in("/compact (llm): summarized announcement",
                                 "Compacted: summarized and dropped", screen)

                # the summary must ride along in the next request
                tui.send_line("and now?")
                tui.pump(2.0)

        with open(cap, encoding="utf-8") as f:
            reqs = [json.loads(line) for line in f if line.strip()]

        summary_reqs = [r for r in reqs if not r.get("stream", True)]
        checks.check("llm mode: a summary request was made",
                     len(summary_reqs) >= 1)
        if summary_reqs:
            msgs = summary_reqs[0]["messages"]
            checks.expect_in("summary request: instructions sent",
                             "Summarize the conversation",
                             msgs[0]["content"])
            checks.expect_in("summary request: focus forwarded",
                             "Focus on: keep the tool work in mind",
                             msgs[0]["content"])

        last = reqs[-1]["messages"]
        texts = []
        for m in last:
            c = m.get("content")
            if isinstance(c, str):
                texts.append(c)
        joined = "\n".join(texts)
        checks.expect_in("compacted history: summary kept as system message",
                         "[Summary of the compacted conversation]", joined)

    # --- phase 3: automatic end-of-turn compaction with COMPACT=3 ----------
    # prompt_n (450) is above the 80% threshold of n_ctx (512), so the turn
    # itself triggers the summarized compaction - no /compact needed.
    with tempfile.TemporaryDirectory() as tmp:
        cap = os.path.join(tmp, "capture.jsonl")
        env = {"CHAT_CAPTURE": cap, "N_CTX": "512", "PROMPT_N": "450",
               "LLAMA_TUI_COMPACT": "3"}
        with Server("compact_server.py", env=env) as url:
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        env=env) as tui:
                tui.pump(1.0)
                # turn 1 fits the budget; from turn 2 on the 80% threshold is
                # exceeded and every turn end compacts with a summary
                tui.send_line("auto one " + MSG)
                tui.pump(2.5)
                tui.send_line("auto two " + MSG)
                tui.pump(2.5)
                checks.expect_in("auto compaction (llm): announced at turn end",
                                 "Context limit reached - summarized and dropped",
                                 tui.screen_text())
                # the next turn must carry the summary in its (compacted)
                # history
                tui.send_line("auto three " + MSG)
                tui.pump(2.5)

        with open(cap, encoding="utf-8") as f:
            reqs = [json.loads(line) for line in f if line.strip()]
        checks.check("auto compaction: summary request made",
                     any(not r.get("stream", True) for r in reqs))
        last = reqs[-1]["messages"]
        joined = "\n".join(m["content"] for m in last
                           if isinstance(m.get("content"), str))
        checks.expect_in("auto compaction: summary kept for the next turn",
                         "[Summary of the compacted conversation]", joined)

    # --- phase 4: CONTEXT_SIZE fallback when /props reports no n_ctx ------
    # N_CTX=0 -> props has no window; LLAMA_TUI_CONTEXT_SIZE=512 is the
    # effective window, and PROMPT_N=450 is above its 80% threshold.
    with tempfile.TemporaryDirectory() as tmp:
        cap = os.path.join(tmp, "capture.jsonl")
        env = {"CHAT_CAPTURE": cap, "N_CTX": "0", "PROMPT_N": "450",
               "LLAMA_TUI_COMPACT": "1", "LLAMA_TUI_CONTEXT_SIZE": "512"}
        with Server("compact_server.py", env=env) as url:
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        env=env) as tui:
                tui.pump(1.0)
                tui.send_line("auto one " + MSG)
                tui.pump(2.5)
                tui.send_line("auto two " + MSG)
                tui.pump(2.5)
                checks.expect_in("CONTEXT_SIZE fallback: compaction tripped",
                                 "Context limit reached - dropped",
                                 tui.screen_text())

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())