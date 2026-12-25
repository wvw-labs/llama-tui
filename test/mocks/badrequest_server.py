#!/usr/bin/env python3
"""Mock llama-server that rejects requests whose JSON body contains a poison
marker: POISON -> HTTP 400 with an nlohmann parse error (the exact shape
llama-server returns when it cannot parse the request), MALFORMED -> HTTP 500
with a missing-closing-quote parse error (llama-server reports a broken body
as 500 when it never reaches the JSON parser). Once the client has dropped
the poisoned message, requests succeed again. The client must heal itself
(drop + retry) instead of leaving the session permanently broken."""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8097


class Handler(BaseHTTPRequestHandler):
    answered = 0  # successful chat completions, for distinguishable answers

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
        raw = self.rfile.read(length)
        if self.path != "/v1/chat/completions":
            body = b'{"error":"not found"}'
            self.send_response(404)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        if b"POISON" in raw or b"MALFORMED" in raw:
            # malformed body: 400 with an empty-input parse error (POISON),
            # or 500 with a missing-closing-quote error (MALFORMED)
            if b"MALFORMED" in raw:
                code, msg = 500, (
                    "[json.exception.parse_error.101] parse error at line 1, "
                    "column 42: invalid string: missing closing quote; last "
                    "read: '\"tell me MALFORMED')]")
            else:
                code, msg = 400, (
                    "[json.exception.parse_error.101] parse error at line 1, "
                    "column 1: attempting to parse an empty input; check that "
                    "your input string or stream contains the expected JSON")
            body = json.dumps({"error": {
                "code": code,
                "message": msg,
                "type": "invalid_request_error"}}).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        Handler.answered += 1
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        sse({"choices": [{"index": 0,
                          "delta": {"content": "answer %d" % Handler.answered},
                          "finish_reason": None}]})
        sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()