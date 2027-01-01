// Built-in tools for when the llama-server offers no built-ins via /tools
// (read_file, write_file, edit_file, exec_shell_command, file_glob_search,
// grep_search, get_info).
//
// They run per call inside the LLAMA_TUI_MCP_DOCKER container, like the MCP
// stdio servers: `docker exec -i <container> sh -c '<cmd>'` (write_file and
// edit_file pipe their content through the container's stdin). Without the
// container configured they refuse with a clear error - llama-tui never runs
// them directly on the host. The only locally answered tool remains the
// client-injected read_image (see main.cpp).
//
// Header-only, POSIX only, no external dependencies.
#pragma once

#include "json.hpp"
#include "mcp.hpp" // mcp::docker_container()

#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <functional>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <signal.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <sys/wait.h>
#include <vector>

namespace builtin_tools {

// Cap for a single tool output (the UI truncates to 4000 chars for display;
// the transport cap only guards against runaway processes).
inline constexpr size_t kOutputCap = 32u * 1024 * 1024;

inline long long now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// Single-quote a string for sh -c.
inline std::string sq(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

// Early guard: fail before anything is written when the target's directory
// does not exist or is not writable.
inline std::string dir_guard(const std::string& path) {
    return "d=\"$(dirname -- " + sq(path) + ")\"; "
           "{ [ -d \"$d\" ] && [ -w \"$d\" ]; } || "
           "{ printf 'error: %s: directory %s does not exist or is not writable\\n' " +
           sq(path) + " \"$d\" >&2; exit 1; }; ";
}

// Atomic write command for sh -c: the directory is checked first (fail
// early, before any content is written), then the content (fed via stdin)
// lands in a temp file next to the target and is moved into place with a
// single rename - `cat > target` would truncate the target first and leave
// it empty if the write dies halfway. On any failure the temp file is
// removed and the target is untouched.
//
// The target's identity is preserved (busybox-compatible):
//   - a symlink is resolved first, so the link itself survives the rename
//     and the write lands in its target;
//   - an existing target's mode (and, where permitted, owner) is copied to
//     the temp file - mktemp's 0600 must not turn a 755 script into a
//     non-executable one;
//   - a new file gets the umask default (0666 & ~umask) instead of 0600.
inline std::string atomic_write_cmd(const std::string& path) {
    std::string q = sq(path);
    return dir_guard(path) +
           "if [ -L " + q + " ]; then t=\"$(readlink -f -- " + q + ")\"; "
           "else t=" + q + "; fi; "
           "tmp=\"$(mktemp \"$(dirname -- \"$t\")/.llama-tui.XXXXXX\")\" && "
           "cat > \"$tmp\" && "
           "if [ -e \"$t\" ]; then "
           "  chmod \"$(stat -c %a \"$t\")\" \"$tmp\" 2>/dev/null; "
           "  chown \"$(stat -c %u:%g \"$t\")\" \"$tmp\" 2>/dev/null || true; "
           "else "
           "  um=$(umask); chmod \"$(printf '%o' $((0666 & ~um)))\" \"$tmp\" 2>/dev/null || true; "
           "fi; "
           "mv -f \"$tmp\" \"$t\" || { rm -f \"$tmp\"; exit 1; }";
}

struct CapResult {
    std::string out;
    int status = -1;     // exit status (-1 = signal/kill)
    std::string err;     // transport error ("" = ok)
    bool truncated = false; // output hit kOutputCap: out is incomplete
};

// Run argv (a full command line, e.g. {"sh","-c",cmd}) inside the docker
// container via `docker exec -i <container> argv...`, feed stdin_data to its
// stdin, capture stdout+stderr until EOF (deadline: timeout_sec).
inline CapResult run_in_container(const std::vector<std::string>& argv,
                                  const std::string& stdin_data,
                                  long timeout_sec,
                                  const std::function<bool()>& aborted = {}) {
    CapResult r;
    const std::string docker = mcp::docker_container();
    if (docker.empty()) {
        r.err = "needs LLAMA_TUI_MCP_DOCKER (built-in tools run via docker exec)";
        return r;
    }
    std::vector<std::string> full = {"docker", "exec", "-i", docker};
    for (const auto& a : argv) full.push_back(a);

    int in_pipe[2], out_pipe[2];
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
        r.err = std::string("pipe: ") + std::strerror(errno);
        return r;
    }
    pid_t pid = fork();
    if (pid < 0) {
        r.err = std::string("fork: ") + std::strerror(errno);
        return r;
    }
    if (pid == 0) {
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(out_pipe[1], STDERR_FILENO); // merge stderr into the capture
        ::close(in_pipe[0]);
        ::close(out_pipe[1]);
        signal(SIGPIPE, SIG_DFL); // the child gets the default action back
        std::vector<char*> cargv;
        for (auto& a : full) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);

    // T09: feed stdin and drain stdout in the SAME poll loop. The old code
    // wrote all of stdin before reading a single stdout byte: a child that
    // emits more than the pipe buffer (~64 KB) before consuming its stdin
    // (skill_exec with a chatty script) wedged both sides - and the deadline
    // only started after the write finished, so it wedged permanently.
    // stdin is non-blocking; EPIPE just stops the feeding.
    std::string in = stdin_data;
    size_t off = 0;
    int in_fd = in_pipe[1];
    bool in_open = true;
    {
        int fl = fcntl(in_fd, F_GETFL, 0);
        if (fl >= 0) fcntl(in_fd, F_SETFL, fl | O_NONBLOCK);
    }

    long long deadline = now_ms() + timeout_sec * 1000;
    for (;;) {
        long long left = deadline - now_ms();
        if (left <= 0) {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
            if (in_open) ::close(in_fd);
            r.err = "timed out after " + std::to_string(timeout_sec) + "s";
            return r;
        }
        // T23: CTRL+C during a tool call kills the child instead of letting
        // it run to the timeout.
        if (aborted && aborted()) {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
            if (in_open) ::close(in_fd);
            r.err = "aborted";
            return r;
        }
        struct pollfd pf[2];
        int nf = 0;
        pf[nf].fd = out_pipe[0];
        pf[nf].events = POLLIN;
        pf[nf].revents = 0;
        nf++;
        if (in_open) {
            pf[nf].fd = in_fd;
            pf[nf].events = POLLOUT;
            pf[nf].revents = 0;
            nf++;
        }
        int pr = poll(pf, nf, (int)std::min<long>(left, 200));
        if (pr < 0 && errno != EINTR) {
            r.err = std::string("poll: ") + std::strerror(errno);
            ::close(out_pipe[0]);
            if (in_open) ::close(in_fd);
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
            return r;
        }
        // stdin writable: push more of it (write_file/edit_file content)
        if (in_open && (pf[1].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t n = ::write(in_fd, in.data() + off, in.size() - off);
            if (n > 0) {
                off += (size_t)n;
            } else if (n < 0 && errno == EAGAIN) {
                // pipe full for now - try again on the next POLLOUT
            } else {
                in_open = false; // EPIPE & co: the child is gone
                ::close(in_fd);
            }
            if (in_open && off >= in.size()) {
                in_open = false;
                ::close(in_fd);
            }
        }
        // POLLHUP/POLLERR included: once the child exited and the buffer is
        // drained, poll reports the hangup without POLLIN - the read then
        // returns 0 (EOF) and ends the capture.
        if (pr > 0 && (pf[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            char buf[8192];
            ssize_t n = ::read(out_pipe[0], buf, sizeof buf);
            if (n > 0) {
                if (r.out.size() + (size_t)n > kOutputCap) {
                    r.out.append(buf, (size_t)n);
                    r.out.resize(kOutputCap);
                    r.out += "\n... (truncated)";
                    r.truncated = true;
                    continue;
                }
                r.out.append(buf, (size_t)n);
            } else if (n == 0) {
                break; // EOF: process closed stdout/stderr
            } else if (errno != EINTR) {
                r.err = std::string("read: ") + std::strerror(errno);
                break;
            }
        }
    }
    if (in_open) ::close(in_fd);
    ::close(out_pipe[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    r.status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return r;
}

// ---------------------------------------------------------------- tools

inline mj::Value def(const std::string& name, const std::string& desc,
                     mj::Value params) {
    mj::Value fn = mj::mkObj();
    fn["name"] = mj::mkStr(name);
    fn["description"] = mj::mkStr(desc);
    fn["parameters"] = params;
    mj::Value d = mj::mkObj();
    d["type"] = mj::mkStr("function");
    d["function"] = fn;
    return d;
}

inline mj::Value prop(const std::string& type, const std::string& desc) {
    mj::Value p = mj::mkObj();
    p["type"] = mj::mkStr(type);
    p["description"] = mj::mkStr(desc);
    return p;
}

inline mj::Value obj_schema(std::vector<std::pair<std::string, mj::Value>> props,
                            std::vector<std::string> required) {
    mj::Value s = mj::mkObj();
    s["type"] = mj::mkStr("object");
    mj::Value pr = mj::mkObj();
    for (auto& kv : props) pr[kv.first] = kv.second;
    s["properties"] = pr;
    mj::Value rq = mj::mkArr();
    for (auto& r : required) rq.push(mj::mkStr(r));
    s["required"] = rq;
    return s;
}

// The OpenAI definitions of the built-in tools (in prompt order).
inline std::vector<mj::Value> definitions() {
    std::vector<mj::Value> out;
    out.push_back(def("read_file",
        "Read a file from the working directory (optionally a line range).",
        obj_schema({{"path", prop("string", "File path to read")},
                    {"start_line", prop("integer", "First line (1-based)")},
                    {"end_line", prop("integer", "Last line (inclusive)")}},
                   {"path"})));
    out.push_back(def("write_file",
        "Write content to a file, creating or overwriting it.",
        obj_schema({{"path", prop("string", "File path to write")},
                    {"content", prop("string", "Full file content")}},
                   {"path", "content"})));
    out.push_back(def("edit_file",
        "Replace every occurrence of old_text with new_text in a file.",
        obj_schema({{"path", prop("string", "File path to edit")},
                    {"old_text", prop("string", "Exact text to replace")},
                    {"new_text", prop("string", "Replacement text")}},
                   {"path", "old_text", "new_text"})));
    out.push_back(def("exec_shell_command",
        "Run a shell command inside the container and return its output.",
        obj_schema({{"command", prop("string", "Shell command to run")},
                    {"timeout", prop("integer", "Timeout in seconds")}},
                   {"command"})));
    out.push_back(def("file_glob_search",
        "Find files by glob pattern (find -name) under a path.",
        obj_schema({{"pattern", prop("string", "Glob pattern, e.g. *.cpp")},
                    {"path", prop("string", "Directory to search (default: .)")},
                    {"max_depth", prop("integer", "Maximum directory depth")}},
                   {"pattern"})));
    out.push_back(def("grep_search",
        "Search for a pattern in files (grep -rEn).",
        obj_schema({{"pattern", prop("string", "Regular expression to search for")},
                    {"path", prop("string", "File or directory (default: .)")},
                    {"include", prop("string", "Only these files, e.g. *.cpp")},
                    {"ignore_case", prop("boolean", "Case-insensitive search")}},
                   {"pattern"})));
    out.push_back(def("get_info",
        "Show the working directory and OS inside the container.",
        obj_schema({}, {})));
    return out;
}

inline const std::vector<const char*>& names() {
    static const std::vector<const char*> n = {
        "read_file", "write_file", "edit_file", "exec_shell_command",
        "file_glob_search", "grep_search", "get_info"};
    return n;
}

inline bool is_builtin(const std::string& name) {
    for (const char* n : names()) {
        if (name == n) return true;
    }
    return false;
}

// Parameter accessors.
inline std::string pstr(const mj::Value& p, const char* key) {
    const mj::Value* v = p.find(key);
    return (v && v->is_string()) ? v->str : std::string();
}
inline long pint(const mj::Value& p, const char* key, long def = 0) {
    const mj::Value* v = p.find(key);
    return (v && v->is_number()) ? (long)v->as_number() : def;
}
inline bool pbool(const mj::Value& p, const char* key) {
    const mj::Value* v = p.find(key);
    return v && v->is_bool() && v->b;
}

// Execute a built-in tool inside the container. err set on failure.
// max_bytes caps the content write_file/edit_file accept (0 = unlimited):
// oversized content is rejected before anything is spawned.
inline std::string exec(const std::string& name, const mj::Value& params,
                        long timeout_sec, size_t max_bytes, std::string& err,
                        const std::function<bool()>& aborted = {}) {
    auto sh = [&](const std::string& cmd, const std::string& stdin_data,
                  long t) -> CapResult {
        return run_in_container({"sh", "-c", cmd}, stdin_data, t, aborted);
    };
    auto shd = [&](const std::string& cmd) -> CapResult {
        return sh(cmd, "", timeout_sec);
    };
    if (name == "get_info") {
        CapResult r = shd("printf 'container cwd: %s\\n' \"$(pwd)\"; uname -sr 2>/dev/null || uname -a");
        if (!r.err.empty()) { err = r.err; return {}; }
        return r.out;
    }
    if (name == "exec_shell_command") {
        std::string cmd = pstr(params, "command");
        if (cmd.empty()) { err = "exec_shell_command needs a \"command\" parameter"; return {}; }
        // The write cap applies here too, early: an oversized command text
        // is rejected before anything is spawned. (No ulimit -f: it caps per
        // file and would kill scripts mid-write; what the command writes is
        // its business.)
        if (max_bytes > 0 && cmd.size() > max_bytes) {
            err = "command too large: " + std::to_string(cmd.size()) + " bytes > " +
                  std::to_string(max_bytes / 1024) + " KB cap";
            return {};
        }
        long t = pint(params, "timeout", timeout_sec);
        if (t <= 0) t = timeout_sec;
        CapResult r = sh(cmd, "", t);
        if (!r.err.empty()) { err = r.err; return {}; }
        if (r.status != 0) {
            return "exit " + std::to_string(r.status) + "\n" + r.out;
        }
        return r.out;
    }
    if (name == "read_file") {
        std::string path = pstr(params, "path");
        if (path.empty()) { err = "read_file needs a \"path\" parameter"; return {}; }
        long s = pint(params, "start_line", 0);
        long e = pint(params, "end_line", 0);
        std::string cmd;
        if (s > 0 || e > 0) {
            cmd = "sed -n '" + std::to_string(s > 0 ? s : 1) + "," +
                  std::to_string(e > 0 ? e : 99999999) + "p' -- " + sq(path);
        } else {
            cmd = "cat -- " + sq(path);
        }
        CapResult r = shd(cmd);
        if (!r.err.empty()) { err = r.err; return {}; }
        if (r.status != 0) { err = "read failed (exit " + std::to_string(r.status) + ")"; return {}; }
        return r.out;
    }
    if (name == "write_file") {
        std::string path = pstr(params, "path");
        const mj::Value* c = params.find("content");
        if (path.empty() || !c || !c->is_string()) {
            err = "write_file needs \"path\" and \"content\"";
            return {};
        }
        if (max_bytes > 0 && c->str.size() > max_bytes) {
            err = "content too large: " + std::to_string(c->str.size()) + " bytes > " +
                  std::to_string(max_bytes / 1024) + " KB cap";
            return {};
        }
        CapResult r = sh(atomic_write_cmd(path), c->str, timeout_sec);
        if (!r.err.empty()) { err = r.err; return {}; }
        if (r.status != 0) {
            err = "write failed (exit " + std::to_string(r.status) + ")" +
                  (r.out.empty() ? "" : ": " + r.out);
            return {};
        }
        return "wrote " + std::to_string(c->str.size()) + " bytes to " + path;
    }
    if (name == "edit_file") {
        std::string path = pstr(params, "path");
        std::string old_text = pstr(params, "old_text");
        std::string new_text = pstr(params, "new_text");
        if (path.empty() || old_text.empty()) {
            err = "edit_file needs \"path\" and \"old_text\"";
            return {};
        }
        if (max_bytes > 0 && new_text.size() > max_bytes) {
            err = "new_text too large: " + std::to_string(new_text.size()) + " bytes > " +
                  std::to_string(max_bytes / 1024) + " KB cap";
            return {};
        }
        // Fail early when the file is not there, before reading/writing.
        CapResult chk = shd("[ -f " + sq(path) + " ] || { printf 'error: %s: no such file\\n' " +
                            sq(path) + " >&2; exit 1; }");
        if (!chk.err.empty()) { err = chk.err; return {}; }
        if (chk.status != 0) { err = chk.out.empty() ? "read failed" : chk.out; return {}; }
        // Read, replace client-side, write back (exact text replacement).
        CapResult rd = shd("cat -- " + sq(path));
        if (!rd.err.empty()) { err = rd.err; return {}; }
        if (rd.status != 0) { err = "read failed (exit " + std::to_string(rd.status) + ")"; return {}; }
        if (rd.truncated) {
            // Writing the truncated content back would destroy the file.
            err = "file too large: " + path + " exceeds the " +
                  std::to_string(kOutputCap / (1024 * 1024)) +
                  " MB read cap - refusing to edit truncated content";
            return {};
        }
        std::string content = rd.out;
        size_t count = 0;
        std::string out;
        size_t pos = 0;
        while (true) {
            size_t f = content.find(old_text, pos);
            if (f == std::string::npos) break;
            out.append(content, pos, f - pos);
            out += new_text;
            pos = f + old_text.size();
            count++;
        }
        if (count == 0) { err = "old_text not found in " + path; return {}; }
        out.append(content, pos);
        // Atomic write-back: the file is only replaced once the new content
        // is complete (temp file + rename), so a dying write cannot corrupt
        // it.
        CapResult wr = sh(atomic_write_cmd(path), out, timeout_sec);
        if (!wr.err.empty()) { err = wr.err; return {}; }
        if (wr.status != 0) {
            err = "write failed (exit " + std::to_string(wr.status) + ")" +
                  (wr.out.empty() ? "" : ": " + wr.out);
            return {};
        }
        return "replaced " + std::to_string(count) + " occurrence(s) in " + path;
    }
    if (name == "file_glob_search") {
        std::string pattern = pstr(params, "pattern");
        if (pattern.empty()) { err = "file_glob_search needs a \"pattern\" parameter"; return {}; }
        std::string path = pstr(params, "path");
        if (path.empty()) path = ".";
        // Searches recursively under `path` (default: the container's cwd).
        // A bad path fails loudly instead of silently returning nothing.
        std::string cmd = "cd -- " + sq(path) + " && find . -name " + sq(pattern);
        long depth = pint(params, "max_depth", 0);
        if (depth > 0) cmd += " -maxdepth " + std::to_string(depth);
        CapResult r = shd(cmd);
        if (!r.err.empty()) { err = r.err; return {}; }
        if (r.status != 0) { err = "search failed (exit " + std::to_string(r.status) + ")"; return {}; }
        return r.out.empty() ? "(no matches)" : r.out;
    }
    if (name == "grep_search") {
        std::string pattern = pstr(params, "pattern");
        if (pattern.empty()) { err = "grep_search needs a \"pattern\" parameter"; return {}; }
        std::string path = pstr(params, "path");
        if (path.empty()) path = ".";
        std::string inc = pstr(params, "include");
        std::string cmd;
        if (!inc.empty()) {
            // busybox grep has no --include: filter the files with find.
            // T22: -E in both branches (the include branch used basic regex:
            // "foo|bar" matched without include and nothing with it), and
            // find takes the path directly - "cd" failed when path was a file.
            cmd = "find -- " + sq(path) + " -name " + sq(inc) +
                  " -type f -exec grep -HEn";
        } else {
            cmd = "grep -rEn";
        }
        if (pbool(params, "ignore_case")) cmd += "i";
        cmd += " -e " + sq(pattern);
        if (inc.empty()) cmd += " " + sq(path);
        else cmd += " {} +";
        CapResult r = shd(cmd);
        if (!r.err.empty()) { err = r.err; return {}; }
        if (inc.empty() && r.status == 1) return "(no matches)";
        if (r.status != 0 && r.out.empty()) {
            err = "grep failed (exit " + std::to_string(r.status) + ")";
            return {};
        }
        if (r.out.empty()) return "(no matches)";
        return r.out;
    }
    err = "unknown built-in tool: " + name;
    return {};
}

} // namespace builtin_tools