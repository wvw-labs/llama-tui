#!/usr/bin/env python3
"""Mock server for the /compact + COMPACT=3 tests.

Like mock_server.py (tool call on the first request, streamed final answer
afterwards), plus:
- non-streaming POST /v1/chat/completions (stream=false, the shape the LLM
  summary request uses) -> JSON with a fixed summary in choices[0].message.
- Every chat request is appended to $CHAT_CAPTURE (one JSON object per line)
  so the test can check that the summary request happened and that the
  compacted history carries the summary as a system message.
"""
import json
import os
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CAPTURE = os.environ.get("CHAT_CAPTURE", "")
N_CTX = int(os.environ.get("N_CTX", "4096"))
# prompt_n reported in the stream timings: above COMPACT_THRESHOLD (default
# 80%) of N_CTX the client compacts automatically at the end of the turn
# (PROMPT_N env for tests)
PROMPT_N = int(os.environ.get("PROMPT_N", "24"))

TOOLS = [
    {
        "tool": "get_time",
        "display_name": "Get time",
        "type": "server",
        "permissions": {},
        "definition": {
            "type": "function",
            "function": {
                "name": "get_time",
                "description": "Return the current server time.",
                "parameters": {"type": "object", "properties": {}},
            },
        },
    },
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
            self._json({
                "model_path": "/models/mock-model-Q4_K_M.gguf",
                "build_info": "b9999-mock",
                "total_slots": 1,
                "is_sleeping": False,
                "default_generation_settings": {"n_ctx": N_CTX},
            })
        elif self.path == "/v1/models":
            self._json({"object": "list", "data": [{"id": "mock-model", "object": "model"}]})
        elif self.path == "/tools":
            self._json(TOOLS)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")

        if self.path == "/tools":
            tool = body.get("tool")
            if tool == "get_time":
                self._json({"plain_text_response": time.strftime("%Y-%m-%d %H:%M:%S")})
            else:
                self._json({"error": "unknown tool"}, 400)
            return

        if self.path == "/v1/chat/completions":
            if CAPTURE:
                with open(CAPTURE, "a", encoding="utf-8") as f:
                    f.write(json.dumps(body) + "\n")

            messages = body.get("messages", [])

            if not body.get("stream", True):
                # The LLM-summary request: fixed summary as the answer.
                self._json({
                    "choices": [{
                        "index": 0,
                        "message": {"role": "assistant",
                                    "content": "SUMMARY: the user asked questions, "
                                               "the assistant called get_time and answered."},
                        "finish_reason": "stop",
                    }],
                })
                return

            last_role = messages[-1]["role"] if messages else ""
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Connection", "close")
            self.end_headers()

            def sse(obj):
                self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
                self.wfile.flush()

            if last_role != "tool":
                sse({
                    "choices": [{
                        "index": 0,
                        "delta": {"role": "assistant", "tool_calls": [{
                            "index": 0, "id": "call_mock_1", "type": "function",
                            "function": {"name": "get_time", "arguments": "{}"},
                        }]},
                        "finish_reason": None,
                    }],
                })
                sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})
                self.wfile.write(b"data: [DONE]\n\n")
            else:
                for word in ["The ", "server ", "time ", "is ", "now."]:
                    sse({"choices": [{"index": 0, "delta": {"content": word}, "finish_reason": None}]})
                sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
                sse({"choices": [], "timings": {"prompt_n": PROMPT_N, "predicted_n": 5}})
                sse({"choices": [], "usage": {"prompt_tokens": PROMPT_N, "completion_tokens": 5,
                                              "total_tokens": PROMPT_N + 5}})
                self.wfile.write(b"data: [DONE]\n\n")


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(srv.server_address[1], flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()