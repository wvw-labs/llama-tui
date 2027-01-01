#!/usr/bin/env python3
"""MCP server over streamable HTTP whose single tool is named by env.

MCP_TOOL_NAME (default "alpha_tool") names the one tool; the test runs two
instances and swaps mcp.json between them to verify that /mcp reload rebuilds
the tool list the model sees (T14).
"""
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

TOOL = os.environ.get("MCP_TOOL_NAME", "alpha_tool")

TOOLS = [{
    "name": TOOL,
    "description": "The one dynamic tool.",
    "inputSchema": {"type": "object", "properties": {}},
}]


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def _send(self, obj, status=200, extra_headers=None):
        body = json.dumps(obj).encode() if obj is not None else b""
        self.send_response(status)
        if obj is not None:
            self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        for k, v in (extra_headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if body:
            self.wfile.write(body)

    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0))
        raw = self.rfile.read(n)
        if self.path == "/v1/chat/completions":
            # chat answer that echoes the tool names the request carried,
            # so a test can verify which tool list the model was given
            try:
                body = json.loads(raw or b"{}")
            except ValueError:
                body = {}
            names = sorted(t.get("function", {}).get("name", "")
                           for t in body.get("tools", []))
            answer = "tools: " + ",".join(names)
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(("data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":" +
                              json.dumps(answer) + ",\"finish_reason\":null}}]}\n\n").encode())
            self.wfile.write(b'data: {"choices":[{"index":0,"delta":{},"finish_reason":"stop"}]}\n\n')
            self.wfile.write(b"data: [DONE]\n\n")
            return
        try:
            msg = json.loads(raw or b"{}")
        except ValueError:
            return self._send(None, 400)
        method = msg.get("method", "")
        rid = msg.get("id")
        if method == "initialize":
            resp = {"jsonrpc": "2.0", "id": rid,
                    "result": {"protocolVersion": "2026-07-28",
                               "capabilities": {"tools": {}},
                               "serverInfo": {"name": "dyn",
                                              "version": "1.0"}}}
            return self._send(resp, extra_headers={"Mcp-Session-Id": "sess-dyn"})
        if method == "notifications/initialized":
            return self._send(None, 202)
        if method == "tools/list":
            return self._send({"jsonrpc": "2.0", "id": rid,
                               "result": {"tools": TOOLS}})
        if method == "tools/call":
            # echo the tool name the server actually received (T15 routing test)
            name = (msg.get("params", {}).get("arguments", {}) or {}).get("_n", "")
            name = msg.get("params", {}).get("name", "?")
            return self._send({"jsonrpc": "2.0", "id": rid,
                               "result": {"content": [{"type": "text",
                                                       "text": "tool:" + name}]}})
        if "id" not in msg:
            return self._send(None, 202)
        return self._send({"jsonrpc": "2.0", "id": rid,
                           "error": {"code": -32601,
                                     "message": "unknown method " + method}})

    def do_GET(self):
        if self.path == "/props":
            self._send({"model_path": "/models/dyn.gguf", "build_info": "b-dyn",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._send({"data": [{"id": "dyn"}]})
        elif self.path == "/tools":
            self._send([])
        else:
            self._send({"error": "not found"}, 404)


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(srv.server_address[1], flush=True)
    srv.serve_forever()