#!/usr/bin/env python3
"""Mock llama-server for the media-marker regression (llama.cpp #27249).

/props publishes a randomized media_marker, exactly like a vision server.
The first tool call is answered with a /props-style JSON blob containing
that marker - what an agent gets when it curls the server's own /props as
a tool call. Any chat completion whose body still contains the raw marker
is rejected the way llama-server does: HTTP 400 "Failed to tokenize
prompt" - a permanent error that wedges the session until the client
scrubs the marker from its messages."""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8097

MARKER = "<__media_zz9x11__>"
PROPS_BLOB = json.dumps({
    "model_path": "/models/mock.gguf",
    "media_marker": MARKER,
    "default_generation_settings": {"n_ctx": 512},
})


class Handler(BaseHTTPRequestHandler):
    answered = 0
    seen_users = set()

    def log_message(self, fmt, *args):
        pass

    def _json(self, obj, status=200):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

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
        if self.path == "/props":
            self._json(json.loads(PROPS_BLOB))
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "mock-model"}]})
        elif self.path == "/tools":
            self._json([{"tool": "exec_shell_command", "type": "builtin",
                         "definition": {"type": "function", "function": {
                             "name": "exec_shell_command",
                             "description": "Run a shell command.",
                             "parameters": {"type": "object", "properties": {
                                 "command": {"type": "string"}}}}}}])
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        raw = self.rfile.read(length)
        if self.path == "/tools":
            body = json.loads(raw or b"{}")
            tool = body.get("tool", "?")
            # the agent curled /props: the tool output quotes the marker
            result = ("curl said: %s plus legacy <__media__> literal" % PROPS_BLOB)
            self._json({"plain_text_response": result})
            return
        if self.path != "/v1/chat/completions":
            self._json({"error": "not found"}, 404)
            return

        # llama-server's mtmd tokenization: a marker without a matching
        # image is a hard, permanent error
        if b"<__media_" in raw:
            self._json({"error": {
                "code": 400, "message": "Failed to tokenize prompt",
                "type": "invalid_request_error"}}, 400)
            return

        req = json.loads(raw or b"{}")
        msgs = req.get("messages", [])
        last = msgs[-1] if msgs else {}
        if last.get("role") == "user":
            text = last.get("content", "")
            if text not in Handler.seen_users:
                Handler.seen_users.add(text)
                self._sse([{"tool_calls": [{"index": 0, "id": "call_1",
                                            "function": {"name": "exec_shell_command",
                                                         "arguments": json.dumps(
                                                             {"command": "curl -s http://llama:8080/props"})}}]}])
                return

        Handler.answered += 1
        self._sse([{"content": "answer %d" % Handler.answered}])


if __name__ == "__main__":
    print("mediamarker mock server auf http://127.0.0.1:%d" % PORT)
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()