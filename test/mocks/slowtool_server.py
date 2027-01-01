#!/usr/bin/env python3
"""Mock for the T23 test: a tool call that runs long enough to abort.

A plain user message triggers an exec_shell_command tool call ("sleep 30");
the tool result gets the final answer. With CTRL+C during the sleep the
client must kill the tool and end the turn - never reach "done after tool".
"""
import json
import sys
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
            self._json({"model_path": "/models/st.gguf", "build_info": "b-st",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "st"}]})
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

        def final(text):
            for word in text.split(" "):
                sse({"choices": [{"index": 0,
                                  "delta": {"content": word + " "},
                                  "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {},
                              "finish_reason": "stop"}]})
            self.wfile.write(b"data: [DONE]\n\n")

        if last.get("role") == "tool":
            final("done after tool")
        elif last.get("role") == "user":
            sse({"choices": [{"index": 0, "delta": {"role": "assistant",
                "tool_calls": [{"index": 0, "id": "call_st_1",
                                "type": "function",
                                "function": {
                                    "name": "exec_shell_command",
                                    "arguments": json.dumps(
                                        {"command": "sleep 30"})}}]},
                "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {},
                              "finish_reason": "tool_calls"}]})
            self.wfile.write(b"data: [DONE]\n\n")
        else:
            final("plain answer")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    from http.server import ThreadingHTTPServer
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(srv.server_address[1], flush=True)
    srv.serve_forever()