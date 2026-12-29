#!/usr/bin/env python3
"""Mock llama-server for testing llama-stats.

Serves /health, /props, /slots, /metrics and /lora-adapters with plausible,
slowly changing data (counters increase, slots toggle busy/idle).

Usage: mock_server.py [port]   (default 8099)

Environment switches for edge-case testing:
  MOCK_NO_METRICS=1   /metrics answers 404 (server started without --metrics)
  MOCK_LOADING=1      /health answers 503 (model still loading)
  MOCK_CHUNKED=1      JSON responses use chunked transfer encoding
  MOCK_BOTH_BUSY=1    both slots stay busy (two concurrent chats)
"""
import json
import os
import sys
import time
import math
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

NO_METRICS = os.environ.get("MOCK_NO_METRICS") == "1"
LOADING = os.environ.get("MOCK_LOADING") == "1"
CHUNKED = os.environ.get("MOCK_CHUNKED") == "1"
BOTH_BUSY = os.environ.get("MOCK_BOTH_BUSY") == "1"
# MOCK_BUSY_SLOTS=n pins exactly n busy slots (overrides BOTH_BUSY/alternating).
_BUSY_SLOTS_ENV = os.environ.get("MOCK_BUSY_SLOTS")
# MOCK_OLD_SLOTS=1 serves the legacy object-shaped next_token (old servers).
OLD_SLOTS = os.environ.get("MOCK_OLD_SLOTS") == "1"
# MOCK_ZERO_GAUGES=1 reports both throughput gauges as 0 (server that has not
# generated anything yet): llama-stats must then fall back to the counter-derived
# averages instead of showing nothing.
ZERO_GAUGES = os.environ.get("MOCK_ZERO_GAUGES") == "1"

# Counters start at a small non-zero base so the counter-derived fallback
# averages (tokens_total / seconds_total) are defined even when the client
# queries within the first second after server start.
START = time.time()
BASE_PROMPT_TOKENS = 3000
BASE_PREDICTED_TOKENS = 42

PROPS = {
    "default_generation_settings": {
        "id": 0,
        "id_task": -1,
        "n_ctx": 4096,
        "speculative": False,
        "is_processing": False,
        "params": {"temperature": 0.8, "n_predict": -1},
        "prompt": "",
        "next_token": {"has_next_token": True, "has_new_line": False,
                       "n_remain": -1, "n_decoded": 0},
    },
    "total_slots": 2,
    "model_path": "/models/test-model-7B-Q4_K_M.gguf",
    "chat_template": "{{ }}",
    "build_info": "b9999-mock1234",
    "is_sleeping": False,
}

LORA = [{"id": 0, "path": "adapter_a.gguf", "scale": 1.0}]


_slot_state = {0: {"decoded": 0, "last": time.time()},
               1: {"decoded": 0, "last": time.time()}}


def slots():
    t = time.time()
    out = []
    for i in range(2):
        if _BUSY_SLOTS_ENV is not None:
            busy = i < int(_BUSY_SLOTS_ENV)
        else:
            busy = True if BOTH_BUSY else math.sin(t / 2 + i * math.pi) > 0
        st = _slot_state[i]
        dt = t - st["last"]
        st["last"] = t
        if busy:
            st["decoded"] += int(42 * dt + 0.5)  # ~42 tok/s while busy
        decoded = st["decoded"]
        slot = {
            "id": i,
            "id_task": int(t) if busy else -1,
            "n_ctx": 4096,
            "speculative": False,
            "is_processing": busy,
            "params": {"temperature": 0.8, "n_predict": -1},
        }
        if not OLD_SLOTS:
            # Newer servers report prompt tokens per slot.
            slot["n_prompt_tokens"] = 1200 if busy else 0
        # Newer llama.cpp servers return next_token as an array
        # (one entry per output sequence); older ones as an object.
        nt = {
            "has_next_token": busy,
            "has_new_line": False,
            "n_remain": max(0, 200 - decoded) if busy else -1,
            "n_decoded": decoded,
        }
        slot["next_token"] = nt if OLD_SLOTS else [nt]
        out.append(slot)
    return out


def metrics():
    t = time.time() - START
    lines = [
        "# HELP llamacpp:prompt_tokens_total Number of prompt tokens processed.",
        "# TYPE llamacpp:prompt_tokens_total counter",
        f"llamacpp:prompt_tokens_total {BASE_PROMPT_TOKENS + int(t * 300)}",
        "# HELP llamacpp:prompt_seconds_total Prompt process time in seconds.",
        "# TYPE llamacpp:prompt_seconds_total counter",
        f"llamacpp:prompt_seconds_total {t * 0.1:.3f}",
        "# HELP llamacpp:prompt_tokens_seconds Average prompt throughput in tokens/s.",
        "# TYPE llamacpp:prompt_tokens_seconds gauge",
        f"llamacpp:prompt_tokens_seconds {0.0 if ZERO_GAUGES else (3100.0 if t > 0 else 0.0)}",
        "# HELP llamacpp:tokens_predicted_total Number of generation tokens processed.",
        "# TYPE llamacpp:tokens_predicted_total counter",
        f"llamacpp:tokens_predicted_total {BASE_PREDICTED_TOKENS + int(t * 42)}",
        "# HELP llamacpp:tokens_predicted_seconds_total Predict process time in seconds.",
        "# TYPE llamacpp:tokens_predicted_seconds_total counter",
        f"llamacpp:tokens_predicted_seconds_total {t:.3f}",
        "# HELP llamacpp:predicted_tokens_seconds Average generation throughput in tokens/s.",
        "# TYPE llamacpp:predicted_tokens_seconds gauge",
        f"llamacpp:predicted_tokens_seconds {0.0 if ZERO_GAUGES else 43.5}",
        "# HELP llamacpp:requests_processing Number of requests processing.",
        "# TYPE llamacpp:requests_processing gauge",
        f"llamacpp:requests_processing {2 if BOTH_BUSY else 1}",
        "# HELP llamacpp:requests_deferred Number of requests deferred.",
        "# TYPE llamacpp:requests_deferred gauge",
        "llamacpp:requests_deferred 0",
        "# HELP llamacpp:n_tokens_max High watermark of the context size observed.",
        "# TYPE llamacpp:n_tokens_max counter",
        "llamacpp:n_tokens_max 3210",
        "# HELP llamacpp:n_decode_total Total Number of llama_decode() calls.",
        "# TYPE llamacpp:n_decode_total counter",
        f"llamacpp:n_decode_total {int(t * 45)}",
        "# HELP llamacpp:n_busy_slots_per_decode Average number of busy slots per llama_decode() call.",
        "# TYPE llamacpp:n_busy_slots_per_decode gauge",
        "llamacpp:n_busy_slots_per_decode 1.42",
        "# HELP llamacpp:spec_decode_num_draft_tokens_total Total draft tokens generated.",
        "# TYPE llamacpp:spec_decode_num_draft_tokens_total counter",
        "llamacpp:spec_decode_num_draft_tokens_total 1000",
        "# HELP llamacpp:spec_decode_num_accepted_tokens_total Total draft tokens accepted.",
        "# TYPE llamacpp:spec_decode_num_accepted_tokens_total counter",
        "llamacpp:spec_decode_num_accepted_tokens_total 750",
        "# HELP llamacpp:spec_decode_num_drafts_total Total speculative decoding verification steps.",
        "# TYPE llamacpp:spec_decode_num_drafts_total counter",
        "llamacpp:spec_decode_num_drafts_total 100",
        "# HELP llamacpp:spec_decode_num_accepted_tokens_per_pos_total Accepted tokens per draft position.",
        "# TYPE llamacpp:spec_decode_num_accepted_tokens_per_pos_total counter",
        'llamacpp:spec_decode_num_accepted_tokens_per_pos_total{position="0"} 600',
        'llamacpp:spec_decode_num_accepted_tokens_per_pos_total{position="1"} 150',
        "# HELP llamacpp:prompt_cache_disk_saves_total Number of prompts saved to the disk prompt cache.",
        "# TYPE llamacpp:prompt_cache_disk_saves_total counter",
        "llamacpp:prompt_cache_disk_saves_total 12",
        "# HELP llamacpp:prompt_cache_disk_save_bytes_total Number of bytes written to the disk prompt cache.",
        "# TYPE llamacpp:prompt_cache_disk_save_bytes_total counter",
        "llamacpp:prompt_cache_disk_save_bytes_total 1048576",
        "# HELP llamacpp:prompt_cache_disk_save_seconds_total Time spent saving prompts to the disk prompt cache in seconds.",
        "# TYPE llamacpp:prompt_cache_disk_save_seconds_total counter",
        "llamacpp:prompt_cache_disk_save_seconds_total 0.5",
        "# HELP llamacpp:prompt_cache_disk_loads_total Number of prompts loaded from the disk prompt cache.",
        "# TYPE llamacpp:prompt_cache_disk_loads_total counter",
        "llamacpp:prompt_cache_disk_loads_total 7",
        "# HELP llamacpp:prompt_cache_disk_load_bytes_total Number of bytes read from the disk prompt cache.",
        "# TYPE llamacpp:prompt_cache_disk_load_bytes_total counter",
        "llamacpp:prompt_cache_disk_load_bytes_total 524288",
        "# HELP llamacpp:prompt_cache_disk_load_seconds_total Time spent loading prompts from the disk prompt cache in seconds.",
        "# TYPE llamacpp:prompt_cache_disk_load_seconds_total counter",
        "llamacpp:prompt_cache_disk_load_seconds_total 0.2",
        "# HELP llamacpp:prompt_cache_disk_evictions_total Number of files removed from the disk prompt cache.",
        "# TYPE llamacpp:prompt_cache_disk_evictions_total counter",
        "llamacpp:prompt_cache_disk_evictions_total 1",
        "# HELP llamacpp:prompt_cache_disk_skips_total Number of disk saves skipped by reason.",
        "# TYPE llamacpp:prompt_cache_disk_skips_total counter",
        'llamacpp:prompt_cache_disk_skips_total{reason="min_tokens"} 2',
        'llamacpp:prompt_cache_disk_skips_total{reason="quota"} 1',
        "# HELP llamacpp:prompt_cache_disk_files Number of files in the disk prompt cache directory.",
        "# TYPE llamacpp:prompt_cache_disk_files gauge",
        "llamacpp:prompt_cache_disk_files 3",
        "# HELP llamacpp:prompt_cache_disk_bytes Size of the disk prompt cache directory in bytes.",
        "# TYPE llamacpp:prompt_cache_disk_bytes gauge",
        "llamacpp:prompt_cache_disk_bytes 2097152",
    ]
    return "\n".join(lines) + "\n"


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def send_json(self, obj, status=200):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        if CHUNKED:
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            # Split into two chunks to exercise the decoder.
            half = len(body) // 2
            for part in (body[:half], body[half:]):
                if part:
                    self.wfile.write(b"%x\r\n" % len(part) + part + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
        else:
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?")[0]
        # Suffix-tolerant so tests can use a long base URL (the TUI appends
        # the endpoint to it); a real server only serves the exact paths.
        if path.endswith("/health"):
            if LOADING:
                self.send_json({"error": {"code": 503, "message": "Loading model"}}, 503)
            else:
                self.send_json({"status": "ok"})
        elif path.endswith("/props"):
            self.send_json(PROPS)
        elif path.endswith("/slots"):
            self.send_json(slots())
        elif path.endswith("/metrics"):
            if NO_METRICS:
                self.send_json({"error": "not found"}, 404)
                return
            body = metrics().encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; version=0.0.4")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path.endswith("/lora-adapters"):
            self.send_json(LORA)
        else:
            self.send_json({"error": "not found"}, 404)


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8099
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(f"mock llama-server on http://127.0.0.1:{port}", flush=True)
    srv.serve_forever()