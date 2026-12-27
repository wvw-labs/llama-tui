#!/usr/bin/env python3
"""Mock server for testing the image feature (user /img + LLM read_image).

Behavior of POST /v1/chat/completions, decided from the last message:
  - user message with array content (image attached via /img) -> "saw the image"
  - tool message with array content (read_image result)       -> "that is a.png"
  - plain user message                                        -> read_image tool call
  - anything else                                             -> "plain answer"
GET /tools offers one built-in tool (get_time); the client injects read_image.
"""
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
            self._json({"model_path": "/models/img-model.gguf", "build_info": "b-img",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "img-model"}]})
        elif self.path == "/tools":
            self._json(TOOLS)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")

        if self.path == "/tools":
            self._json({"plain_text_response": "ok: %s" % body.get("tool", "?")})
            return

        if self.path == "/v1/chat/completions":
            messages = body.get("messages", [])
            # llama-server parses multimodal content arrays strictly (j.at()):
            # text parts must carry "text", image parts "image_url". Reject
            # anything else with the same 500 the real server sends.
            for m in messages:
                c = m.get("content")
                if isinstance(c, list):
                    for part in c:
                        t = part.get("type")
                        if t == "text" and "text" not in part:
                            self._json({"error": {"code": 500, "message":
                                "Failed to parse messages: [json.exception."
                                "out_of_range.403] key 'text' not found",
                                "type": "server_error"}}, 500)
                            return
                        if t == "image_url" and "image_url" not in part:
                            self._json({"error": {"code": 500, "message":
                                "Failed to parse messages: key 'image_url' not found",
                                "type": "server_error"}}, 500)
                            return
            last = messages[-1] if messages else {}
            role = last.get("role", "")
            content = last.get("content")

            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Connection", "close")
            self.end_headers()

            def sse(obj):
                self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
                self.wfile.flush()

            def final(text):
                for word in text.split(" "):
                    sse({"choices": [{"index": 0, "delta": {"content": word + " "},
                                      "finish_reason": None}]})
                sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
                sse({"choices": [], "usage": {"prompt_tokens": 10,
                                              "completion_tokens": 5,
                                              "total_tokens": 15}})
                self.wfile.write(b"data: [DONE]\n\n")

            if role == "user" and isinstance(content, list):
                # the user attached images via /img: multimodal content array.
                # Report the MIME of the first image part so tests can verify
                # client-side webp/gif -> png conversion.
                mime = "none"
                for part in content:
                    if part.get("type") == "image_url":
                        url = part.get("image_url", {}).get("url", "")
                        mime = url.split(";")[0].replace("data:", "") or "none"
                        # verify the claimed MIME against the actual bytes
                        # (the client converts webp/gif to png)
                        import base64 as _b64
                        head, _, b64 = url.partition(",")
                        data = _b64.b64decode(b64) if b64 else b""
                        magic = {"image/png": b"\x89PNG", "image/jpeg": b"\xff\xd8\xff",
                                 "image/gif": b"GIF8", "image/webp": b"RIFF",
                                 "image/bmp": b"BM"}.get(mime, b"?")
                        if not data.startswith(magic):
                            mime = mime + "(bytes=" + repr(data[:4]) + ")"
                        elif mime == "image/png" and len(data) >= 24:
                            import struct as _st
                            w, h = _st.unpack(">II", data[16:24])
                            mime += "(%dx%d)" % (w, h)
                        break
                final("saw " + mime + " image")
            elif role == "tool" and isinstance(content, list):
                # read_image answered with a multimodal tool result
                final("that is a.png")
            elif role == "user":
                # IMG_READ_PATH picks the file the tool call asks for
                import os as _os
                path = _os.environ.get("IMG_READ_PATH", "a.png")
                sse({"choices": [{"index": 0, "delta": {"role": "assistant",
                    "tool_calls": [{"index": 0, "id": "call_img_1", "type": "function",
                        "function": {"name": "read_image",
                                     "arguments": json.dumps({"path": path})}}]},
                    "finish_reason": None}]})
                sse({"choices": [{"index": 0, "delta": {},
                                  "finish_reason": "tool_calls"}]})
                self.wfile.write(b"data: [DONE]\n\n")
            else:
                final("plain answer")
            return

        self._json({"error": "not found"}, 404)


if __name__ == "__main__":
    print("img mock server auf http://127.0.0.1:%d" % PORT)
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
