#!/usr/bin/env python3
"""Chat mock for the T09 test: one skill_exec call, then the final answer.

SKILLDEAD_URI picks the script (skill://x/scripts/dead.sh = emits >1 MB
before reading stdin; skill://x/scripts/sleep.sh = never reads stdin).
"""
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

URI = os.environ.get("SKILLDEAD_URI", "skill://x/scripts/dead.sh")


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def _json(self, obj, status=200):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/props":
            self._json({"model_path": "/models/sd.gguf", "build_info": "b-sd",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "sd"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")
        if self.path == "/tools":
            self._json({"plain_text_response": "ok"})
            return
        if self.path != "/v1/chat/completions":
            self._json({"error": "not found"}, 404)
            return

        messages = body.get("messages", [])
        last = messages[-1] if messages else {}

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        if last.get("role") == "tool":
            for word in ["done", "after", "exec."]:
                sse({"choices": [{"index": 0,
                                  "delta": {"content": word + " "},
                                  "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
            self.wfile.write(b"data: [DONE]\n\n")
        else:
            sse({"choices": [{"index": 0, "delta": {"role": "assistant",
                "tool_calls": [{"index": 0, "id": "call_sd_1",
                                "type": "function",
                                "function": {
                                    "name": "skill_exec",
                                    "arguments": json.dumps(
                                        {"server": "skilldead", "uri": URI})}}]},
                "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {},
                              "finish_reason": "tool_calls"}]})
            self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(srv.server_address[1], flush=True)
    srv.serve_forever()