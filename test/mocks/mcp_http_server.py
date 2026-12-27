#!/usr/bin/env python3
"""Mock eines MCP-Servers ueber Streamable HTTP (llama-tui mcp.json Tests).

POST <anything>: JSON-RPC 2.0. initialize -> result + Mcp-Session-Id-Header,
notifications/initialized -> 202, tools/list -> add/greet, tools/call ->
add summiert, greet begruesst. Antworten als application/json.
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

TOOLS = [
    {
        "name": "add",
        "description": "Add two integers.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "a": {"type": "integer", "description": "First number"},
                "b": {"type": "integer", "description": "Second number"},
            },
            "required": ["a", "b"],
        },
    },
    {
        "name": "greet",
        "description": "Greet someone.",
        "inputSchema": {
            "type": "object",
            "properties": {"name": {"type": "string", "description": "Who to greet"}},
            "required": ["name"],
        },
    },
    {
        "name": "fail",
        "description": "Always fails (isError result).",
        "inputSchema": {"type": "object", "properties": {}},
    },
]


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
        try:
            msg = json.loads(self.rfile.read(n) or b"{}")
        except ValueError:
            return self._send(None, 400)
        method = msg.get("method", "")
        is_notification = "id" not in msg

        if method == "initialize":
            return self._send(
                {"jsonrpc": "2.0", "id": msg["id"],
                 "result": {"protocolVersion": "2024-11-05",
                            "capabilities": {"tools": {}},
                            "serverInfo": {"name": "mock-mcp-http", "version": "1.0"}}},
                extra_headers={"Mcp-Session-Id": "sess-123"})
        if method == "notifications/initialized":
            return self._send(None, 202)
        if method == "tools/list":
            return self._send({"jsonrpc": "2.0", "id": msg["id"],
                               "result": {"tools": TOOLS}})
        if method == "tools/call":
            params = msg.get("params", {})
            name = params.get("name")
            args = params.get("arguments", {})
            if name == "add":
                text = str(int(args.get("a", 0)) + int(args.get("b", 0)))
            elif name == "greet":
                text = "Hello, %s!" % args.get("name", "?")
            elif name == "fail":
                return self._send({"jsonrpc": "2.0", "id": msg["id"],
                                   "result": {"content": [{"type": "text",
                                                           "text": "boom"}],
                                              "isError": True}})
            else:
                return self._send({"jsonrpc": "2.0", "id": msg["id"],
                                   "error": {"code": -32601,
                                             "message": "unknown tool " + str(name)}})
            return self._send({"jsonrpc": "2.0", "id": msg["id"],
                               "result": {"content": [{"type": "text", "text": text}],
                                          "isError": False}})
        if is_notification:
            return self._send(None, 202)
        return self._send({"jsonrpc": "2.0", "id": msg.get("id"),
                           "error": {"code": -32601, "message": "unknown method"}})


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8300
    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()