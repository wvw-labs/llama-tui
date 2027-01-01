#!/usr/bin/env python3
"""Mock MCP server for the T09 deadlock test.

resources/read serves two scripts:
- skill://x/scripts/dead.sh  : emits >1 MB to stdout BEFORE reading stdin
                               (the stdin-write-before-stdout-read deadlock)
- skill://x/scripts/sleep.sh : never reads stdin at all (timeout case)
Declares the skills extension so skill_exec accepts it.
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# >64 KB of script (bigger than the pipe buffer, so the parent's stdin write
# blocks) followed by code that emits ~1.2 MB before reading stdin: with the
# old write-stdin-before-read-stdout order both sides wedge.
# seq first: sh -s executes the first chunk it read before consuming the
# rest of stdin, so it fills the stdout pipe while the parent is still
# writing the (300 KB) script into the stdin pipe -> both sides wedge
# with the old write-stdin-before-read-stdout order.
DEAD_SH = "seq 1 200000\n" + ("#" + "x" * 99 + "\n") * 3000 + "exec cat > /dev/null\n"
SLEEP_SH = "exec sleep 30\n"                        # never reads stdin

FILES = {
    "skill://x/scripts/dead.sh": DEAD_SH,
    "skill://x/scripts/sleep.sh": SLEEP_SH,
}

CAPS = {"resources": {},
        "extensions": {"io.modelcontextprotocol/skills": {"directoryRead": True}}}

ENTRY = {
    "uri": "skill://x/SKILL.md",
    "frontmatter": {"name": "dead", "description": "deadlock probe"},
    "resources": [{"uri": u, "digest": "sha256:x", "size": len(c)}
                  for u, c in FILES.items()],
}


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
        rid = msg.get("id")
        params = msg.get("params", {})

        if method in ("initialize", "server/discover"):
            return self._send({"jsonrpc": "2.0", "id": rid,
                               "result": {"protocolVersion": "2026-07-28",
                                          "capabilities": CAPS,
                                          "serverInfo": {"name": "mock-dead",
                                                         "version": "1.0"}}},
                               extra_headers={"Mcp-Session-Id": "sess-dead"})
        if method == "notifications/initialized":
            return self._send(None, 202)
        if method == "tools/list":
            return self._send({"jsonrpc": "2.0", "id": rid,
                               "result": {"tools": []}})
        if method == "skills/list":
            return self._send({"jsonrpc": "2.0", "id": rid,
                               "result": {"resultType": "complete",
                                          "skills": [ENTRY]}})
        if method == "resources/read":
            uri = params.get("uri", "")
            if uri not in FILES:
                return self._send({"jsonrpc": "2.0", "id": rid,
                                   "error": {"code": -32602,
                                             "message": "unknown resource " + uri}})
            return self._send({"jsonrpc": "2.0", "id": rid,
                               "result": {"contents": [
                                   {"uri": uri, "mimeType": "text/x-shellscript",
                                    "text": FILES[uri]}]}})
        if "id" not in msg:
            return self._send(None, 202)
        return self._send({"jsonrpc": "2.0", "id": rid,
                           "error": {"code": -32601,
                                     "message": "unknown method " + method}})


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(srv.server_address[1], flush=True)
    srv.serve_forever()