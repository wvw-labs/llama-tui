// MCP (Model Context Protocol) client for llama-tui.
//
// Servers are configured in an mcp.json (Claude-Desktop style):
//
//   {
//     "mcpServers": {
//       "fetch": {
//         "command": "python",
//         "args": ["-m", "mcp_server_fetch"],
//         "env": {"HTTP_PROXY": "..."}
//       },
//       "lightpanda": {
//         "type": "http",                         // streamable HTTP
//         "url": "http://127.0.0.1:9222/mcp",
//         "headers": {"Authorization": "Bearer x"}
//       }
//     }
//   }
//
// "type" may be omitted: an entry with "url" is a remote server (http, or
// sse when the type says "sse" or the URL ends in "/sse" - the emergent
// standard), one with "command" is stdio.
//
// Stdio servers run per call in a fresh process inside an already-running
// docker container: `docker exec -i <container> command args...` (the env
// pairs go along as `docker exec -e`). The container is the one global
// docker setting (LLAMA_TUI_MCP_DOCKER / mcp::set_docker_container) and is
// required for every stdio server - llama-tui never runs stdio server
// commands directly on the host.
//
// Every call (tools/list, tools/call) is a fresh session: initialize ->
// notifications/initialized -> request.
//
// Header-only would bloat main.cpp; this is one .cpp, POSIX only.
#pragma once

#include "json.hpp"

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace mcp {

// T23: abort hook - main.cpp registers is_aborted() here; the stdio
// response loop and the http transport check it so CTRL+C ends MCP calls
// instead of letting them run to the tool timeout.
void set_abort_hook(std::function<bool()> fn);

struct Server {
    std::string name;
    std::string type;   // "stdio" or "http"
    // stdio:
    std::string command;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
    // http/sse (remote):
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    // type: "http" = streamable HTTP, "sse" = HTTP+SSE transport (GET the
    // stream, POST the messages), "stdio" = local process.
};

// The one global docker setting: stdio servers run per call via
// `docker exec -i <container> ...` inside this (already running) container.
// Empty: the command runs directly on the host.
void set_docker_container(const std::string& container);
std::string docker_container();

struct Config {
    std::vector<Server> servers;
    std::string path;   // the files loaded, joined with " + " ("" = none found)
    std::string error;  // load/parse error ("" = ok)
    // One entry per server name that several config files define: the later
    // file's definition wins.
    std::vector<std::string> warnings;
};

// Load the config from all sources, in this order (later ones complement
// the earlier ones; a server defined in several files is taken from the
// latest, with a warning):
//   1. ~/.config/llama-tui/mcp.json   (user home)
//   2. ./mcp.json or ./.mcp.json      (project directory)
//   3. explicit_path                  (LLAMA_TUI_MCP_CONFIG)
Config load_config(const std::string& explicit_path);

const Server* find_server(const Config& cfg, const std::string& name);

// tools/list -> the server's tools, each an object with "name",
// "description" and "inputSchema" (the raw JSON schema). err set on failure.
std::vector<mj::Value> list_tools(const Server& s, long timeout_sec,
                                  std::string& err);

// skills/list (the skills extension) -> result.skills as a value array:
// each entry an object with "uri", "frontmatter" {name, description} and
// "resources" [{uri, digest, size}]. Empty array on failure (err set).
mj::Value list_skills(const Server& s, long timeout_sec, std::string& err);

// SEP-2640 capability observation: true when the server declares the
// io.modelcontextprotocol/skills extension (in the capabilities of
// server/discover or initialize; servers without either surface are probed
// with skills/list, -32601 = not declared). dir_read receives the extension's
// directoryRead setting (default false). Result is cached per server; call
// clear_skills_cache() when the config is reloaded.
bool skills_extension(const Server& s, long timeout_sec, bool& dir_read,
                      std::string& err);
void clear_skills_cache();

// Any JSON-RPC request (skills/get, resources/read, ...): the response's
// "result" value; empty object on transport/protocol failure (err set).
mj::Value rpc_method(const Server& s, const std::string& method,
                     const mj::Value& params, long timeout_sec,
                     std::string& err);

// tools/call -> the concatenated text content of the result. err set on
// transport/protocol failure; an isError result is returned as plain text
// (no err) so the model can see and react to it.
std::string call_tool(const Server& s, const std::string& tool,
                      const mj::Value& params, long timeout_sec,
                      std::string& err);

// OpenAI tool definitions for every tool of every server, named
// "<server>_<tool>" (the llama.cpp MCP naming). Per-server failures are
// appended to errors as "<server>: <reason>".
// route (optional) receives the exact "<server>_<tool>" -> server-name map,
// so dispatch does not have to guess the server from the name prefix (T15:
// servers "a" and "a_b" would otherwise collide).
std::vector<mj::Value> all_tool_definitions(const Config& cfg, long timeout_sec,
                                            std::vector<std::string>& errors,
                                            std::map<std::string, std::string>* route = nullptr);

} // namespace mcp