#!/usr/bin/env python3
"""Mock of a model stuck in a thinking loop: the first request streams
reasoning that cycles through a fixed set of sentences and never reaches the
answer. A working loop guard must cut the stream off and send the nudge
"Genug nachgedacht, jetzt wird gearbeitet." - this mock then answers the
follow-up request directly (and complains if the nudge is missing)."""
import json
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8093

# The loop: six distinct sentences (> 12 chars each), cycled forever. With
# the default threshold (same unit 4x in the window) the guard must trip
# after ~24 units.
LOOP_SENTENCES = [
    "Wait, I should double check that assumption again",
    "Actually, let me reconsider the problem from scratch",
    "Hmm, but maybe there is another angle to consider",
    "Let me restate the question to make sure I understand",
    "On the other hand, the first approach could still work",
    "I need to verify each step one more time carefully",
]
LOOP_UNITS = 100        # units the mock would stream if never cut off
UNIT_DELAY = 0.01       # slow enough that the guard trips mid-stream


class Handler(BaseHTTPRequestHandler):
    requests = 0

    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        body = json.dumps({"model_path": "/models/loop.gguf", "build_info": "b-loop",
                           "total_slots": 1,
                           "default_generation_settings": {"n_ctx": 4096}}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        req = json.loads(self.rfile.read(length) or b"{}")
        if self.path != "/v1/chat/completions":
            body = b'{"error":"not found"}'
            self.send_response(404)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return

        Handler.requests += 1
        first = Handler.requests == 1

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()

        def sse(obj):
            data = b"data: " + json.dumps(obj).encode() + b"\n\n"
            self.wfile.write(b"%x\r\n" % len(data) + data + b"\r\n")
            self.wfile.flush()

        try:
            if first:
                # Looping reasoning, never an answer (until cut off).
                for i in range(LOOP_UNITS):
                    sse({"choices": [{"index": 0,
                                      "delta": {"reasoning_content":
                                                LOOP_SENTENCES[i % len(LOOP_SENTENCES)] + ". "},
                                      "finish_reason": None}]})
                    time.sleep(UNIT_DELAY)
                answer = "LOOP-ANSWER-NEVER-SEEN"
            else:
                # The nudge must be the last message of the follow-up request.
                msgs = req.get("messages", [])
                last = msgs[-1].get("content", "") if msgs else ""
                answer = "direct answer after nudge" if "genug nachgedacht" in last.lower() \
                    else "NUDGE-MISSING"
            sse({"choices": [{"index": 0, "delta": {"content": answer + " "},
                              "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass  # client cut the stream off - that is what the test wants


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()