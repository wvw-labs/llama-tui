#!/usr/bin/env python3
"""Mock for the T08 test: a long tool turn with a tiny context window.

Every request that ends with a user or tool message triggers another tool
call (30 rounds); the request after the 30th tool result gets the final
answer. /props reports n_ctx=1000 and the stream timings report
prompt_n=900 (> 80% threshold), so the mid-turn compaction runs on every
round: the request sizes must stay bounded and the tool_call/tool pairs
must stay intact.
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PROMPT_N = 900
ROUNDS = 30


class Handler(BaseHTTPRequestHandler):
    round = 0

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
            self._json({"model_path": "/models/tr.gguf", "build_info": "b-tr",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 1000}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "tr"}]})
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

        # server-side round counter: the client trims old tool results out of
        # the request, so counting them there would never reach ROUNDS
        Handler.round += 1
        n_tool = Handler.round - 1

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        if n_tool >= ROUNDS:
            for word in ["answer", "after", str(ROUNDS), "rounds."]:
                sse({"choices": [{"index": 0, "delta": {"content": word + " "},
                                  "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        else:
            sse({"choices": [{"index": 0, "delta": {"role": "assistant",
                "tool_calls": [{"index": 0, "id": "call_r%d" % n_tool,
                                "type": "function",
                                "function": {"name": "noop",
                                             "arguments": json.dumps({"i": n_tool})}}]},
                "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {},
                              "finish_reason": "tool_calls"}]})
        sse({"choices": [], "timings": {"prompt_n": PROMPT_N, "predicted_n": 3}})
        sse({"choices": [], "usage": {"prompt_tokens": PROMPT_N,
                                      "completion_tokens": 3,
                                      "total_tokens": PROMPT_N + 3}})
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(srv.server_address[1], flush=True)
    srv.serve_forever()