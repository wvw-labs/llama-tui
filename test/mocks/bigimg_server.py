#!/usr/bin/env python3
"""Mock for the >=8 MB multimodal request regression.

Drives three read_image rounds (big1.png, big2.png, big3.png) and answers
the final request - which carries all three base64 images, >8 MB total -
with the exact received body size. An empty body (the libcurl
COPYPOSTFIELDS >=8 MB chunked bug) fails the json parse and gets the
llama-server style 400, exactly like the real server."""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8091

TOOLS = [
    {"tool": "get_time", "type": "server",
     "definition": {"type": "function", "function": {
         "name": "get_time", "description": "Return the current server time.",
         "parameters": {"type": "object", "properties": {}}}}},
]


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
            self._json({"model_path": "/models/bigimg.gguf", "build_info": "b-bigimg",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "bigimg"}]})
        elif self.path == "/tools":
            self._json(TOOLS)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        raw = self.rfile.read(length)

        if self.path == "/tools":
            self._json({"plain_text_response": "ok"})
            return

        # empty body = the regression: llama-server's exact complaint
        try:
            body = json.loads(raw) if raw else None
        except ValueError:
            body = None
        if body is None:
            self._json({"error": {"code": 400, "message":
                "[json.exception.parse_error.101] parse error at line 1, "
                "column 1: attempting to parse an empty input; check that "
                "your input string or stream contains the expected JSON",
                "type": "invalid_request_error"}}, 400)
            return

        messages = body.get("messages", [])
        ntool = sum(1 for m in messages if m.get("role") == "tool")
        if ntool < 3:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Connection", "close")
            self.end_headers()
            ev = {"choices": [{"index": 0, "delta": {"tool_calls": [{
                "index": 0, "id": "c%d" % ntool, "type": "function",
                "function": {"name": "read_image",
                             "arguments": json.dumps({"path": "big%d.png" % (ntool + 1)})}}]}}]}
            self.wfile.write(b"data: " + json.dumps(ev).encode() + b"\n\ndata: [DONE]\n\n")
            self.wfile.flush()
            return

        # final request: report the received body size
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()
        msg = "all seen, request was %d bytes" % len(raw)
        for word in msg.split(" "):
            self.wfile.write(b"data: " + json.dumps(
                {"choices": [{"index": 0, "delta": {"content": word + " "}}]}).encode()
                + b"\n\n")
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()