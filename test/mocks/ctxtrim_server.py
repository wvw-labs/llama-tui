#!/usr/bin/env python3
"""Mock llama-server with a tiny context (n_ctx=512) that always reports a
prompt of 500 tokens (timings.prompt_n) - above the 80% compaction
threshold. Captures every chat request as one JSON line (CONTEXT_CAPTURE
env var) so tests can check that old messages are actually dropped."""
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8093
CAPTURE = os.environ.get("CONTEXT_CAPTURE", "capture.jsonl")


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        body = json.dumps({"model_path": "/models/mock.gguf", "build_info": "b-mock",
                           "total_slots": 1,
                           "default_generation_settings": {"n_ctx": 512}}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")
        if self.path == "/v1/chat/completions":
            with open(CAPTURE, "a", encoding="utf-8") as f:
                f.write(json.dumps(body) + "\n")
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Connection", "close")
            self.end_headers()

            def sse(obj):
                self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
                self.wfile.flush()

            sse({"choices": [{"index": 0, "delta": {"content": "ok "},
                              "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
            # timings with a prompt just above 80% of n_ctx=512 -> compaction fires
            sse({"timings": {"prompt_n": 500, "predicted_n": 2,
                             "predicted_per_second": 100.0}})
            self.wfile.write(b"data: [DONE]\n\n")
            return

        body = b'{"error":"not found"}'
        self.send_response(404)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()