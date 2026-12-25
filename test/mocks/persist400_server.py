#!/usr/bin/env python3
"""Mock with a PERMANENT 400 on any request that carries a tool result.

The bad-request self-healing drops the tool result and retries; the model
then re-issues the same tool call, the next request carries a tool result
again and gets rejected again. Without a turn-wide drop budget this loops
until the tool-round limit (300 rounds). With the budget the turn must end
with "Request failed" after at most 8 drops."""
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

ERR400 = {"error": {"code": 400, "message":
    "[json.exception.parse_error.101] parse error at line 1, column 1: "
    "attempting to parse an empty input; check that your input string or "
    "stream contains the expected JSON", "type": "invalid_request_error"}}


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
            self._json({"model_path": "/models/p400.gguf", "build_info": "b-p400",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "p400"}]})
        elif self.path == "/tools":
            self._json(TOOLS)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")

        if self.path == "/tools":
            self._json({"plain_text_response": "12:00"})
            return

        messages = body.get("messages", [])
        last = messages[-1] if messages else {}
        if last.get("role") == "tool":
            # permanent rejection of anything carrying a tool result
            self._json(ERR400, 400)
            return

        # plain user message -> ask for the tool call, forever
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()
        ev = {"choices": [{"index": 0, "delta": {"tool_calls": [{
            "index": 0, "id": "call_p400", "type": "function",
            "function": {"name": "get_time", "arguments": "{}"}}]}}]}
        self.wfile.write(b"data: " + json.dumps(ev).encode() + b"\n\ndata: [DONE]\n\n")
        self.wfile.flush()


ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()