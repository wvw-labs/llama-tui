#!/usr/bin/env python3
"""Mock for the T07 test: COMPACT=2 restart that ALWAYS falls back.

- /props reports a tiny context (n_ctx=512).
- streaming chat requests answer plainly and report prompt_n=450 (> 80% of
  512), so the end-of-turn threshold check triggers the session restart.
- the non-streaming continuation-prompt request answers with EMPTY content,
  so compact_restart_session() takes the "Continuation prompt empty -
  falling back to trimming" path and returns false.

T07: that early return used to leave g_compact_in_restart set, disabling
compaction for the rest of the session - the second turn below must trigger
the restart (and the fallback warning) just like the first.
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PROMPT_N = 450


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
            self._json({"model_path": "/models/cf.gguf", "build_info": "b-cf",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 512}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "cf"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")
        if self.path != "/v1/chat/completions":
            self._json({"error": "not found"}, 404)
            return

        if not body.get("stream", True):
            # the continuation-prompt request: empty answer -> fallback
            self._json({"choices": [{"index": 0,
                                     "message": {"role": "assistant",
                                                 "content": ""},
                                     "finish_reason": "stop"}]})
            return

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        for word in ["done ", "after ", "round."]:
            sse({"choices": [{"index": 0, "delta": {"content": word},
                              "finish_reason": None}]})
        sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        sse({"choices": [], "timings": {"prompt_n": PROMPT_N, "predicted_n": 3}})
        sse({"choices": [], "usage": {"prompt_tokens": PROMPT_N,
                                      "completion_tokens": 3,
                                      "total_tokens": PROMPT_N + 3}})
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    import os
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(srv.server_address[1], flush=True)
    srv.serve_forever()