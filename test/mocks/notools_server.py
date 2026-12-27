#!/usr/bin/env python3
"""Mock eines llama-servers OHNE eingebaute Tools (/tools leer).

llama-tui soll in dem Fall seine eigenen Built-ins (read_file,
exec_shell_command, ...) anbieten. Simuliert: GET /props, GET /v1/models,
GET /tools -> [].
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
            self._json({
                "model_path": "/models/mock-model-Q4_K_M.gguf",
                "build_info": "b9999-mock",
                "total_slots": 1,
                "is_sleeping": False,
                "default_generation_settings": {"n_ctx": 4096},
            })
        elif self.path == "/v1/models":
            self._json({"object": "list", "data": [{"id": "mock-model", "object": "model"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self._json({"error": "not found"}, 404)


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8310
    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()