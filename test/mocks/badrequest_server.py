#!/usr/bin/env python3
"""Mock llama-server for bad-request self-healing tests.

Rejection rules for POST /v1/chat/completions (checked in this order):
- body contains MALFORMED -> HTTP 500 with a missing-closing-quote parse
  error (llama-server reports a broken body as 500 when it never reaches
  the JSON parser)
- body contains POISON -> HTTP 400 with an nlohmann empty-input parse error
- last message is an assistant message with tool_calls -> HTTP 400
  "Cannot continue an assistant message that contains tool calls."
  (llama-server behaviour)

Flow: the first time a user message is seen, the mock answers with a tool
call; POST /tools answers with "ok" - except when that user message was
"work", whose tool result carries POISON, so the next round is rejected and
the client must drop the tool result (leaving the dangling assistant message
behind), then the dangling message, and finally get a plain answer. A user
message seen before is answered plainly."""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8097


class Handler(BaseHTTPRequestHandler):
    answered = 0
    seen_users = set()
    last_user = ""

    def log_message(self, fmt, *args):
        pass

    def _sse(self, deltas):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        for d in deltas:
            sse({"choices": [{"index": 0, "delta": d, "finish_reason": None}]})
        sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        self.wfile.write(b"data: [DONE]\n\n")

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
        raw = self.rfile.read(length)
        if self.path == "/tools":
            body = json.loads(raw or b"{}")
            tool = body.get("tool", "?")
            result = ("ok: %s" % tool) if Handler.last_user != "work" else "POISON: tool output"
            out = json.dumps({"plain_text_response": result}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(out)))
            self.end_headers()
            self.wfile.write(out)
            return
        if self.path != "/v1/chat/completions":
            body = b'{"error":"not found"}'
            self.send_response(404)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        req = json.loads(raw or b"{}")
        msgs = req.get("messages", [])
        last = msgs[-1] if msgs else {}

        if b"MALFORMED" in raw:
            code, msg = 500, (
                "[json.exception.parse_error.101] parse error at line 1, "
                "column 42: invalid string: missing closing quote; last "
                "read: '\\\"tell me MALFORMED')]")
        elif b"POISON" in raw:
            code, msg = 400, (
                "[json.exception.parse_error.101] parse error at line 1, "
                "column 1: attempting to parse an empty input; check that "
                "your input string or stream contains the expected JSON")
        elif last.get("role") == "assistant" and last.get("tool_calls"):
            code, msg = 400, "Cannot continue an assistant message that contains tool calls."
        else:
            code = 0
        if code:
            body = json.dumps({"error": {
                "code": code, "message": msg,
                "type": "invalid_request_error"}}).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        if last.get("role") == "user":
            text = last.get("content", "")
            Handler.last_user = text
            if text not in Handler.seen_users:
                Handler.seen_users.add(text)
                self._sse([{"tool_calls": [{"index": 0, "id": "call_1",
                                            "function": {"name": "get_time",
                                                         "arguments": "{}"}}]}])
                return

        Handler.answered += 1
        self._sse([{"content": "answer %d" % Handler.answered}])


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()