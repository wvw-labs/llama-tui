#!/usr/bin/env python3
"""Master test runner: builds the binaries, runs every suite and reports a
single pass/fail summary.

Every suite is self-contained: it starts the mock servers it needs
(framework.Server) on free ports, so there is no global server management and
no fixed-port juggling. Suites run as separate processes (isolation) from the
project root.

The live-server suite (suites/tui/live_server_test.py) runs against a real
llama-server when one is reachable (http://llama:8080, override with
LLAMA_LIVE_URL) and reports SKIP otherwise.

Usage:
    make test                 (preferred)
    python3 test/run_tests.py
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

# Suites in the order they should run. Each exits 0 when all its checks
# passed (or, for the live suite, when it was skipped), non-zero otherwise.
TUI_SUITES = [
    "suites/tui/tui_pty_test.py",
    "suites/tui/tui_overflow_test.py",
    "suites/tui/tui_features_test.py",
    "suites/tui/tui_edge_cases_test.py",
    "suites/tui/tui_scrollback_cap_test.py",
    "suites/tui/tui_live_rate_test.py",
    "suites/tui/tui_loop_guard_test.py",
    "suites/tui/tui_tools_format_test.py",
    "suites/tui/tui_tools_call_test.py",
    "suites/tui/tui_tool_abort_test.py",
    "suites/tui/tui_tools_legacy_test.py",
    "suites/tui/tui_auth_test.py",
    "suites/tui/tui_log_test.py",
    "suites/tui/tui_mcp_test.py",
    "suites/tui/tui_dotenv_test.py",
    "suites/tui/tui_dotenv_settings_test.py",
    "suites/tui/tui_sigpipe_test.py",
    "suites/tui/tui_filemode_test.py",
    "suites/tui/tui_badrequest_history_test.py",
    "suites/tui/tui_builtin_tools_test.py",
    "suites/tui/tui_skill_deadlock_test.py",
    "suites/tui/tui_skills_test.py",
    "suites/tui/tui_skills_mcp_test.py",
    "suites/tui/tui_skills_cache_test.py",
    "suites/tui/tui_img_test.py",
    "suites/tui/tui_readimage_cwd_test.py",
    "suites/tui/tui_resend_test.py",
    "suites/tui/tui_idle_silence_test.py",
    "suites/tui/tui_stream_timeout_test.py",
    "suites/tui/tui_sse_timeout_test.py",
    "suites/tui/tui_stream_error_test.py",
    "suites/tui/tui_sse_origin_test.py",
    "suites/tui/tui_tsan_test.py",
    "suites/tui/tui_compact_ui_test.py",
    "suites/tui/tui_slowllm_compact_test.py",
    "suites/tui/tui_cabundle_runtime_test.py",
    "suites/tui/tui_md_heading_test.py",
    "suites/tui/tui_grep_include_test.py",
    "suites/tui/tui_headless_escape_test.py",
    "suites/tui/tui_mcp_reload_tools_test.py",
    "suites/tui/tui_mcp_route_test.py",
    "suites/tui/tui_set_test.py",
    "suites/tui/tui_tls_test.py",
    "suites/tui/tui_queue_test.py",
    "suites/tui/tui_context_test.py",
    "suites/tui/tui_context_compaction_test.py",
    "suites/tui/tui_toolrounds_compact_test.py",
    "suites/tui/tui_badrequest_test.py",
    "suites/tui/tui_mediamarker_test.py",
    "suites/tui/tui_save_test.py",
    "suites/tui/tui_headless_test.py",
    "suites/tui/tui_compact_test.py",
    "suites/tui/tui_compact_restart_test.py",
    "suites/tui/tui_compact_restart_guard_test.py",
    "suites/tui/tui_load_test.py",
]
STATS_SUITES = [
    "suites/stats/smoke_test.py",
    "suites/stats/live_stats_test.py",
    "suites/stats/stats_layout_test.py",
    "suites/stats/stats_pty_test.py",
]
# Unit tests (compile small C++ harnesses against src/, no pty needed).
UNIT_SUITES = [
    "suites/unit/json_test.py",
    "suites/unit/sigpipe_test.py",
]
LIVE_SUITE = "suites/tui/live_server_test.py"
STRESS = "suites/tui/stress_pty_test.py"  # informational measurement, not pass/fail


def build() -> bool:
    """Clean-build both binaries; fail on any compiler warning/error."""
    print("=== build ===")
    subprocess.run(["make", "clean"], cwd=ROOT,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    proc = subprocess.run(["make", "all", "dynamic"], cwd=ROOT,
                          capture_output=True, text=True)
    out = proc.stdout + proc.stderr
    # lto-wrapper noise from the Alpine prebuilt static libs (their recorded
    # assembler options differ from ours): cosmetic, not a code warning.
    out = "\n".join(l for l in out.splitlines()
                    if not l.startswith("lto-wrapper: warning:"))
    if proc.returncode != 0:
        print(out)
        print("build FAILED")
        return False
    if "warning:" in out or "error:" in out:
        print(out)
        print("build warnings!")
        return False
    print("build: clean (static + dynamic, no warnings)")
    return True


def run_suite(rel: str, capture: bool = False):
    """Run one suite; return (skipped, failed, output)."""
    proc = subprocess.run([sys.executable, os.path.join(HERE, rel)], cwd=ROOT,
                          capture_output=True, text=True)
    out = proc.stdout
    skipped = capture and "SKIP" in out
    return skipped, proc.returncode != 0, (out, proc.stderr)


def main() -> int:
    if not build():
        return 1

    # The suites are self-contained (each starts its mock servers on free
    # ports), so they run in parallel; output is buffered per suite and
    # printed in suite order once each finishes. Concurrency is capped:
    # the timing-sensitive suites (idle silence, live rate) share the CPU.
    workers = min(4, os.cpu_count() or 1)
    print(f"running {len(UNIT_SUITES) + len(TUI_SUITES) + len(STATS_SUITES)} "
          f"suites, {workers} at a time")
    results = {}
    with ThreadPoolExecutor(max_workers=workers) as pool:
        futures = {pool.submit(run_suite, rel): rel
                   for rel in UNIT_SUITES + TUI_SUITES + STATS_SUITES}
        for fut, rel in futures.items():
            results[rel] = fut.result()  # errors surface as bad, not raise
    failed = []
    skipped = []
    for rel in UNIT_SUITES + TUI_SUITES + STATS_SUITES:
        skip, bad, (out, err) = results[rel]
        print(f"\n=== {rel} ===")
        print(out, end="")
        if err:
            print(err, end="", file=sys.stderr)
        if skip:
            skipped.append(rel)
        elif bad:
            failed.append(rel)

    # Live-server suite: runs against a real llama-server when reachable.
    skip, bad, (out, err) = run_suite(LIVE_SUITE, capture=True)
    print(f"\n=== {LIVE_SUITE} ===")
    print(out, end="")
    if err:
        print(err, end="", file=sys.stderr)
    if skip:
        skipped.append(LIVE_SUITE)
    elif bad:
        failed.append(LIVE_SUITE)

    print(f"\n=== {STRESS} (streaming speed) ===")
    subprocess.run([sys.executable, os.path.join(HERE, STRESS)], cwd=ROOT)

    print()
    if failed:
        print("SOME TESTS FAILED: " + ", ".join(failed))
        return 1
    if skipped:
        print("ALL TESTS PASSED (skipped: " + ", ".join(skipped) + ")")
    else:
        print("ALL TEST SUITES PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())