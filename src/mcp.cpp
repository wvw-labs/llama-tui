// MCP client implementation - see mcp.hpp for the config format.
#include "mcp.hpp"
#include "http.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace mcp {

namespace {

using mj::Value;

const char* kProtocolVersion = "2026-07-28";

// The one global docker setting (LLAMA_TUI_MCP_DOCKER): stdio servers run
// per call via `docker exec -i <container> ...` inside this container.
std::string g_docker_container;

// T23: CTRL+C abort hook (registered by main via set_abort_hook).
static std::function<bool()> g_abort_hook;
static bool mcp_aborted() { return g_abort_hook && g_abort_hook(); }
// Tool results (file dumps, command output) can be large; the caller
// truncates for display, so a generous transport cap is fine.
const size_t kRpcBodyCap = 32u * 1024 * 1024;
// Cap for the line buffer of a stdio server: a server that never answers
// with a complete line must not be able to grow memory without bound.
const size_t kStdioLineCap = 32u * 1024 * 1024;

long long now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// ---------------------------------------------------------------- config

std::string read_whole_file(const std::string& path, size_t max_bytes) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return {};
    std::string out;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0 && out.size() < max_bytes) {
        out.append(buf, n);
    }
    bool too_big = out.size() >= max_bytes;
    fclose(f);
    if (too_big) return {};
    return out;
}

std::vector<std::pair<std::string, std::string>> get_pairs(const Value* o) {
    std::vector<std::pair<std::string, std::string>> out;
    if (!o || !o->is_object()) return out;
    for (const auto& kv : o->obj) {
        if (kv.second.is_string()) out.push_back({kv.first, kv.second.str});
    }
    return out;
}

std::vector<std::string> get_str_array(const Value* o) {
    std::vector<std::string> out;
    if (!o || !o->is_array()) return out;
    for (const auto& v : o->arr) {
        if (v.is_string()) out.push_back(v.str);
    }
    return out;
}

} // namespace

void set_abort_hook(std::function<bool()> fn) { g_abort_hook = std::move(fn); }

Config load_config(const std::string& explicit_path) {
    Config cfg;
    // First hit wins (no merging): explicit path, then the project file
    // (mcp.json or .mcp.json in the CWD), then the user-home config.
    // Candidate files in precedence order - later ones complement the
    // earlier ones, a server defined in several files is taken from the
    // latest (with a warning):
    //   1. ~/.config/llama-tui/mcp.json  (user home)
    //   2. ./mcp.json or ./.mcp.json     (project directory)
    //   3. explicit_path                 (LLAMA_TUI_MCP_CONFIG)
    std::vector<std::string> paths;
    const char* home = std::getenv("HOME");
    if (home && *home) {
        std::string p = std::string(home) + "/.config/llama-tui/mcp.json";
        if (::access(p.c_str(), R_OK) == 0) paths.push_back(p);
    }
    if (::access("mcp.json", R_OK) == 0) {
        paths.push_back("mcp.json");
    } else if (::access(".mcp.json", R_OK) == 0) {
        paths.push_back(".mcp.json");
    }
    if (!explicit_path.empty()) paths.push_back(explicit_path);
    if (paths.empty()) return cfg; // no config file: not an error
    for (size_t i = 0; i < paths.size(); i++) {
        if (i) cfg.path += " + ";
        cfg.path += paths[i];
    }

    // name -> (server, file it came from), in first-seen order
    std::vector<std::pair<std::string, std::pair<Server, std::string>>> merged;
    auto find_name = [&](const std::string& n) -> size_t {
        for (size_t i = 0; i < merged.size(); i++) {
            if (merged[i].first == n) return i;
        }
        return merged.size();
    };

    for (const auto& path : paths) {
        std::string text = read_whole_file(path, 4u * 1024 * 1024);
        if (text.empty()) {
            cfg.error += (cfg.error.empty() ? std::string() : std::string("; ")) + "cannot read " + path;
            continue;
        }
        Value root;
        try {
            root = mj::parse(text);
        } catch (const std::exception& ex) {
            cfg.error += (cfg.error.empty() ? std::string() : std::string("; ")) + path + ": " + ex.what();
            continue;
        }
        const Value* servers = root.find("mcpServers");
        if (!servers || !servers->is_object()) {
            cfg.error += (cfg.error.empty() ? std::string() : std::string("; ")) + path + ": no \"mcpServers\" object";
            continue;
        }
        for (const auto& kv : servers->obj) {
            const Value& e = kv.second;
            if (!e.is_object()) continue;
            Server s;
            s.name = kv.first;
            const Value* t = e.find("type");
            const Value* url = e.find("url");
            const Value* cmd = e.find("command");
            if (t && t->is_string() && !t->str.empty()) {
                s.type = t->str;
            } else if (url && url->is_string() && !url->str.empty()) {
                // No type: a URL ending in /sse is the SSE transport, anything
                // else streamable HTTP (the emergent standard, e.g. FastMCP).
                s.type = (url->str.size() >= 4 &&
                          url->str.compare(url->str.size() - 4, 4, "/sse") == 0)
                             ? "sse" : "http";
            } else {
                s.type = "stdio";
            }
            std::string verr;
            if (s.type == "http" || s.type == "sse") {
                if (!url || !url->is_string() || url->str.empty()) {
                    verr = "server \"" + s.name + "\": http/sse server needs \"url\"";
                } else {
                    s.url = url->str;
                    s.headers = get_pairs(e.find("headers"));
                }
            } else if (s.type == "stdio") {
                if (!cmd || !cmd->is_string() || cmd->str.empty()) {
                    verr = "server \"" + s.name + "\": stdio server needs \"command\"";
                } else {
                    s.command = cmd->str;
                    s.args = get_str_array(e.find("args"));
                    s.env = get_pairs(e.find("env"));
                }
            } else {
                verr = "server \"" + s.name + "\": unknown type \"" + s.type + "\"";
            }
            if (!verr.empty()) {
                cfg.error += (cfg.error.empty() ? std::string() : std::string("; ")) + path + ": " + verr;
                continue;
            }
            // The name is copied into a local first: the evaluation order of
            // the pair's arguments is unspecified, so std::move(s) could run
            // before s.name is read (leaving the key empty).
            std::string name = s.name;
            size_t at = find_name(name);
            if (at < merged.size()) {
                cfg.warnings.push_back("server \"" + name + "\" from " + path +
                                       " overrides " + merged[at].second.second);
                merged[at].second = {std::move(s), path};
            } else {
                merged.push_back({name, {std::move(s), path}});
            }
        }
    }
    for (auto& m : merged) cfg.servers.push_back(std::move(m.second.first));
    return cfg;
}

const Server* find_server(const Config& cfg, const std::string& name) {
    for (const auto& s : cfg.servers) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

void set_docker_container(const std::string& container) {
    g_docker_container = container;
}

std::string docker_container() {
    return g_docker_container;
}

// ---------------------------------------------------------------- JSON-RPC helpers

Value rpc_request(long id, const std::string& method, const Value& params) {
    Value v = Value::mkObj();
    v["jsonrpc"] = Value::mkStr("2.0");
    v["id"] = Value::mkNum((double)id);
    v["method"] = Value::mkStr(method);
    v["params"] = params;
    return v;
}

Value rpc_notify(const std::string& method) {
    Value v = Value::mkObj();
    v["jsonrpc"] = Value::mkStr("2.0");
    v["method"] = Value::mkStr(method);
    return v;
}

Value init_params() {
    Value p = Value::mkObj();
    p["protocolVersion"] = Value::mkStr(kProtocolVersion);
    p["capabilities"] = Value::mkObj();
    Value ci = Value::mkObj();
    ci["name"] = Value::mkStr("llama-tui");
    ci["version"] = Value::mkStr("1.0");
    p["clientInfo"] = ci;
    return p;
}

// The params._meta envelope of the modern (rev 2026-07-28) connection: a
// server that understands it treats the first request as opening the
// session - no initialize handshake needed. Added to every request's params.
mj::Value meta_envelope() {
    Value ci = Value::mkObj();
    ci["name"] = Value::mkStr("llama-tui");
    ci["version"] = Value::mkStr("1.0");
    Value m = Value::mkObj();
    m["io.modelcontextprotocol/protocolVersion"] = Value::mkStr(kProtocolVersion);
    m["io.modelcontextprotocol/clientInfo"] = ci;
    m["io.modelcontextprotocol/clientCapabilities"] = Value::mkObj();
    return m;
}

// params with the _meta envelope attached (the first request of a session).
Value with_meta(Value params) {
    if (!params.is_object()) params = Value::mkObj();
    params["_meta"] = meta_envelope();
    return params;
}

// True when an error from the modern first request hints that the server is
// legacy (wants the initialize handshake): invalid request (-32600), auth
// required (-32002), unknown method (-32601), unsupported protocol version
// (-32022), a transport-level rejection of the _meta envelope (HTTP 400/404/
// 405/406 - e.g. go-sdk's streamable HTTP handler rejects the modern first
// request when it does not understand the envelope), or a message mentioning
// "initialize".
bool looks_like_initialize_error(const std::string& err) {
    if (err.find("MCP error -32600") == 0 ||
        err.find("MCP error -32002") == 0 ||
        err.find("MCP error -32601") == 0 ||
        err.find("MCP error -32022") == 0)
        return true;
    if (err == "HTTP 400" || err == "HTTP 404" ||
        err == "HTTP 405" || err == "HTTP 406")
        return true;
    size_t p = err.find(": ");
    std::string msg = (p == std::string::npos) ? err : err.substr(p + 2);
    for (auto& c : msg) if (c >= 'A' && c <= 'Z') c += 32;
    return msg.find("initialize") != std::string::npos;
}



// Pull the JSON-RPC response with id == want_id out of one JSON document
// (a plain JSON-RPC response, or an SSE body holding several messages).
// want_id == 0 accepts the first message carrying any numeric id (the http
// transport uses it when the response id cannot be probed from an SSE body).
// Returns true when found; err is set for a JSON-RPC error object.
bool extract_response(const std::string& body, long want_id, Value& out,
                      std::string& err) {
    // SSE body? Then every "data:" line carries one JSON-RPC message.
    auto from_sse = [&]() -> bool {
        size_t pos = 0;
        while (pos < body.size()) {
            size_t e = body.find('\n', pos);
            std::string line = body.substr(pos, e == std::string::npos
                                                       ? std::string::npos : e - pos);
            pos = (e == std::string::npos) ? body.size() : e + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.compare(0, 5, "data:") != 0) continue;
            std::string payload = line.substr(5);
            if (!payload.empty() && payload[0] == ' ') payload.erase(0, 1);
            Value v;
            try { v = mj::parse(payload); } catch (...) { continue; }
            const Value* id = v.find("id");
            if (id && id->is_number() &&
                (want_id == 0 || (long)id->as_number() == want_id)) {
                out = std::move(v);
                return true;
            }
        }
        return false;
    };

    std::string trimmed = body;
    while (!trimmed.empty() && (trimmed[0] == ' ' || trimmed[0] == '\n' ||
                                trimmed[0] == '\r' || trimmed[0] == '\t')) {
        trimmed.erase(0, 1);
    }
    bool sse = trimmed.compare(0, 5, "event") == 0 ||
               trimmed.compare(0, 5, "data:") == 0;
    Value v;
    if (sse) {
        if (!from_sse()) {
            err = "no JSON-RPC response in the SSE stream";
            return false;
        }
    } else {
        try {
            v = mj::parse(body);
        } catch (const std::exception& ex) {
            err = std::string("invalid JSON-RPC response: ") + ex.what();
            return false;
        }
        const Value* id = v.find("id");
        if (!id || !id->is_number() ||
            (want_id != 0 && (long)id->as_number() != want_id)) {
            err = "unexpected JSON-RPC message (no matching id)";
            return false;
        }
        out = v;
    }
    if (const Value* e = out.find("error")) {
        long code = 0;
        std::string msg = "unknown error";
        if (e->is_object()) {
            if (const Value* c = e->find("code")) code = (long)c->as_number();
            if (const Value* m = e->find("message")) msg = m->as_string();
        }
        err = "MCP error " + std::to_string(code) + ": " + msg;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- stdio transport
//
// One fresh process per call: spawn (docker exec -i <container> ... or the
// command directly), JSON-RPC over its stdin/stdout (newline-delimited),
// then tear it down. The MCP stdio transport is newline-delimited JSON; server logs
// on stdout are skipped (lines that are not JSON-RPC with our id).

struct StdioProc {
    pid_t pid = -1;
    int in_fd = -1;  // parent -> child
    int out_fd = -1; // child -> parent
    std::string cmd_line; // for error messages

    void close_all() {
        if (in_fd >= 0) { ::close(in_fd); in_fd = -1; }
        if (out_fd >= 0) { ::close(out_fd); out_fd = -1; }
    }
    // Close stdin and reap. A server that ignores EOF gets SIGTERM, then
    // SIGKILL; docker cleans the container up (--rm) either way.
    void reap() {
        if (in_fd >= 0) { ::close(in_fd); in_fd = -1; }
        if (pid <= 0) return;
        int status = 0;
        for (int i = 0; i < 50 && waitpid(pid, &status, WNOHANG) == 0; i++) {
            usleep(10000);
        }
        if (kill(pid, 0) == 0) {
            kill(pid, SIGTERM);
            usleep(100000);
            if (kill(pid, 0) == 0) kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
        }
        pid = -1;
    }
};

// Spawn the server process: stdio servers always run per call in a fresh
// process inside the LLAMA_TUI_MCP_DOCKER container:
// `docker exec -i <container> [-e K=V ...] command args...`.
bool spawn_stdio(const Server& s, StdioProc& p, std::string& err) {
    if (g_docker_container.empty()) {
        err = "stdio server needs LLAMA_TUI_MCP_DOCKER (runs per call via docker exec)";
        return false;
    }
    std::vector<std::string> argv = {"docker", "exec", "-i", g_docker_container};
    for (const auto& e : s.env) argv.push_back("-e" + e.first + "=" + e.second);
    argv.push_back(s.command);
    for (const auto& a : s.args) argv.push_back(a);

    for (auto& a : argv) p.cmd_line += (p.cmd_line.empty() ? "" : " ") + a;

    int in_pipe[2], out_pipe[2];
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
        err = "pipe: " + std::string(std::strerror(errno));
        return false;
    }
    pid_t pid = fork();
    if (pid < 0) {
        err = std::string("fork: ") + std::strerror(errno);
        ::close(in_pipe[0]); ::close(in_pipe[1]);
        ::close(out_pipe[0]); ::close(out_pipe[1]);
        return false;
    }
    if (pid == 0) {
        // child
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::close(in_pipe[0]);
        ::close(out_pipe[1]);
        signal(SIGPIPE, SIG_DFL); // the child gets the default action back
        std::vector<char*> cargv;
        cargv.reserve(argv.size() + 1);
        for (auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    p.pid = pid;
    p.in_fd = in_pipe[1];
    p.out_fd = out_pipe[0];
    int fl = fcntl(p.out_fd, F_GETFL, 0);
    if (fl >= 0) fcntl(p.out_fd, F_SETFL, fl | O_NONBLOCK);
    return true;
}

bool write_line(StdioProc& p, const std::string& line, std::string& err) {
    std::string data = line;
    data += '\n';
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::write(p.in_fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            err = "write to MCP server failed: " + std::string(std::strerror(errno));
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

// Read complete lines until the JSON-RPC response with id == want_id shows
// up (or the deadline passes / the process dies).
bool read_response(StdioProc& p, long want_id, long timeout_sec,
                   Value& out, std::string& err) {
    long long deadline = now_ms() + timeout_sec * 1000;
    std::string buf;
    size_t scanned = 0;
    for (;;) {
        // Complete lines?
        while (true) {
            size_t e = buf.find('\n', scanned);
            if (e == std::string::npos) break;
            std::string line = buf.substr(scanned, e - scanned);
            scanned = e + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            Value v;
            try { v = mj::parse(line); } catch (...) { continue; } // log line
            const Value* id = v.find("id");
            if (!id || !id->is_number() || (long)id->as_number() != want_id) continue;
            if (extract_response(line, want_id, out, err)) return true;
            return false; // JSON-RPC error object
        }
        buf.erase(0, scanned);
        scanned = 0;

        long long left = deadline - now_ms();
        if (left <= 0) {
            err = "MCP server timed out after " + std::to_string(timeout_sec) + "s";
            return false;
        }
        // T23: CTRL+C ends the call; stdio_session's reap() kills the child.
        if (mcp_aborted()) {
            err = "aborted";
            return false;
        }
        struct pollfd pf;
        pf.fd = p.out_fd;
        pf.events = POLLIN;
        pf.revents = 0;
        int pr = poll(&pf, 1, (int)std::min<long>(left, 200));
        if (pr < 0 && errno != EINTR) {
            err = "poll: " + std::string(std::strerror(errno));
            return false;
        }
        // POLLHUP/POLLERR included: after the server exited and the buffer
        // is drained, poll reports the hangup without POLLIN - the read then
        // returns 0 (EOF) and ends the wait.
        if (pr > 0 && (pf.revents & (POLLIN | POLLHUP | POLLERR))) {
            char tmp[8192];
            ssize_t n = ::read(p.out_fd, tmp, sizeof tmp);
            if (n > 0) {
                if (buf.size() + (size_t)n > kStdioLineCap) {
                    err = "MCP server sent too much data";
                    return false;
                }
                buf.append(tmp, (size_t)n);
            } else if (n == 0) {
                err = "MCP server exited without answering (" + p.cmd_line + ")";
                return false;
            } else if (errno != EAGAIN && errno != EINTR) {
                err = "read: " + std::string(std::strerror(errno));
                return false;
            }
        }
        // No data and the process is gone: done.
        if (p.pid > 0 && kill(p.pid, 0) != 0 && errno == ESRCH) {
            // drain whatever is left, then report
            char tmp[8192];
            ssize_t n;
            while ((n = ::read(p.out_fd, tmp, sizeof tmp)) > 0) buf.append(tmp, (size_t)n);
            err = "MCP server exited without answering (" + p.cmd_line + ")";
            return false;
        }
    }
}

// Full stdio session: spawn, initialize, initialized, then the request.
bool stdio_session(const Server& s, long timeout_sec,
                   const std::string& method, const Value& params,
                   Value& result, std::string& err) {
    StdioProc p;
    if (!spawn_stdio(s, p, err)) return false;
    bool ok = false;
    Value v;
    std::string ferr;
    // Modern first request: no initialize handshake, params carry _meta.
    if (write_line(p, mj::dump(rpc_request(1, method, with_meta(params))), err) &&
        read_response(p, 1, timeout_sec, v, ferr)) {
        result = v;
        ok = true;
    } else if (!looks_like_initialize_error(ferr)) {
        err = ferr; // a real failure - no fallback
    } else if (write_line(p, mj::dump(rpc_request(1, "initialize", init_params())), err) &&
               read_response(p, 1, timeout_sec, v, err)) {
        // Legacy server: initialize -> initialized -> request (no _meta).
        if (write_line(p, mj::dump(rpc_notify("notifications/initialized")), err) &&
            write_line(p, mj::dump(rpc_request(2, method, params)), err) &&
            read_response(p, 2, timeout_sec, v, err)) {
            result = v;
            ok = true;
        }
    }
    p.reap();
    return ok;
}

// ---------------------------------------------------------------- http transport
//
// Streamable HTTP: every message is a POST of one JSON-RPC document; the
// answer is either application/json or an SSE stream. Session ids (the
// Mcp-Session-Id response header) are picked up after initialize and sent
// along with the following messages of the same call.

struct HttpCall {
    std::string url;
    HttpHeaderList headers;
    std::string session_id;

    bool post(const std::string& body, Value& out, std::string& err,
              long timeout_sec, bool want_response) {
        HttpHeaderList h = headers;
        h.push_back({"Accept", "application/json, text/event-stream"});
        if (!session_id.empty()) h.push_back({"Mcp-Session-Id", session_id});
        HttpResult r = http_request(url, "POST", body, h, timeout_sec,
                                    mcp_aborted, kRpcBodyCap);
        if (session_id.empty()) session_id = r.header("Mcp-Session-Id");
        if (!r.ok()) {
            err = r.error.empty() ? ("HTTP " + std::to_string(r.status)) : r.error;
            return false;
        }
        if (!want_response || r.body.empty()) return true;
        long id = 0;
        try {
            Value probe = mj::parse(r.body);
            if (const Value* pid = probe.find("id")) {
                if (pid->is_number()) id = (long)pid->as_number();
            }
        } catch (...) {}
        return extract_response(r.body, id, out, err);
    }
};

bool http_session(const Server& s, long timeout_sec,
                  const std::string& method, const Value& params,
                  Value& result, std::string& err) {
    HttpCall c;
    c.url = s.url;
    for (const auto& h : s.headers) c.headers.push_back({h.first, h.second});

    Value v;
    std::string ferr;
    // Modern first request (params._meta opens the session). A JSON-RPC
    // error on it only triggers the legacy fallback when it hints at the
    // initialize handshake; transport errors are reported as-is.
    if (c.post(mj::dump(rpc_request(1, method, with_meta(params))), v, ferr,
               timeout_sec, true)) {
        result = v;
        return true;
    }
    if (!looks_like_initialize_error(ferr)) {
        err = ferr;
        return false;
    }
    // Legacy server: initialize -> initialized -> request (no _meta).
    if (!c.post(mj::dump(rpc_request(1, "initialize", init_params())), v, err,
                timeout_sec, true)) {
        return false;
    }
    if (!c.post(mj::dump(rpc_notify("notifications/initialized")), v, err,
                timeout_sec, false)) {
        return false;
    }
    if (!c.post(mj::dump(rpc_request(2, method, params)), v, err,
                timeout_sec, true)) {
        return false;
    }
    result = v;
    return true;
}

// ---------------------------------------------------------------- sse transport
//
// The HTTP+SSE transport (the classic remote MCP transport, and what the
// standard calls "sse"): the client GETs the URL as an SSE stream; the
// server's first event names the message endpoint ("event: endpoint"), all
// JSON-RPC responses arrive on the stream, requests are POSTed to the
// endpoint. One stream per call, torn down after the answer.

struct SseStream {
    std::mutex mtx;
    std::deque<Value> msgs;      // JSON-RPC messages from the stream
    std::string endpoint;        // absolute POST url (from the endpoint event)
    std::atomic<bool> stop{false};
    bool thread_done = false;
    std::string err;
    long status = 0;
};

// scheme://authority (up to the first path slash)
static std::string url_origin(const std::string& u) {
    size_t sep = u.find("://");
    if (sep == std::string::npos) return "";
    size_t p = u.find('/', sep + 3);
    return u.substr(0, p == std::string::npos ? u.size() : p);
}

// Resolve the endpoint event's data (usually a path like
// "/messages/?session_id=x") against the stream URL.
// T16: an absolute URL is only accepted when it has the same origin as the
// stream URL - the configured headers (Authorization!) must not travel to a
// foreign host the endpoint event names. "" = refuse.
std::string resolve_endpoint(const std::string& base, const std::string& data) {
    if (data.compare(0, 7, "http://") == 0 || data.compare(0, 8, "https://") == 0) {
        std::string bo = url_origin(base);
        std::string do_ = url_origin(data);
        if (!bo.empty() && do_ != bo) return "";
        return data;
    }
    size_t scheme_end = base.find("://");
    if (scheme_end == std::string::npos) return data;
    size_t path_start = base.find('/', scheme_end + 3);
    std::string origin = (path_start == std::string::npos)
                             ? base
                             : base.substr(0, path_start);
    std::string path = (data.empty() || data[0] == '/') ? data : "/" + data;
    return origin + path;
}

// Wait for the JSON-RPC message with id == want_id on the stream.
bool wait_msg(SseStream& st, long want_id, Value& out, std::string& err,
              long timeout_sec) {
    long long deadline = now_ms() + timeout_sec * 1000;
    for (;;) {
        {
            std::lock_guard<std::mutex> l(st.mtx);
            for (auto it = st.msgs.begin(); it != st.msgs.end(); ++it) {
                const Value* id = it->find("id");
                if (!id || !id->is_number() || (long)id->as_number() != want_id)
                    continue;
                Value v = *it;
                st.msgs.erase(it);
                if (const Value* e = v.find("error")) {
                    long code = 0;
                    std::string msg = "unknown error";
                    if (e->is_object()) {
                        if (const Value* c = e->find("code")) code = (long)c->as_number();
                        if (const Value* m = e->find("message")) msg = m->as_string();
                    }
                    err = "MCP error " + std::to_string(code) + ": " + msg;
                    return false;
                }
                out = v;
                return true;
            }
        }
        // T17: thread_done/err/status are published under st.mtx (the stream
        // thread sets thread_done after http_sse wrote err/status); read them
        // under the same mutex.
        {
            std::lock_guard<std::mutex> l(st.mtx);
            if (st.thread_done && st.endpoint.empty() && st.msgs.empty()) {
                err = st.err.empty() ? ("SSE stream ended (HTTP " +
                                        std::to_string(st.status) + ")")
                                     : st.err;
                return false;
            }
        }
        if (now_ms() > deadline) {
            err = "MCP server timed out after " + std::to_string(timeout_sec) + "s";
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

bool sse_session(const Server& s, long timeout_sec,
                 const std::string& method, const Value& params,
                 Value& result, std::string& err) {
    // Heap state: the stream thread may outlive this function (a server that
    // never ends the stream is detached after a short grace period instead
    // of blocking the call forever).
    auto st = std::make_shared<SseStream>();
    auto done = std::make_shared<std::promise<void>>();
    std::future<void> fut = done->get_future();
    HttpHeaderList hdrs;
    for (const auto& h : s.headers) hdrs.push_back({h.first, h.second});

    // The stream runs in its own thread; JSON payloads become messages, a
    // non-JSON payload is the endpoint URL.
    std::thread th([st, done, s, hdrs]() {
        http_sse(s.url, "", hdrs,
                 [&]() { return st->stop.load(); },
                 [&](const std::string& payload) {
                     Value v;
                     try {
                         v = mj::parse(payload);
                     } catch (...) {
                         std::lock_guard<std::mutex> l(st->mtx);
                         if (st->endpoint.empty()) {
                             st->endpoint = resolve_endpoint(s.url, payload);
                             if (st->endpoint.empty()) {
                                 st->err = "endpoint event points to a "
                                           "foreign origin";
                             }
                         }
                         return;
                     }
                     std::lock_guard<std::mutex> l(st->mtx);
                     st->msgs.push_back(v);
                 },
                 st->err, st->status, "GET");
        {
            std::lock_guard<std::mutex> l(st->mtx);
            st->thread_done = true;
        }
        done->set_value();
    });

    // Wait for the endpoint event.
    {
        long long deadline = now_ms() + timeout_sec * 1000;
        bool got = false;
        while (now_ms() < deadline && !got) {
            {
                std::lock_guard<std::mutex> l(st->mtx);
                // T16: a refused endpoint (foreign origin) ends the wait too
                if (!st->endpoint.empty() || st->thread_done ||
                    !st->err.empty()) got = true;
            }
            if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    bool ok = false;
    Value v;
    std::string endpoint;
    {
        std::lock_guard<std::mutex> l(st->mtx);
        endpoint = st->endpoint;
    }
    if (endpoint.empty()) {
        err = st->err.empty() ? "no endpoint event on the SSE stream"
                              : st->err;
    } else {
        HttpHeaderList phdrs = hdrs;
        phdrs.push_back({"Accept", "application/json, text/event-stream"});
        auto post = [&](const std::string& body, bool want_response) -> bool {
            HttpResult r = http_request(endpoint, "POST", body, phdrs,
                                        timeout_sec, mcp_aborted, kRpcBodyCap);
            if (!r.ok()) {
                err = r.error.empty() ? ("HTTP " + std::to_string(r.status))
                                      : r.error;
                return false;
            }
            // Most servers answer 202 + the response on the stream; some put
            // a JSON body on the POST itself - handle both.
            if (want_response && !r.body.empty()) {
                Value probe;
                bool parsed = false;
                try { probe = mj::parse(r.body); parsed = true; } catch (...) {}
                if (parsed && probe.is_object() && probe.find("id")) {
                    long id = (long)probe.find("id")->as_number();
                    return extract_response(r.body, id, v, err);
                }
            }
            return true;
        };
        // Modern first request (params._meta opens the session); a JSON-RPC
        // error hinting at the handshake falls back to the legacy sequence.
        std::string ferr;
        if (post(mj::dump(rpc_request(1, method, with_meta(params))), true) &&
            wait_msg(*st, 1, v, ferr, timeout_sec)) {
            result = v;
            ok = true;
        } else if (!looks_like_initialize_error(ferr)) {
            err = ferr;
        } else if (post(mj::dump(rpc_request(1, "initialize", init_params())), true) &&
                   wait_msg(*st, 1, v, err, timeout_sec) &&
                   post(mj::dump(rpc_notify("notifications/initialized")), false) &&
                   post(mj::dump(rpc_request(2, method, params)), true) &&
                   wait_msg(*st, 2, v, err, timeout_sec)) {
            result = v;
            ok = true;
        }
    }
    st->stop = true;
    // The stream thread ends when the abort closes the connection - most
    // servers notice, but a server blocked on its own queue may not. Give it
    // a moment, then detach (the shared state keeps it safe).
    if (fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready) {
        th.join();
    } else {
        th.detach();
    }
    return ok;
}

// ---------------------------------------------------------------- public API

// One request over the server's transport (the session helpers attach the
// _meta envelope to the first request themselves).
bool rpc_call(const Server& s, long timeout_sec, const std::string& method,
              const Value& params, Value& result, std::string& err) {
    if (s.type == "stdio") {
        return stdio_session(s, timeout_sec, method, params, result, err);
    } else if (s.type == "sse") {
        return sse_session(s, timeout_sec, method, params, result, err);
    }
    return http_session(s, timeout_sec, method, params, result, err);
}

std::vector<mj::Value> list_tools(const Server& s, long timeout_sec,
                                  std::string& err) {
    Value result;
    bool ok = rpc_call(s, timeout_sec, "tools/list", Value::mkObj(), result, err);
    std::vector<mj::Value> tools;
    if (!ok) return tools;
    const Value* arr = result.find("result");
    if (arr) arr = arr->find("tools");
    if (!arr || !arr->is_array()) {
        err = "tools/list returned no tools array";
        return tools;
    }
    for (const auto& t : arr->arr) {
        if (!t.is_object()) continue;
        Value out = Value::mkObj();
        out["name"] = t.find("name") ? *t.find("name") : Value::mkStr("");
        out["description"] = t.find("description") ? *t.find("description") : Value::mkStr("");
        out["inputSchema"] = t.find("inputSchema") ? *t.find("inputSchema") : Value::mkObj();
        tools.push_back(out);
    }
    return tools;
}

// skills/list -> the server's skills (skills extension), each an object
// with "uri", "frontmatter" {name, description} and "resources"
// [{uri, digest, size}]. Empty on failure (err set).
mj::Value list_skills(const Server& s, long timeout_sec, std::string& err) {
    Value result;
    if (!rpc_call(s, timeout_sec, "skills/list", Value::mkObj(), result, err)) {
        return mj::Value::mkArr();
    }
    const Value* r = result.find("result");
    if (r) r = r->find("skills");
    if (!r || !r->is_array()) {
        err = "skills/list returned no skills array";
        return mj::Value::mkArr();
    }
    return *r;
}

std::string call_tool(const Server& s, const std::string& tool,
                      const mj::Value& params, long timeout_sec,
                      std::string& err) {
    Value p = Value::mkObj();
    p["name"] = Value::mkStr(tool);
    p["arguments"] = params.is_object() ? params : Value::mkObj();

    Value result;
    bool ok = rpc_call(s, timeout_sec, "tools/call", p, result, err);
    if (!ok) return {};
    const Value* r = result.find("result");
    if (!r) {
        err = "tools/call returned no result";
        return {};
    }
    std::string text;
    if (const Value* content = r->find("content")) {
        if (content->is_array()) {
            for (const auto& part : content->arr) {
                if (!part.is_object()) continue;
                const Value* ty = part.find("type");
                const Value* tx = part.find("text");
                if (ty && ty->is_string() && ty->str != "text") continue; // images etc.
                if (tx && tx->is_string()) {
                    if (!text.empty()) text += "\n";
                    text += tx->str;
                }
            }
        }
    }
    if (text.empty()) {
        if (const Value* sc = r->find("structuredContent")) text = mj::dump(*sc);
    }
    const Value* is_err = r->find("isError");
    if (is_err && is_err->is_bool() && is_err->b) {
        return "Error: " + (text.empty() ? std::string("tool reported an error") : text);
    }
    return text;
}

// One JSON-RPC call of any method (skills/get, resources/read, ...):
// result -> the response's "result" value. err set on transport/protocol
// failure.
mj::Value rpc_method(const Server& s, const std::string& method,
                     const mj::Value& params, long timeout_sec,
                     std::string& err) {
    Value result;
    if (!rpc_call(s, timeout_sec, method, params, result, err)) {
        return mj::Value::mkObj();
    }
    const Value* r = result.find("result");
    return r ? *r : mj::Value::mkObj();
}

std::vector<mj::Value> all_tool_definitions(const Config& cfg, long timeout_sec,
                                            std::vector<std::string>& errors,
                                            std::map<std::string, std::string>* route) {
    std::vector<mj::Value> defs;
    for (const auto& s : cfg.servers) {
        std::string err;
        auto tools = list_tools(s, timeout_sec, err);
        if (!err.empty()) {
            errors.push_back(s.name + ": " + err);
            continue;
        }
        for (auto& t : tools) {
            std::string name = t.find("name") ? t.find("name")->as_string() : "";
            if (name.empty()) continue;
            Value fn = Value::mkObj();
            fn["name"] = Value::mkStr(s.name + "_" + name);
            fn["description"] = t.find("description") ? *t.find("description") : Value::mkStr("");
            fn["parameters"] = t.find("inputSchema") ? *t.find("inputSchema") : Value::mkObj();
            Value def = Value::mkObj();
            def["type"] = Value::mkStr("function");
            def["function"] = fn;
            if (route) (*route)[s.name + "_" + name] = s.name; // T15: exact routing
            defs.push_back(def);
        }
    }
    return defs;
}

// ---------------------------------------------------------------- SEP-2640
//
// Capability observation for the skills extension. Per the spec the client
// issues skills/list only after observing the server's declaration, so this
// probes server/discover, then initialize, and - for servers without either
// surface - skills/list itself (-32601 = not declared). Cached per server
// identity; /mcp reload clears the cache.
namespace {
    struct SkillsCap {
        bool declared = false;
        bool dir_read = false;
    };
    std::mutex g_skills_mtx;
    std::map<std::string, SkillsCap> g_skills_cache;

    std::string skills_cache_key(const Server& s) {
        return s.name + "|" + s.type + "|" + s.url + "|" + s.command;
    }

    // capabilities.extensions["io.modelcontextprotocol/skills"] present?
    bool caps_declare_skills(const Value& result, bool& dir_read) {
        const Value* caps = result.find("capabilities");
        if (!caps || !caps->is_object()) return false;
        const Value* ex = caps->find("extensions");
        if (!ex || !ex->is_object()) return false;
        const Value* e = ex->find("io.modelcontextprotocol/skills");
        if (!e || !e->is_object()) return false;
        const Value* dr = e->find("directoryRead");
        dir_read = dr && dr->is_bool() && dr->b;
        return true;
    }
} // namespace

bool skills_extension(const Server& s, long timeout_sec, bool& dir_read,
                      std::string& err) {
    dir_read = false;
    err.clear();
    {
        std::lock_guard<std::mutex> l(g_skills_mtx);
        auto it = g_skills_cache.find(skills_cache_key(s));
        if (it != g_skills_cache.end()) {
            dir_read = it->second.dir_read;
            return it->second.declared;
        }
    }
    SkillsCap cap;
    std::string e;
    // T26: only cache unambiguous answers. A transport failure/timeout on
    // all three probes used to be cached as "not declared" for the rest of
    // the session - a server that was briefly down never recovered.
    bool definitive = false;
    Value r = rpc_method(s, "server/discover", Value::mkObj(), timeout_sec, e);
    if (e.empty()) {
        definitive = true; // the server answered: its capabilities are final
        if (caps_declare_skills(r, cap.dir_read)) cap.declared = true;
    }
    if (!cap.declared) {
        r = rpc_method(s, "initialize", Value::mkObj(), timeout_sec, e);
        if (e.empty()) {
            definitive = true;
            if (caps_declare_skills(r, cap.dir_read)) cap.declared = true;
        }
    }
    if (!cap.declared) {
        // No discover/initialize surface: probe skills/list directly.
        Value arr = list_skills(s, timeout_sec, e);
        if (e.empty()) {
            cap.declared = true;
            definitive = true;
        } else if (e.rfind("MCP error -32601", 0) == 0) {
            definitive = true; // method not found: definitively not declared
        } else {
            err = e; // transient failure: report it, do not cache
        }
    }
    if (definitive) {
        std::lock_guard<std::mutex> l(g_skills_mtx);
        g_skills_cache[skills_cache_key(s)] = cap;
    }
    dir_read = cap.dir_read;
    return cap.declared;
}

void clear_skills_cache() {
    std::lock_guard<std::mutex> l(g_skills_mtx);
    g_skills_cache.clear();
}

} // namespace mcp// debug
