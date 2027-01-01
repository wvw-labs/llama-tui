#!/usr/bin/env python3
"""Mock MCP server serving one skill over SEP-2640 (io.modelcontextprotocol/skills).

Streamable HTTP (POST = JSON-RPC, answers as application/json). Declares the
extension in server/discover AND initialize (capabilities.extensions), implements
skills/list, skills/get, resources/read and resources/directory/read for one
skill with a script under scripts/.
"""
import json
import os
import sys

FLAKY_FAILS = int(os.environ.get("FLAKY_FAILS", "4"))
_flaky_left = [FLAKY_FAILS]
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8102

SKILL_MD = """---
name: hello
description: Greet someone by running the bundled script
---

# hello

Run `scripts/hello.sh NAME` to greet.
"""

HELLO_SH = "#!/bin/sh\necho hello $1\n"

ENTRY = {
    "uri": "skill://hello/SKILL.md",
    "frontmatter": {"name": "hello", "description": "Greet someone by running the bundled script"},
    "resources": [
        {"uri": "skill://hello/SKILL.md", "digest": "sha256:aaa", "size": len(SKILL_MD)},
        {"uri": "skill://hello/scripts/hello.sh", "digest": "sha256:bbb", "size": len(HELLO_SH)},
    ],
}

FILES = {
    "skill://hello/SKILL.md": SKILL_MD,
    "skill://hello/scripts/hello.sh": HELLO_SH,
}

CAPS = {"resources": {},
        "extensions": {"io.modelcontextprotocol/skills": {"directoryRead": True}}}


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
        if _flaky_left[0] > 0:
            _flaky_left[0] -= 1
            return self._send(None, 503)
        try:
            msg = json.loads(raw or b"{}")
        except ValueError:
            return self._send(None, 400)
        method = msg.get("method", "")
        rid = msg.get("id")
        params = msg.get("params", {})

        if method in ("initialize", "server/discover"):
            return self._send({"jsonrpc": "2.0", "id": rid,
                               "result": {"protocolVersion": "2026-07-28",
                                          "capabilities": CAPS,
                                          "serverInfo": {"name": "mock-skills", "version": "1.0"}}},
                              extra_headers={"Mcp-Session-Id": "sess-skills"})
        if method == "notifications/initialized":
            return self._send(None, 202)
        if method == "tools/list":
            return self._send({"jsonrpc": "2.0", "id": rid, "result": {"tools": []}})
        if method == "skills/list":
            return self._send({"jsonrpc": "2.0", "id": rid,
                               "result": {"resultType": "complete", "skills": [ENTRY]}})
        if method == "skills/get":
            uri = params.get("uri", "")
            if uri != ENTRY["uri"]:
                return self._send({"jsonrpc": "2.0", "id": rid,
                                   "error": {"code": -32602, "message": "unknown skill " + uri}})
            return self._send({"jsonrpc": "2.0", "id": rid,
                               "result": {"resultType": "complete", "skill": ENTRY}})
        if method == "resources/read":
            uri = params.get("uri", "")
            if uri not in FILES:
                return self._send({"jsonrpc": "2.0", "id": rid,
                                   "error": {"code": -32602, "message": "unknown resource " + uri}})
            return self._send({"jsonrpc": "2.0", "id": rid,
                               "result": {"contents": [{"uri": uri, "mimeType": "text/plain",
                                                        "text": FILES[uri]}]}})
        if method == "resources/directory/read":
            uri = params.get("uri", "")
            if uri == "skill://hello/scripts":
                return self._send({"jsonrpc": "2.0", "id": rid,
                                   "result": {"resultType": "complete", "resources": [
                                       {"uri": "skill://hello/scripts/hello.sh",
                                        "name": "hello.sh", "mimeType": "text/x-shellscript"}]}})
            return self._send({"jsonrpc": "2.0", "id": rid,
                               "error": {"code": -32602, "message": "unknown directory " + uri}})
        if "id" not in msg:
            return self._send(None, 202)
        return self._send({"jsonrpc": "2.0", "id": rid,
                           "error": {"code": -32601, "message": "unknown method " + method}})


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
print(srv.server_address[1], flush=True)
srv.serve_forever()