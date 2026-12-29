#!/usr/bin/env python3
"""Smoke tests for llama-stats against the mock server (CLI modes).

Covers --help/--version, --plain, --json, the exit codes, auto-plain when
piped, watch mode, and the edge cases the mock can produce: no --metrics,
model still loading (503) and chunked transfer encoding.
"""
import json
import os
import re
import subprocess
import sys
import time

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import ROOT, Checks, Server

BIN = os.path.join(ROOT, "llama-stats")


def run(*args, timeout=10):
    proc = subprocess.run([BIN, *args], capture_output=True, text=True, timeout=timeout)
    return proc.returncode, proc.stdout


def json_parses(text: str) -> bool:
    try:
        json.loads(text)
        return True
    except json.JSONDecodeError:
        return False


def main() -> int:
    checks = Checks()

    with Server("stats_mock_server.py") as url:
        # --help / --version
        rc, out = run("--help")
        checks.check("help works", rc == 0 and "Usage: llama-stats" in out)
        rc, out = run("--version")
        checks.check("version works", rc == 0 and "llama-stats" in out)

        # --plain snapshot
        rc, out = run("--plain", url)
        checks.check("plain: health ok", "OK" in out)
        checks.check("plain: model shown", "test-model-7B-Q4_K_M.gguf" in out)
        checks.check("plain: throughput", "tok/s" in out)
        # the server's documented throughput gauges are preferred over the
        # counter-derived averages (mock: gauge 43.5 vs derived 42)
        checks.check("plain: gauge throughput shown", "43.5" in out)
        # the gen and prompt rate lines must both be there, with values
        live_lines = [l for l in out.splitlines() if re.match(r"\s+gen\s", l)]
        prompt_lines = [l for l in out.splitlines() if re.match(r"\s+prompt\s", l)]
        checks.check("plain: gen rate line with value",
                     bool(live_lines) and "tok/s" in live_lines[0] and "43.5" in live_lines[0])
        checks.check("plain: prompt rate line with value",
                     bool(prompt_lines) and "tok/s" in prompt_lines[0] and "3100.0" in prompt_lines[0])
        # disk prompt cache + spec per-position (documented metrics)
        checks.check("plain: cache disk line", "12 saves" in out and "3 files" in out)
        checks.check("plain: spec per-pos", "p0:600" in out and "p1:150" in out)
        checks.check("plain: slots table", "busy" in out or "idle" in out)
        checks.check("plain: spec decode", "accepted" in out)
        checks.check("plain: lora", "lora 1" in out)
        checks.check("plain: ctx bar", "ctx" in out)
        checks.check("plain: uptime shown", "up" in out and "(est.)" not in out)

        # --json snapshot
        rc, out = run("--json", url)
        checks.check("json: valid", '"server"' in out)
        checks.check("json: parses", json_parses(out))
        checks.check("json: metrics parsed", '"llamacpp:prompt_tokens_total"' in out)
        checks.check("json: derived", '"live_tps"' in out)
        checks.check("json: throughput gauges",
                     '"predicted_tokens_seconds"' in out and '"prompt_tokens_seconds"' in out)
        checks.check("json: disk cache metrics",
                     '"llamacpp:prompt_cache_disk_saves_total"' in out)
        checks.check("json: spec per-pos",
                     '"spec_per_pos"' in out and '"position"' in out)
        checks.check("json: uptime", '"uptime"' in out and '"tool_sec"' in out)

        # exit codes
        rc, _ = run("--plain", url)
        checks.check("exit 0 when reachable", rc == 0)
        rc, _ = run("--plain", "http://127.0.0.1:1")
        checks.check("exit 1 when unreachable", rc == 1)
        rc, _ = run("--bogus-flag")
        checks.check("exit 2 on usage error", rc == 2)

        # auto-plain when piped (no mode flag, stdout is a pipe)
        rc, out = run(url)
        checks.check("auto-plain when piped", "OK" in out)

        # watch mode runs (produces output, then we stop it)
        proc = subprocess.Popen([BIN, "--watch", "--interval", "0.5", url],
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                text=True)
        time.sleep(2.5)
        proc.terminate()
        out, _ = proc.communicate(timeout=5)
        checks.check("watch mode runs", len(out) > 0)

    # server without --metrics: /metrics 404
    with Server("stats_mock_server.py", env={"MOCK_NO_METRICS": "1"}) as url:
        rc, out = run("--plain", url)
        checks.check("no-metrics: noted", "without --metrics" in out)
        checks.check("no-metrics: still shows slots",
                     "DECODED" in out or "decoded" in out)

    # model still loading: /health 503
    with Server("stats_mock_server.py", env={"MOCK_LOADING": "1"}) as url:
        rc, out = run("--plain", url)
        checks.check("loading: shown", "LOADING" in out)
        checks.check("loading: exit 0 (reachable)", rc == 0)

    # throughput gauges reported as 0: must fall back to the counter-derived
    # averages (tokens_total / seconds_total), not show "-"
    with Server("stats_mock_server.py", env={"MOCK_ZERO_GAUGES": "1"}) as url:
        rc, out = run("--plain", url)
        live_lines = [l for l in out.splitlines() if re.match(r"\s+gen\s", l)]
        prompt_lines = [l for l in out.splitlines() if re.match(r"\s+prompt\s", l)]
        # the gen line may carry a cumulative rate and/or a "live N tok/s"
        # suffix (the mock toggles busy/idle); either way it must show values
        checks.check("zero gauges: gen falls back to derived",
                     bool(live_lines) and live_lines[0].count("tok/s") >= 1)
        checks.check("zero gauges: prompt falls back to derived",
                     bool(prompt_lines) and "tok/s" in prompt_lines[0] and "-" not in prompt_lines[0].split("prompt", 1)[1])

    # chunked transfer encoding
    with Server("stats_mock_server.py", env={"MOCK_CHUNKED": "1"}) as url:
        rc, out = run("--plain", url)
        checks.check("chunked: parsed", "test-model-7B-Q4_K_M.gguf" in out)
        rc, out = run("--json", url)
        checks.check("chunked: json parses", json_parses(out))

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())