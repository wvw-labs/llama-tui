#!/usr/bin/env python3
"""Mock eines MCP-Servers ueber stdio (newline-delimited JSON-RPC).

Gleiche Tools wie mcp_http_server.py (add/greet) plus echo. Laeuft als
Kindprozess - in llama-tui pro Call in einem frischen Prozess im
LLAMA_TUI_MCP_DOCKER-Container (docker exec -i).
"""
import json
import sys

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
        "name": "echo",
        "description": "Echo the text back.",
        "inputSchema": {
            "type": "object",
            "properties": {"text": {"type": "string", "description": "Text to echo"}},
            "required": ["text"],
        },
    },
]


def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except ValueError:
            continue  # not JSON-RPC: log line, ignore
        method = msg.get("method", "")
        mid = msg.get("id")
        if method == "initialize":
            send({"jsonrpc": "2.0", "id": mid,
                  "result": {"protocolVersion": "2024-11-05",
                             "capabilities": {"tools": {}},
                             "serverInfo": {"name": "mock-mcp-stdio", "version": "1.0"}}})
        elif method == "notifications/initialized":
            pass  # notification, no answer
        elif method == "tools/list":
            send({"jsonrpc": "2.0", "id": mid, "result": {"tools": TOOLS}})
        elif method == "tools/call":
            params = msg.get("params", {})
            name = params.get("name")
            args = params.get("arguments", {})
            if name == "add":
                text = str(int(args.get("a", 0)) + int(args.get("b", 0)))
            elif name == "echo":
                text = "echo: %s" % args.get("text", "")
            else:
                send({"jsonrpc": "2.0", "id": mid,
                      "error": {"code": -32601, "message": "unknown tool " + str(name)}})
                continue
            send({"jsonrpc": "2.0", "id": mid,
                  "result": {"content": [{"type": "text", "text": text}],
                             "isError": False}})
        elif mid is not None:
            send({"jsonrpc": "2.0", "id": mid,
                  "error": {"code": -32601, "message": "unknown method"}})


if __name__ == "__main__":
    main()