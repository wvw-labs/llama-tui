#!/usr/bin/env python3
"""Mock of a llama-server running with an API key: every endpoint answers
401 unless the request carries "Authorization: Bearer s3cret". Used by
tui_auth_test.py to check that LLAMA_TUI_API_KEY / /set API_KEY=... are
sent on every request (info fetch, chat, tools).
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8101
KEY = "s3cret"


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def _authed(self) -> bool:
        return self.headers.get("Authorization") == "Bearer " + KEY

    def _json(self, obj, status=200):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _unauthorized(self):
        self._json({"error": {"message": "Invalid API Key", "type": "auth_error"}}, 401)

    def do_GET(self):
        if not self._authed():
            self._unauthorized()
            return
        if self.path == "/props":
            self._json({"model_path": "/models/auth-model.gguf", "build_info": "b-auth",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"object": "list", "data": [{"id": "auth-model", "object": "model"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        if not self._authed():
            self._unauthorized()
            return
        length = int(self.headers.get("Content-Length", 0))
        self.rfile.read(length)
        if self.path == "/v1/chat/completions":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(b'data: {"choices":[{"index":0,"delta":{"role":"assistant",'
                             b'"content":"authed answer"},"finish_reason":null}]}\n\n')
            self.wfile.write(b'data: {"choices":[],"usage":{"prompt_tokens":5,'
                             b'"completion_tokens":2}}\n\n')
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        else:
            self._json({"error": "not found"}, 404)


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()