#!/usr/bin/env python3
"""Mock eines MCP-Servers ueber den HTTP+SSE-Transport (llama-tui Tests).

GET /sse   -> SSE-Stream: erst "event: endpoint" mit der POST-URL, danach
              kommen alle JSON-RPC-Antworten als data-Events.
POST /messages?sid=N -> 202, die Antwort geht ueber den Stream zurueck.

Tools: add (Summe), greet ("Hello, <name>!").
"""
import json
import queue
import sys
import threading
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
]

# sid -> queue of JSON-RPC responses for the open SSE stream
SESSIONS = {}
SESSION_LOCK = threading.Lock()
_next_sid = [0]


def handle_msg(msg):
    """JSON-RPC -> response object (None for notifications)."""
    method = msg.get("method", "")
    mid = msg.get("id")
    if method == "initialize":
        return {"jsonrpc": "2.0", "id": mid,
                "result": {"protocolVersion": "2024-11-05",
                           "capabilities": {"tools": {}},
                           "serverInfo": {"name": "mock-mcp-sse", "version": "1.0"}}}
    if method == "notifications/initialized":
        return None
    if method == "tools/list":
        return {"jsonrpc": "2.0", "id": mid, "result": {"tools": TOOLS}}
    if method == "tools/call":
        params = msg.get("params", {})
        name = params.get("name")
        args = params.get("arguments", {})
        if name == "add":
            text = str(int(args.get("a", 0)) + int(args.get("b", 0)))
        elif name == "greet":
            text = "Hello, %s!" % args.get("name", "?")
        else:
            return {"jsonrpc": "2.0", "id": mid,
                    "error": {"code": -32601, "message": "unknown tool " + str(name)}}
        return {"jsonrpc": "2.0", "id": mid,
                "result": {"content": [{"type": "text", "text": text}],
                           "isError": False}}
    if mid is None:
        return None
    return {"jsonrpc": "2.0", "id": mid,
            "error": {"code": -32601, "message": "unknown method"}}


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"  # close-delimited responses

    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        if not self.path.startswith("/sse"):
            self.send_response(404)
            self.end_headers()
            return
        with SESSION_LOCK:
            _next_sid[0] += 1
            sid = str(_next_sid[0])
            q = queue.Queue()
            SESSIONS[sid] = q
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()
        self.wfile.write(b"event: endpoint\ndata: /messages?sid=" + sid.encode() + b"\n\n")
        self.wfile.flush()
        try:
            while True:
                resp = q.get()
                self.wfile.write(b"data: " + json.dumps(resp).encode() + b"\n\n")
                self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass
        finally:
            with SESSION_LOCK:
                SESSIONS.pop(sid, None)

    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0))
        try:
            msg = json.loads(self.rfile.read(n) or b"{}")
        except ValueError:
            self.send_response(400)
            self.end_headers()
            return
        sid = None
        if "sid=" in self.path:
            sid = self.path.split("sid=", 1)[1].split("&", 1)[0]
        resp = handle_msg(msg)
        if sid and resp is not None:
            with SESSION_LOCK:
                q = SESSIONS.get(sid)
            if q is not None:
                q.put(resp)
        self.send_response(202)
        self.send_header("Content-Length", "0")
        self.end_headers()


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8301
    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()