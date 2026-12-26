#!/usr/bin/env python3
"""Mock for the resend-dedup regression (multimodal user messages).

Counts the user messages whose comparable text equals the last user
message's text:
  - count >= 2  -> answers "DUPLICATE seen N" (the history stacked the
                   identical message; the model would say "the user keeps
                   resending the same message")
  - count == 1  -> one read_image tool round, then a slow word-by-word
                   answer "once, single user message" (the slow stream gives
                   the test a window to Ctrl+C and produce an interrupted
                   turn with the user message intact)."""
import json
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8091

TOOLS = [
    {"tool": "get_time", "type": "server",
     "definition": {"type": "function", "function": {
         "name": "get_time", "description": "Return the current server time.",
         "parameters": {"type": "object", "properties": {}}}}},
]


def msg_text(m):
    c = m.get("content")
    if isinstance(c, str):
        return c
    if isinstance(c, list):
        return "\n".join(p.get("text", "") for p in c
                         if p.get("type") == "text")
    return ""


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
            self._json({"model_path": "/models/resend.gguf", "build_info": "b-resend",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "resend"}]})
        elif self.path == "/tools":
            self._json(TOOLS)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")

        if self.path == "/tools":
            self._json({"plain_text_response": "ok"})
            return

        messages = body.get("messages", [])
        users = [m for m in messages if m.get("role") == "user"]
        if not users:
            self._json({"error": "no user message"}, 400)
            return
        last_text = msg_text(users[-1])
        n = sum(1 for m in users if msg_text(m) == last_text)

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        if n >= 2:
            # the history stacked the identical user message
            for word in ("DUPLICATE seen %d - the history stacked the same "
                         "user message" % n).split(" "):
                sse({"choices": [{"index": 0, "delta": {"content": word + " "}}]})
            sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
            sse({"choices": []})
            return

        # n == 1: one read_image tool round, then a slow word-by-word answer
        # (the slow stream is the Ctrl+C window that produces an interrupted
        # turn with the user message intact)
        sse({"choices": [{"index": 0, "delta": {"tool_calls": [{
            "index": 0, "id": "c_resend", "type": "function",
            "function": {"name": "read_image",
                         "arguments": json.dumps({"path": "a.png"})}}]}}]})
        sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})
        words = ("once, single user message").split(" ")
        for i in range(24):
            time.sleep(0.15)
            try:
                self.wfile.write(b"data: " + json.dumps(
                    {"choices": [{"index": 0,
                                  "delta": {"content": words.pop(0) + " "}}]}).encode()
                    + b"\n\n")
                self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                return


ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()