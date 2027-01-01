#!/usr/bin/env python3
"""Mock llama-server for long agentic turns and the /compact session restart.

- No server tools (/tools = []), so the client injects its built-ins
  (write_file & co. via docker exec).
- Chat: while the last user message is the COMPACT_PROMPT instruction, answer
  with a write_file tool call (the model documents the state); while it is the
  COMPACT_RESUME instruction, answer with the fixed resume prompt text;
  otherwise do ROUNDS step-tool rounds, then a final answer.
- n_ctx is tiny (16) so the context threshold trips immediately.
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8103
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 8

TODO_MARK = "Dokumentiere den Stand"
RESUME_MARK = "neu gestartet wirst"
RESUME_TEXT = "CWD=/work - see TODO.md - open: finish the parser - next: write tests"


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    # server-side step counter: the client trims old tool results out of the
    # request (mid-turn compaction), so counting them there would never reach
    # ROUNDS
    steps = 0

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
            self._json({"model_path": "/m.gguf", "build_info": "b-rounds",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 16}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "rounds-model"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(n) or b"{}")
        if self.path == "/tools":
            return self._json({"plain_text_response": "step ok"})
        if self.path != "/v1/chat/completions":
            return self._json({"error": "not found"}, 404)
        msgs = body.get("messages", [])
        last = ""
        for m in reversed(msgs):
            if m.get("role") == "user":
                c = m.get("content")
                last = c if isinstance(c, str) else ""
                break
        last_role = msgs[-1].get("role") if msgs else ""
        if last_role == "tool":
            Handler.steps += 1
        else:
            Handler.steps = 0
        n_tool = Handler.steps
        stream = body.get("stream", True)
        if not stream:
            # non-streaming request (the continuation-prompt round)
            content = RESUME_TEXT if RESUME_MARK in last else "plain answer"
            return self._json({"choices": [{"index": 0,
                                            "message": {"role": "assistant",
                                                        "content": content},
                                            "finish_reason": "stop"}],
                               "usage": {"prompt_tokens": max(1, len(msgs)),
                                          "completion_tokens": 5}})
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        if TODO_MARK in last and last_role == "user":
            sse({"choices": [{"index": 0,
                              "delta": {"role": "assistant", "tool_calls": [{
                                  "index": 0, "id": "call_todo", "type": "function",
                                  "function": {"name": "write_file", "arguments": json.dumps(
                                      {"path": "TODO.md",
                                       "content": "- finish the parser\n- write tests\n"})}}]},
                              "finish_reason": "tool_calls"}]})
        elif TODO_MARK in last:
            # the tool result is in: the documentation round is done
            sse({"choices": [{"index": 0,
                              "delta": {"role": "assistant",
                                        "content": "state documented in TODO.md"},
                              "finish_reason": "stop"}]})
        elif RESUME_MARK in last:
            sse({"choices": [{"index": 0,
                              "delta": {"role": "assistant", "content": RESUME_TEXT},
                              "finish_reason": "stop"}]})
        elif n_tool < ROUNDS:
            sse({"choices": [{"index": 0,
                              "delta": {"role": "assistant", "tool_calls": [{
                                  "index": 0, "id": "call_%d" % n_tool, "type": "function",
                                  "function": {"name": "step", "arguments": "{}"}}]},
                              "finish_reason": "tool_calls"}]})
        else:
            sse({"choices": [{"index": 0,
                              "delta": {"role": "assistant",
                                        "content": "done after %d rounds" % ROUNDS},
                              "finish_reason": "stop"}]})
        sse({"choices": [], "usage": {"prompt_tokens": max(1, len(msgs)),
                                      "completion_tokens": 5}})
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()