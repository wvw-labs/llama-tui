// Minimal structured logger for llama-tui.
//
// Levels (syslog-flavoured, five): ERROR < WARN < INFO < DEBUG < TRACE.
// Default INFO; -v raises to DEBUG, -vv to TRACE, -vvv adds the raw wire
// dump (HTTP request lines, SSE data lines).
//
// Sink, configured with LLAMA_TUI_LOG:
//   <path>            log file (default: $XDG_STATE_HOME/llama-tui/llama-tui.log,
//                     fallback ~/.local/state/llama-tui/llama-tui.log)
//   stderr            mirror to stderr (headless/pipe mode friendly)
//   syslog            syslog(3), ident "llama-tui"
//   off               disable
// LLAMA_TUI_LOG_LEVEL overrides the level (ERROR/WARN/INFO/DEBUG/TRACE);
// the -v flags win over the env var.
//
// The file rotates once: past 5 MB it is moved to <name>.1 (overwritten).
// Header-only, POSIX only.
#pragma once

#include <sys/stat.h>
#include <syslog.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

namespace log_ {

enum Level { ERROR = 1, WARN = 2, INFO = 3, DEBUG = 4, TRACE = 5 };

// T13: no anonymous namespace - it gave every translation unit its own
// State while emit<> has external linkage (ODR violation: which State an
// instantiation used was up to the linker, so e.g. the DEBUG lines from
// http.cpp vanished). One function-local static in an inline function is
// one object program-wide. level/wire are atomic: the UI, worker and aux
// threads read them while /set and the -v flags write them.
struct State {
    std::atomic<Level> level{INFO};
    FILE* file = nullptr;
    bool stderr_mirror = false;
    bool syslog = false;
    std::atomic<bool> wire{false}; // -vvv: untruncated SSE payloads + HTTP bodies
    std::string path;
    std::mutex mtx;
};
inline State& state() {
    static State s;
    return s;
}

inline Level parse_level(const std::string& s) {
    if (s == "ERROR") return ERROR;
    if (s == "WARN" || s == "WARNING") return WARN;
    if (s == "INFO") return INFO;
    if (s == "DEBUG") return DEBUG;
    if (s == "TRACE") return TRACE;
    return INFO;
}

// Open the sink. `dest` is the LLAMA_TUI_LOG value ("off"/"stderr"/"syslog"/
// path); empty path means the default location. Returns false when the file
// could not be opened (logging then goes to stderr once, then off).
inline bool init(const std::string& dest, Level lvl) {
    State& s = state();
    std::lock_guard<std::mutex> l(s.mtx);
    s.level = lvl;
    s.file = nullptr;
    s.stderr_mirror = false;
    s.syslog = false;
    s.path = dest;
    if (dest == "off") return true;
    if (dest == "stderr") { s.stderr_mirror = true; return true; }
    if (dest == "syslog") {
        s.syslog = true;
        openlog("llama-tui", LOG_PID, LOG_USER);
        return true;
    }
    std::string path = dest;
    if (path.empty()) {
        const char* xdg = std::getenv("XDG_STATE_HOME");
        std::string base = xdg && *xdg ? std::string(xdg)
                                       : std::string(std::getenv("HOME") ? std::getenv("HOME") : ".");
        path = base + "/llama-tui/llama-tui.log";
    }
    // mkdir -p the parent directory (0700: the log may hold sensitive lines)
    {
        std::string dir = path.substr(0, path.find_last_of('/'));
        for (size_t i = 0; i < dir.size(); i++) {
            if (dir[i] == '/') {
                std::string sub = dir.substr(0, i + 1);
                mkdir(sub.c_str(), 0700);
            }
        }
        if (!dir.empty()) mkdir(dir.c_str(), 0700);
    }
    s.file = fopen(path.c_str(), "a");
    if (!s.file) {
        fprintf(stderr, "llama-tui: cannot open log file %s - logging off\n",
                path.c_str());
        return false;
    }
    chmod(path.c_str(), 0600); // fopen honours umask; force owner-only
    s.path = path;
    return true;
}

inline void set_level(Level lvl) { state().level.store(lvl); }
inline void set_wire(bool on) { state().wire.store(on); }
inline bool wire() { return state().wire.load(); }

inline const char* level_name(Level l) {
    switch (l) {
        case ERROR: return "ERROR";
        case WARN: return "WARN";
        case INFO: return "INFO";
        case DEBUG: return "DEBUG";
        default: return "TRACE";
    }
}

// One line: "2026-12-29T21:03:44.123 INFO message". Rotates the file once
// past 5 MB. Thread-safe.
template <typename... Args>
inline void emit(Level lvl, const char* fmt, Args... args) {
    State& s = state();
    if (lvl > s.level.load()) return;
    char msg[8192];
    std::snprintf(msg, sizeof(msg), fmt, args...);
    auto now = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  now.time_since_epoch()).count() % 1000;
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm;
    localtime_r(&t, &tm);
    // 96, not 40: gcc's -Wformat-truncation sizes %04d by the int range
    // (tm_year+1900 as an unbounded int -> up to 78 bytes total).
    char stamp[96];
    std::snprintf(stamp, sizeof(stamp), "%04d-%02d-%02dT%02d:%02d:%02d.%03d ",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                  tm.tm_min, tm.tm_sec, (int)ms);
    std::lock_guard<std::mutex> l(s.mtx);
    if (s.syslog) {
        int p = lvl == ERROR ? LOG_ERR : lvl == WARN ? LOG_WARNING
              : lvl == INFO ? LOG_INFO : LOG_DEBUG;
        syslog(p, "%s", msg);
    }
    if (s.stderr_mirror) {
        std::fprintf(stderr, "%s%s\n", stamp, msg);
        std::fflush(stderr);
    }
    if (s.file) {
        std::fprintf(s.file, "%s%s\n", stamp, msg);
        std::fflush(s.file);
        long sz = std::ftell(s.file);
        if (sz > 5 * 1024 * 1024) {
            std::fclose(s.file);
            std::string old = s.path + ".1";
            std::rename(s.path.c_str(), old.c_str());
            s.file = std::fopen(s.path.c_str(), "a");
            if (s.file) chmod(s.path.c_str(), 0600); // rotation must not widen
        }
    }
}

} // namespace log_

#define L_ERROR(...) ::log_::emit(::log_::ERROR, __VA_ARGS__)
#define L_WARN(...)  ::log_::emit(::log_::WARN, __VA_ARGS__)
#define L_INFO(...)  ::log_::emit(::log_::INFO, __VA_ARGS__)
#define L_DEBUG(...) ::log_::emit(::log_::DEBUG, __VA_ARGS__)
#define L_TRACE(...) ::log_::emit(::log_::TRACE, __VA_ARGS__)