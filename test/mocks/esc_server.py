#!/usr/bin/env python3
"""Mock for the T12 test: streams escape sequences and a split UTF-8 char.

The answer contains an OSC title sequence (ESC ]0;PWNED BEL), a clear-screen
(CSI 2J), colour codes, and a "ü" sent as two raw writes (0xC3 / 0xBC) so a
naive per-chunk sanitizer would split it into U+FFFD.
"""
import json
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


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
            self._json({"model_path": "/models/esc.gguf", "build_info": "b-esc",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "esc"}]})
        elif self.path == "/tools":
            tool_def = {
                "tool": "get_time", "type": "server",
                "definition": {"type": "function", "function": {
                    "name": "get_time", "description": "time",
                    "parameters": {"type": "object", "properties": {}}}},
            }
            self._json([tool_def])
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")
        if self.path == "/tools":
            # tool result with escape sequences (stderr must sanitize)
            self._json({"plain_text_response": "now \x1b[31mRED\x1b[0m \x1b]0;T\x07"})
            return
        if self.path != "/v1/chat/completions":
            self._json({"error": "not found"}, 404)
            return

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        # first request: tool call; second: the escaped answer
        messages = body.get("messages", [])
        last_role = messages[-1].get("role") if messages else ""
        if last_role != "tool":
            sse({"choices": [{"index": 0, "delta": {"tool_calls": [{
                "index": 0, "id": "call_e1", "type": "function",
                "function": {"name": "get_time", "arguments": "{}"}}]},
                "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})
            self.wfile.write(b"data: [DONE]\n\n")
            return

        # the answer, chunk by chunk: ESC sequences + multi-byte UTF-8
        chunks = [
            "hello\x1b]0;PWNED\x07world\x1b[2J",
            "\x1b[31mred\x1b[0m ",
            "gr\u00fc",
            "en \u00e9done",
        ]
        for i, c in enumerate(chunks):
            sse({"choices": [{"index": 0, "delta": {"content": c},
                              "finish_reason": "stop" if i == len(chunks) - 1 else None}]})
            time.sleep(0.05)
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(srv.server_address[1], flush=True)
    srv.serve_forever()