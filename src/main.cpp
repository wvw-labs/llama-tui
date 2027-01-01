// llama-tui: TUI chat client for llama.cpp (llama-server)
//
// - OpenAI-compatible chat completions (/v1/chat/completions, SSE streaming)
// - Tools are fetched from the server endpoint GET /tools and passed into the
//   chat request in OpenAI format (definition is already OAI-compatible).
// - Tool calls are executed via POST /tools (format see
//   tools/server/README-dev.md in the llama.cpp repo).
// - Skills: the client extends the server's skills_list result with the
//   Claude-compatible skills found in .claude/skills under the CWD, and
//   answers skills_read from the CWD first (server only as fallback).
// - MCP: the client also speaks MCP itself for the servers in mcp.json
//   (see mcp.hpp): http/sse servers via their HTTP transports, stdio servers
//   per call in a fresh process inside the LLAMA_TUI_MCP_DOCKER container
//   (docker exec - required for stdio; never run directly on the host).
//   Their tools join the tool lists as "<server>_<tool>".
// - Performance data: counters and timings from the OpenAI stream itself
//   (usage + timings chunks, requested via stream_options include_usage)
//   + /props. No /metrics dependency.
//
// No external dependencies at runtime: sockets, termios, ANSI escape codes.
// https:// is served by statically linked libcurl (the build fetches pinned
// artifacts via scripts/fetch-deps.sh + scripts/deps.lock).
//
// Threading model:
//   UI thread    - owns all UI state (g_lines, g_input, ...), renders, reads keys.
//   chat worker  - one chat turn (streaming + tool rounds); talks to the UI only
//                  through the event queue.
//   aux worker   - /connect, /tools, /props (so the UI never blocks).
// Shared state is protected by g_state_mtx (server info), g_msg_mtx (chat
// history) and g_q_mtx (event queue).

#include "json.hpp"
#include "http.hpp"
#include "log.hpp"
#include "sanitize.hpp"
#include "skills.hpp"
#include "mcp.hpp"
#include "builtin_tools.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <clocale>
#include <csignal>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <map>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>

// ---------------------------------------------------------------- globals

// Server URL. Read by the UI, the chat worker, aux jobs and the perf thread;
// /connect <url> may change it at runtime, so every access goes through the
// accessors below.
static std::mutex g_url_mtx;
static std::string g_url = "http://127.0.0.1:8080";
static std::string get_url() {
    std::lock_guard<std::mutex> l(g_url_mtx);
    return g_url;
}
static void set_url(const std::string& u) {
    std::lock_guard<std::mutex> l(g_url_mtx);
    g_url = u;
}

// Server info: written by the connect job, read by the UI and the chat worker.
static std::mutex g_state_mtx;
static std::string g_model;                // full model ID for API requests
static std::string g_model_short;          // short name for display
static std::vector<mj::Value> g_tools;     // OpenAI tool definitions
// T14: the server + client built-in tools WITHOUT the MCP part, snapshotted
// at connect time; /mcp reload rebuilds g_tools from it.
static std::vector<mj::Value> g_base_tools;

// MCP servers from mcp.json (path via LLAMA_TUI_MCP_CONFIG). Loaded at
// startup and on /mcp reload; read by the chat worker, aux jobs and the UI,
// so every access goes through g_mcp_mtx (the config is small - copy it).
static std::mutex g_mcp_mtx;
static mcp::Config g_mcp;
// T15: exact "<server>_<tool>" -> server-name map, filled when the tool list
// is built. Routing by name prefix alone misroutes when one server name is a
// prefix of another ("a" vs "a_b": "a_b_x" went to "a").
static std::map<std::string, std::string> g_mcp_route;

// T17: setenv/getenv are not thread-safe. /clear re-reads the .env files
// (setenv on the UI thread) while a chat turn may still read the environment
// (getenv on the worker). Serialize both sides.
static std::mutex g_env_mtx;
static std::string env_get(const char* name) {
    std::lock_guard<std::mutex> l(g_env_mtx);
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}
static void env_set(const std::string& name, const std::string& value) {
    std::lock_guard<std::mutex> l(g_env_mtx);
    setenv(name.c_str(), value.c_str(), 1);
}

static mcp::Config mcp_config() {
    std::lock_guard<std::mutex> l(g_mcp_mtx);
    return g_mcp;
}
static std::atomic<int> g_n_ctx{0};        // context window from /props (0 = unknown)
// LLAMA_TUI_CONTEXT_SIZE / /set CONTEXT_SIZE: fallback context window in
// tokens for servers that do not report n_ctx via /props (plain
// OpenAI-compatible APIs do not expose the window size anywhere). Default
// 512K; 0 = no fallback. The effective window is /props's n_ctx when known,
// else this value.
static std::atomic<long> g_context_size{512 * 1024};
// LLAMA_TUI_COMPACT_THRESHOLD / /set COMPACT_THRESHOLD: the percentage of
// the context window that triggers compaction (default 80).
static std::atomic<int> g_compact_threshold{80};
static std::atomic<bool> g_connected{false};
static std::atomic<bool> g_connecting{false};

// Chat history (OpenAI format). Only completed turns live here.
static std::mutex g_msg_mtx;
static std::vector<mj::Value> g_messages;

// Compaction mode (LLAMA_TUI_COMPACT / /set COMPACT):
// 0 = compact only on context overflow (nothing proactively; on a
//     server-side context rejection the client trims harder and retries),
// 1 = simple (old messages are dropped at the threshold),
// 2 = intelligent session restart (default): the model documents the state
//     via COMPACT_PROMPT and writes a continuation prompt via
//     COMPACT_RESUME; llama-tui then clears the session and continues with
//     that prompt.
// 3 = LLM auto-compaction (the dropped messages are summarized first and the
//     summary is kept as a system message).
static std::atomic<int> g_compact_mode{2};

// Prompts for the session-restart compaction (mode 2), customizable via
// LLAMA_TUI_COMPACT_PROMPT / LLAMA_TUI_COMPACT_RESUME (and /set
// COMPACT_PROMPT / COMPACT_RESUME).
static std::mutex g_compact_prompt_mtx;
static std::string g_compact_prompt =
    R"PROMPT(ACHTUNG: Dein Context-Fenster ist fast voll. Du wirst gleich neu gestartet und verlierst dabei den gesamten bisherigen Verlauf.

Beende die Arbeit JETZT und sichere den Zustand.

Regeln:
- Beginne nichts Neues. Keine weiteren Analysen, Tests oder Refactorings.
- Bringe nur eine laufende Änderung in einen konsistenten Zustand, wenn das mit wenigen kleinen Schritten möglich ist. Sonst notiere genau, was halb fertig ist.
- Lies keine großen Dateien und erzeuge keine langen Ausgaben.

Dokumentiere den Stand dort, wo es in diesem Projekt vorgesehen ist (z. B. TODO.md, Agentsboard, Notizdateien):
- Was ist erledigt, was ist in Arbeit, was ist offen?
- Welche Entscheidungen wurden getroffen und warum?
- Was wurde versucht und hat nicht funktioniert?

Markiere nur als erledigt, was wirklich fertig und geprüft ist.
Eine Antwort im Chat ist nicht nötig.
)PROMPT";
static std::string g_compact_resume_prompt =
    R"PROMPT(Schreibe jetzt den Prompt, mit dem du neu gestartet wirst, damit die Arbeit sofort weitergehen kann.

Der neue Agent kennt den bisherigen Verlauf NICHT. Alles, was er wissen muss, steht in deinem Prompt oder in Dateien, die du darin nennst.

Der Prompt enthält:
1. Auftrag: die ursprüngliche Aufgabe und das Ziel, möglichst im Wortlaut, inklusive späterer Änderungen durch den Benutzer.
2. Vorgaben: alle Regeln, Einschränkungen und Wünsche des Benutzers, auch erteilte und verweigerte Freigaben.
3. Stand: was erledigt und geprüft ist, was halb fertig ist, was noch ungeprüft ist.
4. Nächster Schritt: die konkrete erste Aktion, danach die weiteren offenen Punkte.
5. Wissen: wichtige Entscheidungen, Erkenntnisse und Sackgassen, damit nichts wiederholt wird.
6. Referenzen: relevante Dateipfade, Befehle, IDs und laufende Prozesse oder Sub-Agenten. Verweise auf Dateien, statt ihren Inhalt zu kopieren.

Erfinde nichts. Kennzeichne Unsicheres als unsicher.

Gib NUR den Prompt aus, ohne Einleitung oder Kommentar und ohne Tool-Aufrufe. Deine Ausgabe wird unverändert an den neuen Agenten übergeben.
)PROMPT";

// Session stats for the log: start time and turn count (the turn end line
// carries the per-turn duration; the shutdown line the session uptime).
static long long g_session_start_ms = 0;
static std::atomic<int> g_turn_count{0};
// Per-chat stats for the bottom bar. Tool calls and tokens are counters
// reset on /clear, /load, the compact session restart and every fresh-context
// queue turn (each queued prompt starts a new chat). Message counts are
// derived from g_messages at render time, so they always match the history
// ("current chat") even after a restart dropped the counters.
static std::atomic<int> g_chat_tool_calls{0};
static std::atomic<long long> g_chat_tokens{0}; // prompt + completion tokens

static void reset_chat_stats() {
    g_chat_tool_calls = 0;
    g_chat_tokens = 0;
}
// Set while compact_restart_session() runs its internal turns: those turns
// must not re-trigger the threshold check (else a small context window would
// restart the session after every single turn, forever).
static std::atomic<bool> g_compact_in_restart{0};

static std::string compact_prompt() {
    std::lock_guard<std::mutex> l(g_compact_prompt_mtx);
    return g_compact_prompt;
}
static std::string compact_resume_prompt() {
    std::lock_guard<std::mutex> l(g_compact_prompt_mtx);
    return g_compact_resume_prompt;
}
// Human-readable name of the current COMPACT mode (for /set and the log).
static std::string compact_mode_name() {
    switch (g_compact_mode.load()) {
        case 0:  return "compact only on context overflow";
        case 1:  return "simple (drop old messages)";
        case 3:  return "LLM auto-compaction";
        default: return "intelligent session restart";
    }
}

// Headless / pipe mode (-p PROMPT or piped stdin): no raw terminal, no
// alternate screen. Assistant deltas stream to stdout, tool progress and
// status go to stderr.
static bool g_headless = false;
static bool g_headless_failed = false; // set when the headless turn failed

// Prompt queue for /run: each queued prompt runs as its own chat turn with a
// fresh context (the history is reset before the turn). CTRL+C and /clear
// kill the whole queue.
static std::mutex g_queue_mtx;
static std::deque<std::string> g_prompt_queue;
// Bumped by /clear; the chat worker stops its batch when it changes, so a
// cleared history is never written to by a turn that was already running.
static std::atomic<unsigned long long> g_clear_epoch{0};

static std::atomic<bool> g_busy{false};     // a chat turn is running
static std::atomic<bool> g_aux_busy{false}; // a background command is running
static std::atomic<bool> g_abort{false};
// Atomic, not volatile sig_atomic_t: the perf thread reads it while the main
// thread and the signal handler write it; volatile gives no ordering TSan
// accepts (data race on /quit vs perf_loop).
static std::atomic<bool> g_running{1};
static volatile sig_atomic_t g_resized = 0;
static std::thread g_worker;
static std::thread g_aux;
static std::thread g_perf_thread;           // live performance stats thread

// Live generation stats (written by the chat worker, read by the perf thread).
static std::atomic<bool> g_generating{false};      // tokens are streaming right now
static std::atomic<unsigned long long> g_live_chunks{0}; // delta chunks this turn
static std::atomic<long long> g_live_start_ms{0};  // when the first chunk arrived

static long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Wake-up pipe: push_event() writes a byte so the UI loop's poll() returns
// immediately instead of waiting out its timeout. Keeps streaming latency low
// and lets the UI render at (almost) the speed tokens arrive.
static int g_wake_pipe[2] = {-1, -1};
static void wake_ui() {
    int fd = g_wake_pipe[1];
    if (fd >= 0) {
        char b = 1;
        ssize_t r = write(fd, &b, 1);
        (void)r;
    }
}
static void drain_wake_pipe() {
    if (g_wake_pipe[0] < 0) return;
    char buf[256];
    while (read(g_wake_pipe[0], buf, sizeof(buf)) > 0) {}
}

// Configurable limits/timeouts (from environment variables, overridable at
// runtime via /set). Atomic because the UI thread, chat worker, aux worker and
// perf thread read them while /set may update them. Defaults in parentheses.
static std::atomic<long> g_http_timeout{10};      // info fetches: /props, /v1/models, /tools (10 s)
static std::atomic<long> g_tool_timeout{120};     // tool execution via POST /tools (120 s)
static std::atomic<int> g_max_tool_rounds{300};    // tool-call rounds per chat turn (300)
// Caps in KB (0 = unlimited), changeable via LLAMA_TUI_TOOL_READ_KB /
// LLAMA_TUI_TOOL_WRITE_KB and /set TOOL_READ_KB / TOOL_WRITE_KB:
//   - READ: every tool result - read_file, grep_search, exec_shell_command
//     output, MCP and llama-server tools alike (capped in call_tool)
//   - WRITE: the content write_file accepts and edit_file's new_text
//     (rejected before the container is spawned)
static std::atomic<long> g_tool_read_kb{128};
static std::atomic<long> g_tool_write_kb{128};
// Own cap for images (read_image tool and /img attachments), much larger
// than the text caps: LLAMA_TUI_IMAGE_KB / /set IMAGE_KB (default 8192 KB,
// 0 = unlimited).
static std::atomic<long> g_image_kb{8192};
static std::atomic<long> g_loop_repeat{4};         // thinking-loop guard: same reasoning unit
                                                   // this often in the window -> cut off (0 = off)
// Nudge message sent to the model when the loop guard cuts off looping
// reasoning (LLAMA_TUI_LOOP_NUDGE / /set LOOP_NUDGE). Mutex-protected like
// the API key: written by /set, read by the chat worker.
static const char* kDefaultLoopNudge = "Enough thinking - get to work. Answer directly and briefly, no further reasoning.";
static std::mutex g_nudge_mtx;
static std::string g_loop_nudge = kDefaultLoopNudge;
static std::string get_loop_nudge() {
    std::lock_guard<std::mutex> l(g_nudge_mtx);
    return g_loop_nudge.empty() ? std::string(kDefaultLoopNudge) : g_loop_nudge;
}
static std::atomic<size_t> g_scrollback{50000};   // max chat lines kept in the scrollback (50000; 0 = unlimited)

// API key (from LLAMA_TUI_API_KEY, overridable via /set API_KEY=...). Mutex-
// protected because std::string is not atomic; auth_headers() reads it.
static std::mutex g_api_key_mtx;
static std::string g_api_key;

// Minimum time between two full redraws (frame pacing). Without it the UI
// would render once per token (250+ fps), flooding slow terminals.
static const int kMinFrameMs = 8;

// Read a positive integer from an environment variable; fall back to def.
static long env_long(const char* name, long def) {
    const char* v = std::getenv(name);
    if (!v || !*v) return def;
    char* end = nullptr;
    long n = std::strtol(v, &end, 10);
    if (end == v || *end != '\0' || n < 1) return def;
    return n;
}

struct Event {
    std::string kind; // delta|reasoning|line|tool|toolres|tool_prompt|done|error|info|status|perf|tick
    std::string text;
    int fg = 37;      // "line" only
    bool bold = false;
};
static std::mutex g_q_mtx;
static std::deque<Event> g_q;

static void push_event(Event e) {
    // Every event the UI shows also lands in the log: error/warn at their
    // level, notices at INFO, tool traffic at DEBUG (the full tool call is
    // logged with timings in call_tool), streaming chunks at TRACE.
    if (e.kind == "error") L_ERROR("event error: %s", e.text.c_str());
    else if (e.kind == "warn") L_WARN("event warn: %s", e.text.c_str());
    else if (e.kind == "info" || e.kind == "status")
        L_INFO("event: %s", e.text.c_str());
    else if (e.kind == "tool") L_DEBUG("event tool: %s", e.text.c_str());
    else if (e.kind == "toolres")
        L_DEBUG("event toolres: %.160s", e.text.c_str());
    {
        std::lock_guard<std::mutex> l(g_q_mtx);
        g_q.push_back(std::move(e));
    }
    wake_ui();
}
static bool pop_event(Event& e) {
    std::lock_guard<std::mutex> l(g_q_mtx);
    if (g_q.empty()) return false;
    e = std::move(g_q.front());
    g_q.pop_front();
    return true;
}
static void push_line(const std::string& text, int fg = 37, bool bold = false) {
    push_event(Event{"line", text, fg, bold});
}

static HttpHeaderList auth_headers() {
    HttpHeaderList h;
    std::lock_guard<std::mutex> l(g_api_key_mtx);
    if (!g_api_key.empty()) h.push_back({"Authorization", std::string("Bearer ") + g_api_key});
    return h;
}

static bool is_aborted() { return g_abort.load(); }

// ---------------------------------------------------------------- UTF-8 / text helpers

static bool utf8_next(const std::string& s, size_t i, uint32_t& cp, size_t& len) {
    return mj::utf8_decode(s, i, cp, len); // invalid: cp = U+FFFD, len = 1
}

// Cut `s` to at most max_bytes without splitting a multibyte character.
static std::string utf8_truncate(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t cut = max_bytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
    return s.substr(0, cut);
}

static std::string trim_ws(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) b++;
    while (e > b && std::isspace((unsigned char)s[e - 1])) e--;
    return s.substr(b, e - b);
}

// Length of the URL scheme prefix (0 when unsupported). Both http:// and
// https:// are accepted; callers that normalize user input append http://.
static size_t scheme_len(const std::string& s) {
    if (s.compare(0, 8, "https://") == 0) return 8;
    if (s.compare(0, 7, "http://") == 0) return 7;
    return 0;
}

// True when the command sets the API key ("/set API_KEY=...", any case and
// with an optional LLAMA_TUI_ prefix - the same normalisation handle_set uses).
// Such commands are kept out of the input history: otherwise the up-arrow
// would reveal the key on screen.
static bool sets_api_key(const std::string& text) {
    if (text.size() < 5 || text.compare(0, 5, "/set ") != 0) return false;
    std::string arg = trim_ws(text.substr(5));
    size_t eq = arg.find('=');
    if (eq == std::string::npos) return false;
    std::string name = trim_ws(arg.substr(0, eq));
    for (auto& c : name) c = (char)std::toupper((unsigned char)c);
    if (name.size() > 10 && name.compare(0, 10, "LLAMA_TUI_") == 0) name = name.substr(10);
    return name == "API_KEY";
}

// Same predicate as sets_api_key, but returns the command with the value
// replaced: "/set API_KEY=sk-..." -> "/set API_KEY=****". Used for the log
// so the key never lands in the (0600, but world-readable on shared hosts)
// log file in plaintext.
static std::string mask_api_key_cmd(const std::string& cmd) {
    if (!sets_api_key(cmd)) return cmd;
    size_t eq = cmd.find('=', 5);
    if (eq == std::string::npos) return cmd;
    return cmd.substr(0, eq + 1) + "****";
}

// Display width in terminal cells (emoji/CJK = 2, combining marks = 0) comes
// from sanitize.hpp, shared with llama-stats so both count cells identically.
// Important: the terminal counts cells, not codepoints - otherwise a line
// with emoji exceeds the width, wraps and corrupts the screen layout.

static size_t cell_count(const std::string& s) {
    size_t cells = 0;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp; size_t len;
        utf8_next(s, i, cp, len);
        cells += (size_t)char_cells(cp);
        i += len;
    }
    return cells;
}

// Truncate to max cell width; wide characters are never split
static std::string trunc_width(const std::string& s, size_t width) {
    if (cell_count(s) <= width) return s;
    std::string out;
    size_t cells = 0;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp; size_t len;
        utf8_next(s, i, cp, len);
        size_t w = (size_t)char_cells(cp);
        if (cells + w > width) break;
        out.append(s, i, len);
        cells += w;
        i += len;
    }
    return out;
}

static std::string pad_width(const std::string& s, size_t width) {
    size_t n = cell_count(s);
    if (n >= width) return s;
    return s + std::string(width - n, ' ');
}

// The cells [start, start+count) of `s`. Characters are never split; if the
// first included character starts after `start`, the gap is filled with spaces
// so that columns stay aligned.
static std::string slice_cells(const std::string& s, size_t start, size_t count) {
    std::string out;
    size_t cum = 0;
    bool started = false;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp; size_t len;
        utf8_next(s, i, cp, len);
        size_t w = (size_t)char_cells(cp);
        if (cum + w > start + count) break;
        if (cum >= start) {
            if (!started) {
                out.assign(cum - start, ' ');
                started = true;
            }
            out.append(s, i, len);
        }
        cum += w;
        i += len;
    }
    return out;
}

// Make untrusted text (model output, tool results, server strings) safe to
// print. The implementation is shared with llama-stats (sanitize.hpp) so both
// binaries strip terminal control sequences identically.
static std::string sanitize(const std::string& s) {
    return sanitize_text(s);
}

// Word wrap at spaces when possible, otherwise at the cell limit.
static void wrap_segment(const std::string& seg, size_t width, std::vector<std::string>& out) {
    std::string cur;
    size_t cells = 0;
    size_t brk = std::string::npos; // byte offset in cur just after the last space
    for (size_t i = 0; i < seg.size();) {
        uint32_t cp; size_t len;
        utf8_next(seg, i, cp, len);
        size_t w = (size_t)char_cells(cp);
        if (cp == ' ' && cells + w > width) { // a space that would overflow just ends the line
            out.push_back(cur);
            cur.clear();
            cells = 0;
            brk = std::string::npos;
            i += len;
            continue;
        }
        while (cells + w > width && !cur.empty()) {
            std::string line;
            if (brk != std::string::npos) {
                line = cur.substr(0, brk);
                while (!line.empty() && line.back() == ' ') line.pop_back();
            }
            if (!line.empty()) { // wrap at the last space
                std::string rest = cur.substr(brk);
                out.push_back(line);
                cur = rest;
                cells = cell_count(cur);
            } else {             // no usable space: hard break
                out.push_back(cur);
                cur.clear();
                cells = 0;
            }
            brk = std::string::npos;
        }
        cur.append(seg, i, len);
        cells += w;
        if (cp == ' ') brk = cur.size();
        i += len;
    }
    if (!cur.empty()) out.push_back(cur);
}

static std::vector<std::string> wrap_text(const std::string& text, size_t width) {
    std::vector<std::string> out;
    if (width == 0) width = 1;
    size_t start = 0;
    while (true) {
        size_t nl = text.find('\n', start);
        std::string seg = (nl == std::string::npos) ? text.substr(start)
        : text.substr(start, nl - start);
        if (cell_count(seg) <= width) out.push_back(seg);
        else wrap_segment(seg, width, out);
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return out;
}

// ---------------------------------------------------------------- UI state

struct Line {
    std::string text;
    int fg = 37;
    bool bold = false;
    // wrap cache: re-wrapped only when the text grew or the width changed
    std::vector<std::string> wrapped{};
    int wrapped_w = -1;
    size_t wrapped_len = (size_t)-1;
};

static std::vector<Line> g_lines;
static size_t g_cur_line = std::string::npos;        // current streaming assistant line
static size_t g_cur_reason_line = std::string::npos; // current reasoning line
static std::string g_input;
static size_t g_input_pos = 0; // cursor position in g_input (byte offset, always on a codepoint boundary)
static std::vector<std::string> g_history;
static int g_hist_idx = -1; // -1 = new input
static std::string g_hist_tmp;

// Input history is capped so hours-long sessions do not grow it without
// bound; consecutive duplicates are collapsed.
static const size_t kMaxHistory = 500;
static void push_history(const std::string& text) {
    if (!g_history.empty() && g_history.back() == text) return;
    g_history.push_back(text);
    if (g_history.size() > kMaxHistory) g_history.erase(g_history.begin());
}
static std::string g_perf = "Performance: -";
static size_t g_scroll = 0;      // rows scrolled up from the bottom of the chat
static size_t g_last_total = 0;  // total wrapped rows at the last render
static bool g_clear_screen = false;
static long long g_last_render_ms = 0; // for frame pacing

static void add_line(const std::string& text, int fg = 37, bool bold = false) {
    // Every line the UI shows also lands in the log at DEBUG (the explicit
    // WARN/ERROR paths log at their level before/afterwards).
    L_DEBUG("ui: %s", text.c_str());
    g_lines.push_back({text, fg, bold});
    g_cur_line = std::string::npos;
    g_cur_reason_line = std::string::npos;
    // Scrollback buffer: keep at most g_scrollback lines so long sessions
    // (hours of agentic work) do not grow the buffer without bound.
    if (g_scrollback > 0 && g_lines.size() > g_scrollback) {
        size_t drop = g_lines.size() - g_scrollback;
        g_lines.erase(g_lines.begin(), g_lines.begin() + (long)drop);
        if (g_cur_line != std::string::npos) {
            g_cur_line = (g_cur_line >= drop) ? g_cur_line - drop : std::string::npos;
        }
        if (g_cur_reason_line != std::string::npos) {
            g_cur_reason_line = (g_cur_reason_line >= drop)
                ? g_cur_reason_line - drop : std::string::npos;
        }
        // The view is anchored relative to the bottom; dropping lines from the
        // top shifts it, so compensate to keep what is on screen stable.
        if (g_scroll >= drop) g_scroll -= drop;
        else g_scroll = 0;
        if (g_last_total >= drop) g_last_total -= drop;
        else g_last_total = 0;
    }
}

// ---------------------------------------------------------------- context files

// CLAUDE.md and AGENTS.md in the working directory are loaded at startup and
// injected as a leading system message (like Claude Code does with CLAUDE.md).
// LLAMA_TUI_CONTEXT_FILE overrides the lookup with a single file - e.g.
// /dev/null to disable the feature. Missing or empty files are skipped
// silently; each file is capped at kMaxContextBytes.
static const size_t kMaxContextBytes = 64 * 1024;
static std::string g_context_text; // combined system-message content ("" = none)

static bool read_text_file(const std::string& path, std::string& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[8192];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    std::fclose(f);
    return true;
}

static std::string fmt_size(size_t bytes) {
    char buf[32];
    if (bytes < 1024) snprintf(buf, sizeof(buf), "%zu B", bytes);
    else if (bytes < 1024 * 1024) snprintf(buf, sizeof(buf), "%.1f KB", bytes / 1024.0);
    else snprintf(buf, sizeof(buf), "%.1f MB", bytes / (1024.0 * 1024.0));
    return buf;
}

static mj::Value make_system(const std::string& text) {
    mj::Value sys = mj::mkObj();
    sys["role"] = mj::mkStr("system");
    sys["content"] = mj::mkStr(text);
    return sys;
}

// Reads the context files, shows one local line per loaded file (never sent
// to the model) and prepends the combined content as a single system message
// (one message, so context trimming keeps it: it only preserves g_messages[0]
// when that is a system message). /clear re-inserts it from g_context_text.
// .env files for the app's own LLAMA_TUI_* configuration: KEY=VALUE lines
// (# comments, optional quotes). Loaded from ~/.config/llama-tui/.env and
// then ./.env - the project file complements/overrides the home one; real
// environment variables are never touched. Re-applied on /clear.
// Only names with the LLAMA_TUI_ prefix are taken from .env: a cloned repo
// shipping ./.env must not be able to inject LD_PRELOAD (or any other
// process-wide variable) into every child process (docker, sh, convert).
// Anything else has to go through the real environment or /set.
static void apply_env_settings(); // defined below, next to main()

static void load_dotenv_files() {
    // Names a previous .env load set (so a later file may override them,
    // while real environment variables stay untouched).
    static std::vector<std::string> dotenv_names;
    std::vector<std::string> files;
    const char* home = std::getenv("HOME");
    if (home && *home) {
        files.push_back(std::string(home) + "/.config/llama-tui/.env");
    }
    files.push_back(".env");
    for (const auto& f : files) {
        FILE* fp = fopen(f.c_str(), "r");
        if (!fp) continue;
        int count = 0;
        char line[8192];
        while (fgets(line, sizeof line, fp)) {
            std::string s = line;
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            size_t b = s.find_first_not_of(" \t");
            if (b == std::string::npos || s[b] == '#') continue;
            size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            std::string name = s.substr(0, eq);
            size_t nb = name.find_first_not_of(" \t");
            name = (nb == std::string::npos) ? std::string() : name.substr(nb);
            size_t ne = name.find_last_not_of(" \t");
            if (ne != std::string::npos) name = name.substr(0, ne + 1);
            if (name.empty()) continue;
            if (name.compare(0, 10, "LLAMA_TUI_") != 0) continue; // prefix only
            std::string value = s.substr(eq + 1);
            size_t vb = value.find_first_not_of(" \t");
            value = (vb == std::string::npos) ? std::string() : value.substr(vb);
            size_t ve = value.find_last_not_of(" \t");
            if (ve != std::string::npos) value = value.substr(0, ve + 1);
            // strip one layer of matching quotes
            if (value.size() >= 2 &&
                ((value.front() == '"' && value.back() == '"') ||
                 (value.front() == '\'' && value.back() == '\''))) {
                value = value.substr(1, value.size() - 2);
            }
            bool from_dotenv = false;
            for (const auto& n : dotenv_names) {
                if (n == name) { from_dotenv = true; break; }
            }
            if (getenv(name.c_str()) != nullptr && !from_dotenv) continue; // real env wins
            env_set(name, value); // T17: serialized against the worker's getenv
            if (!from_dotenv) dotenv_names.push_back(name);
            count++;
        }
        fclose(fp);
        if (count > 0) {
            push_line("Loaded .env from " + f + " (" + std::to_string(count) +
                      " var(s))", 90);
        }
    }
}

static void load_context_files() {
    std::vector<std::string> files;
    if (const char* cf = std::getenv("LLAMA_TUI_CONTEXT_FILE")) {
        files.push_back(cf);
    } else {
        files = {"CLAUDE.md", "AGENTS.md"};
    }
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) cwd[0] = '\0';
    std::string combined;
    for (const std::string& name : files) {
        std::string text;
        if (!read_text_file(name, text)) continue;
        if (text.find_first_not_of(" \t\r\n") == std::string::npos) continue; // empty
        std::string shown = fmt_size(text.size());
        if (text.size() > kMaxContextBytes) {
            text = utf8_truncate(text, kMaxContextBytes); // never split a codepoint
            text += "\n[... truncated ...]";
            shown += " truncated";
        }
        if (!combined.empty()) combined += "\n\n";
        combined += "# " + name + "\n\n" + text;
        std::string path = (name[0] == '/') ? name : (std::string(cwd) + "/" + name);
        add_line("Loaded " + name + " (" + shown + ") from " + path, 90);
    }
    if (combined.empty()) return;
    g_context_text = combined;
    std::lock_guard<std::mutex> l(g_msg_mtx);
    g_messages.insert(g_messages.begin(), make_system(g_context_text));
}

// ---------------------------------------------------------------- images
//
// Two faces of the same feature (a vision model needs an mmproj on the
// server; the OpenAI API carries images as image_url data URLs):
//   - /img [filter]  (user): attaches image files to the next message.
//     Without a path it opens a selector over the image files in the CWD.
//   - read_image     (model): a client-injected tool, answered locally in
//     call_tool with a multimodal tool result (text + image_url parts).

static const char* kImageExts[] = {".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp"};

static std::string to_lower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

static bool has_image_ext(const std::string& path) {
    std::string lower = to_lower(path);
    for (const char* ext : kImageExts) {
        size_t n = std::strlen(ext);
        if (lower.size() >= n && lower.compare(lower.size() - n, n, ext) == 0) return true;
    }
    return false;
}

static const size_t kMaxImageBytes = 16u * 1024 * 1024;

// Format by magic bytes (the extension only opens the selector filter).
static std::string image_mime_bytes(const std::string& d) {
    if (d.size() >= 3 && (unsigned char)d[0] == 0xFF && (unsigned char)d[1] == 0xD8) return "image/jpeg";
    if (d.size() >= 8 && !memcmp(d.data(), "\x89PNG\r\n\x1a\n", 8)) return "image/png";
    if (d.size() >= 4 && !memcmp(d.data(), "GIF8", 4)) return "image/gif";
    if (d.size() >= 12 && !memcmp(d.data(), "RIFF", 4) && !memcmp(d.data() + 8, "WEBP", 4)) return "image/webp";
    if (d.size() >= 2 && d[0] == 'B' && d[1] == 'M') return "image/bmp";
    return "";
}

static std::string sh_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) { if (c == '\'') out += "'\\''"; else out += c; }
    return out + "'";
}

// Same cap as the llama.cpp web UI (image.constants.ts: MAX_MEGAPIXELS 4):
// big images make the server's vision encoder crawl and the request huge.
static const size_t kMaxImagePixels = 4u * 1000 * 1000;

static std::string img_ext_for(const std::string& mime) {
    if (mime == "image/png") return ".png";
    if (mime == "image/gif") return ".gif";
    if (mime == "image/webp") return ".webp";
    if (mime == "image/bmp") return ".bmp";
    return ".jpg";
}

// Image dimensions via ImageMagick (fallback: identify). False when unknown.
static bool img_dims(const std::string& path, long& w, long& h) {
    std::string qi = sh_quote(path);
    for (const char* tool : {"magick identify", "identify"}) {
        std::string cmd = std::string(tool) + " -format '%w %h' " + qi + " 2>/dev/null";
        FILE* f = popen(cmd.c_str(), "r");
        if (!f) continue;
        int ok = (fscanf(f, "%ld %ld", &w, &h) == 2);
        pclose(f);
        if (ok) return true;
    }
    return false;
}

// stb_image (llama-server's decoder) reads png/jpeg/bmp but not gif/webp:
// those become png. Anything larger than the megapixel cap is downscaled
// (keeping its format). External tools, first one that works wins.
static bool img_transcode(const std::string& in_path, const std::string& mime,
                          std::string& out_mime, std::string& out_data) {
    char tmpl[] = "/tmp/llama-tui-img-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return false;
    close(fd);
    // mkstemp needs the X's at the end, so the extension is appended:
    // ImageMagick picks the encoder from it (and "png:" forces it anyway).
    bool to_png = (mime == "image/gif" || mime == "image/webp");
    out_mime = to_png ? "image/png" : mime;
    std::string out = std::string(tmpl) + img_ext_for(out_mime);
    std::string qi = sh_quote(in_path), qo = sh_quote(out);
    std::string enc = to_png ? "png:" : "";
    std::vector<std::string> cmds;
    if (to_png && mime == "image/webp") cmds.push_back("dwebp -resize 2000 2000 " + qi + " -o " + qo);
    cmds.push_back("magick " + qi + " -resize '2000x2000>' " + enc + qo);
    cmds.push_back("convert " + qi + " -resize '2000x2000>' " + enc + qo);
    cmds.push_back("ffmpeg -y -i " + qi +
                   " -vf scale=2000:2000:force_original_aspect_ratio=decrease " + qo);
    for (const auto& c : cmds) {
        // read_text_file appends, and out_data arrives holding the ORIGINAL
        // file bytes - clear it first or the result is old + new concatenated.
        out_data.clear();
        if (system((c + " >/dev/null 2>&1").c_str()) == 0 &&
            read_text_file(out, out_data) && !out_data.empty()) {
            unlink(tmpl); unlink(out.c_str());
            return true;
        }
    }
    unlink(tmpl); unlink(out.c_str());
    return false;
}

// Load an image file into stb-decodable bytes: png/jpeg/bmp pass through,
// gif/webp are converted to png. Returns false with a reason in err.
static bool img_load(const std::string& path, std::string& mime, std::string& data, std::string& err) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) { err = "not a file"; return false; }
    if (!has_image_ext(path)) {
        err = "not an image file (" + std::string(kImageExts[0]) + " ... )";
        return false;
    }
    if ((size_t)st.st_size > kMaxImageBytes) {
        err = "image too large (" + fmt_size((size_t)st.st_size) + " > " +
              fmt_size(kMaxImageBytes) + ")";
        return false;
    }
    if (!read_text_file(path, data) || data.empty()) { err = "cannot read"; return false; }
    mime = image_mime_bytes(data);
    if (mime.empty()) { err = "unsupported image format"; return false; }
    // gif/webp: not decodable by the server. Anything huge: downscale like
    // the llama.cpp web UI does, so the vision encoder stays fast.
    long w = 0, h = 0;
    bool big = img_dims(path, w, h) && (size_t)(w * h) > kMaxImagePixels;
    if (mime == "image/gif" || mime == "image/webp" || big) {
        std::string out_mime;
        if (!img_transcode(path, mime, out_mime, data)) {
            err = "llama-server needs png/jpeg/bmp (or a smaller image) and no "
                  "converter found (install dwebp, ImageMagick or ffmpeg)";
            return false;
        }
        mime = out_mime;
    }
    return true;
}

static std::string base64_encode(const std::string& in) {
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    while (i + 3 <= in.size()) {
        unsigned v = ((unsigned char)in[i] << 16) | ((unsigned char)in[i + 1] << 8) | (unsigned char)in[i + 2];
        out += {T[(v >> 18) & 63], T[(v >> 12) & 63], T[(v >> 6) & 63], T[v & 63]};
        i += 3;
    }
    if (i + 1 == in.size()) {
        unsigned v = (unsigned char)in[i] << 16;
        out += {T[(v >> 18) & 63], T[(v >> 12) & 63], '=', '='};
    } else if (i + 2 == in.size()) {
        unsigned v = ((unsigned char)in[i] << 16) | ((unsigned char)in[i + 1] << 8);
        out += {T[(v >> 18) & 63], T[(v >> 12) & 63], T[(v >> 6) & 63], '='};
    }
    return out;
}

// An image_url part as the OpenAI API expects it (data URL).
static mj::Value image_url_part(const std::string& data_url) {
    mj::Value iu = mj::mkObj();
    iu["url"] = mj::mkStr(data_url);
    mj::Value part = mj::mkObj();
    part["type"] = mj::mkStr("image_url");
    part["image_url"] = iu;
    return part;
}

// Images attached via /img: sent with the next user message as image_url
// parts. Only touched by the UI thread (selector, submit, /clear).
struct PendingImage { std::string name; std::string data_url; };
static std::vector<PendingImage> g_pending_images;
// Hard cap on the images riding along with one message.
static const size_t kMaxPendingImages = 8;

// Read an image file and attach it to the next message. Returns false (and
// says why) when the path is not a readable image within the size cap.
static bool img_attach(const std::string& path) {
    if (g_pending_images.size() >= kMaxPendingImages) {
        add_line("Image limit: " + std::to_string(kMaxPendingImages) +
                 " per message (/img clear drops them).", 33);
        return false;
    }
    std::string mime, data, err;
    if (!img_load(path, mime, data, err)) {
        add_line(err + ": " + path, 31);
        return false;
    }
    std::string data_url = "data:" + mime + ";base64," + base64_encode(data);
    long cap_kb = g_image_kb.load();
    if (cap_kb > 0 && (long)data_url.size() > cap_kb * 1024) {
        add_line("Image too large: " + std::to_string(data_url.size() / 1024) +
                 " KB > " + std::to_string(cap_kb) + " KB cap (IMAGE_KB): " + path, 31);
        return false;
    }
    g_pending_images.push_back({path, data_url});
    add_line("Attached " + path + " (" + fmt_size(data.size()) + ") - sent with your next message. "
             "(/img clear drops it, /img again adds more).", 32);
    return true;
}

// The /img selector: a directory browser. Shows the subdirectories and the
// image files of the current directory (optionally filtered by a
// case-insensitive substring); ENTER/RIGHT descends into a directory,
// ENTER attaches an image, BACKSPACE/LEFT goes up, ESC/CTRL+C cancels.
// UI-thread only.
struct ImgEntry { std::string name; bool dir; };
struct ImgSelector {
    bool active = false;
    std::string dir = ".";      // directory being browsed
    std::vector<ImgEntry> entries;
    size_t idx = 0;
    size_t block_start = 0;     // g_lines index of the header line; list follows
    size_t block_lines = 0;     // list lines currently occupied (without header)
};
static ImgSelector g_img_sel;

// Directory listing: subdirectories first (marked with a trailing /), then
// image files, each group sorted case-insensitively by name.
static std::vector<ImgEntry> img_list_dir(const std::string& dir, const std::string& filter) {
    std::vector<ImgEntry> out;
    std::string lower_f = to_lower(filter);
    // ".." entry to go up one level; kept at the top of the list, never
    // filtered out (it is navigation, not a match candidate).
    if (!dir.empty() && dir != ".") out.push_back({"..", true});
    if (DIR* d = opendir(dir.c_str())) {
        struct dirent* de;
        while ((de = readdir(d)) != nullptr) {
            std::string name = de->d_name;
            if (name == "." || name == "..") continue;
            std::string full = (dir == "." ? "" : dir + "/") + name;
            struct stat st;
            bool is_dir = (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
            if (!is_dir && !has_image_ext(name)) continue;
            if (!lower_f.empty() && to_lower(name).find(lower_f) == std::string::npos) continue;
            out.push_back({name, is_dir});
        }
        closedir(d);
    }
    std::stable_sort(out.begin(), out.end(), [](const ImgEntry& a, const ImgEntry& b) {
        if (a.dir != b.dir) return a.dir > b.dir;
        return to_lower(a.name) < to_lower(b.name);
    });
    if (!out.empty() && out[0].name == "..") {
        ImgEntry up = out.front();
        out.erase(out.begin());
        out.insert(out.begin(), up); // keep ".." at the very top
    }
    return out;
}

// Full path of the entry under the cursor ("" dir prefix = CWD-relative).
static std::string img_sel_entry_path(const ImgEntry& e) {
    return (g_img_sel.dir == "." ? "" : g_img_sel.dir + "/") + e.name;
}

// Rewrite the whole selector block in place (header + list). Called after
// every navigation, when the list length may change; leftover lines from a
// longer previous list are blanked.
static void img_selector_render() {
    size_t li = g_img_sel.block_start;
    if (li < g_lines.size()) {
        g_lines[li] = Line{"Select an image in " + g_img_sel.dir +
                           " (UP/DOWN move · ENTER open/attach · BACKSPACE/LEFT up · ESC cancel):",
                           33, true};
    }
    for (size_t i = 0; i < g_img_sel.entries.size(); i++) {
        li = g_img_sel.block_start + 1 + i;
        while (g_lines.size() <= li) g_lines.push_back(Line{"", 37, false});
        bool cur = (i == g_img_sel.idx);
        bool dir = g_img_sel.entries[i].dir;
        bool up = (g_img_sel.entries[i].name == "..");
        g_lines[li] = Line{std::string(cur ? "  > " : "    ") + g_img_sel.entries[i].name +
                             (dir && !up ? "/" : ""),
                           cur ? 36 : (dir ? 34 : 37), cur};
    }
    for (size_t l = g_img_sel.block_start + 1 + g_img_sel.entries.size();
         l < g_img_sel.block_start + 1 + g_img_sel.block_lines && l < g_lines.size(); l++) {
        g_lines[l] = Line{"", 37, false};
    }
    g_img_sel.block_lines = g_img_sel.entries.size();
}

static void img_selector_cancel() {
    g_img_sel.active = false;
    add_line("Image selection cancelled.", 33);
}

// Reload the entry list of the current directory (filter only applies to the
// initial listing, not to navigation).
static void img_selector_reload(const std::string& filter) {
    g_img_sel.entries = img_list_dir(g_img_sel.dir, filter);
    g_img_sel.idx = 0;
    img_selector_render();
}

// Enter a subdirectory (".." goes up).
static void img_selector_up_dir();
static void img_selector_down_dir() {
    if (g_img_sel.entries.empty()) return;
    const ImgEntry& e = g_img_sel.entries[g_img_sel.idx];
    if (!e.dir) return;
    if (e.name == "..") { img_selector_up_dir(); return; }
    g_img_sel.dir = (g_img_sel.dir == "." ? "" : g_img_sel.dir + "/") + e.name;
    img_selector_reload("");
}

// Go up one directory (no-op at ".").
static void img_selector_up_dir() {
    if (g_img_sel.dir == "." || g_img_sel.dir.empty()) return;
    size_t slash = g_img_sel.dir.find_last_of('/');
    g_img_sel.dir = (slash == std::string::npos) ? "." : g_img_sel.dir.substr(0, slash);
    img_selector_reload("");
}

// Open the browser at dir: reserve its block (header + one line per entry)
// at the TAIL of the buffer, then render into it. block_start must point at
// the tail - rendering into g_lines[0] overwrites the oldest messages and
// hides the selector (above the viewport) in long sessions.
static void img_selector_open(const std::string& dir, const std::string& filter) {
    g_img_sel = ImgSelector();
    g_img_sel.dir = dir;
    g_img_sel.entries = img_list_dir(dir, filter);
    g_img_sel.active = !g_img_sel.entries.empty();
    if (!g_img_sel.active) return;
    g_img_sel.block_start = g_lines.size();
    add_line("", 33, true); // header placeholder; render fills the text
    for (size_t i = 0; i < g_img_sel.entries.size(); i++) add_line("", 37);
    img_selector_render();
}

static void img_selector_show(const std::string& filter) {
    img_selector_open(".", filter);
    if (!g_img_sel.active) {
        add_line(filter.empty() ? "No images in the current directory."
                                : "No images matching '" + filter + "' in the current directory.", 33);
    }
}

// Key handling while the selector is up: arrows move, ENTER opens a directory
// or attaches an image, BACKSPACE/LEFT goes up, ESC/CTRL+C cancel; the rest
// is ignored.
static void img_selector_keys(const std::string& data) {
    for (size_t i = 0; i < data.size() && g_img_sel.active; i++) {
        char c = data[i];
        if (c == 27) {
            if (i + 2 < data.size() && data[i + 1] == '[') {
                char k = data[i + 2];
                if (k == 'A' && g_img_sel.idx > 0) {
                    g_img_sel.idx--;
                    img_selector_render();
                } else if (k == 'B' && g_img_sel.idx + 1 < g_img_sel.entries.size()) {
                    g_img_sel.idx++;
                    img_selector_render();
                } else if (k == 'C') { // RIGHT: descend into a directory
                    img_selector_down_dir();
                } else if (k == 'D') { // LEFT: go up
                    img_selector_up_dir();
                }
                i += 2;
            } else {
                img_selector_cancel(); // lone ESC
            }
            continue;
        }
        if (c == 3) { img_selector_cancel(); continue; }
        if (c == 13 || c == 10) {
            if (g_img_sel.entries.empty()) break;
            const ImgEntry& e = g_img_sel.entries[g_img_sel.idx];
            if (e.dir) { img_selector_down_dir(); continue; }
            std::string f = img_sel_entry_path(e);
            g_img_sel.active = false;
            img_attach(f);
            continue;
        }
        if (c == 8 || c == 127) { img_selector_up_dir(); continue; } // BACKSPACE
        // other bytes: ignored
    }
}

// The read_image tool definition (OpenAI format), injected into the tool
// list the client sends with every request. The call is answered client-side
// in call_tool; the image comes back as an image_url part of the tool result.
static mj::Value make_read_image_tool() {
    mj::Value fn = mj::mkObj();
    fn["name"] = mj::mkStr("read_image");
    fn["description"] = mj::mkStr(
        "Load an image file from the working directory and attach it to the "
        "conversation so you can see it (vision models only). Give the path "
        "relative to the working directory; png, jpg, jpeg, gif, webp and bmp "
        "are supported. The image is returned with the tool result.");
    mj::Value schema = mj::mkObj();
    schema["type"] = mj::mkStr("object");
    mj::Value props = mj::mkObj();
    mj::Value p = mj::mkObj();
    p["type"] = mj::mkStr("string");
    p["description"] = mj::mkStr("Path of the image file, relative to the working directory.");
    props["path"] = p;
    schema["properties"] = props;
    mj::Value req = mj::mkArr();
    req.push(mj::mkStr("path"));
    schema["required"] = req;
    fn["parameters"] = schema;
    mj::Value t = mj::mkObj();
    t["type"] = mj::mkStr("function");
    t["function"] = fn;
    return t;
}

// SEP-2640 skills over MCP: the client-injected loading tools. skills_list
// merges the local .claude/skills with the skills/list entries of every MCP
// server that declares the extension; skills_read loads one skill (local by
// name, MCP by server+uri); skill_exec fetches a supporting file (a script)
// via resources/read and runs it in the LLAMA_TUI_MCP_DOCKER container.
static mj::Value make_skills_list_tool() {
    mj::Value fn = mj::mkObj();
    fn["name"] = mj::mkStr("skills_list");
    fn["description"] = mj::mkStr(
        "List the available skills (local .claude/skills plus the skills of "
        "the MCP servers that serve them). Each entry shows name, description "
        "and - for MCP skills - the server and the SKILL.md uri to load.");
    mj::Value schema = mj::mkObj();
    schema["type"] = mj::mkStr("object");
    schema["properties"] = mj::mkObj();
    fn["parameters"] = schema;
    mj::Value t = mj::mkObj();
    t["type"] = mj::mkStr("function");
    t["function"] = fn;
    return t;
}

static mj::Value make_skills_read_tool() {
    mj::Value fn = mj::mkObj();
    fn["name"] = mj::mkStr("skills_read");
    fn["description"] = mj::mkStr(
        "Load a skill's SKILL.md into context. Local skills: give \"name\". "
        "MCP skills (SEP-2640): give \"server\" and \"uri\" (the SKILL.md uri "
        "from skills_list) - or \"server\" and \"name\" to resolve the uri.");
    mj::Value schema = mj::mkObj();
    schema["type"] = mj::mkStr("object");
    mj::Value props = mj::mkObj();
    mj::Value p1 = mj::mkObj();
    p1["type"] = mj::mkStr("string");
    p1["description"] = mj::mkStr("Skill name (local skills). Optional when server+uri are given.");
    props["name"] = p1;
    mj::Value p2 = mj::mkObj();
    p2["type"] = mj::mkStr("string");
    p2["description"] = mj::mkStr("MCP server name (from skills_list) for MCP skills.");
    props["server"] = p2;
    mj::Value p3 = mj::mkObj();
    p3["type"] = mj::mkStr("string");
    p3["description"] = mj::mkStr("Resource uri of the SKILL.md (MCP skills). Alternative to server+name.");
    props["uri"] = p3;
    schema["properties"] = props;
    fn["parameters"] = schema;
    mj::Value t = mj::mkObj();
    t["type"] = mj::mkStr("function");
    t["function"] = fn;
    return t;
}

static mj::Value make_skill_exec_tool() {
    mj::Value fn = mj::mkObj();
    fn["name"] = mj::mkStr("skill_exec");
    fn["description"] = mj::mkStr(
        "Fetch a file of an MCP-served skill (SEP-2640 resources/read, e.g. a "
        "script under scripts/) and run it inside the LLAMA_TUI_MCP_DOCKER "
        "container with sh; the script is fed via stdin, \"args\" become $@.");
    mj::Value schema = mj::mkObj();
    schema["type"] = mj::mkStr("object");
    mj::Value props = mj::mkObj();
    mj::Value p1 = mj::mkObj();
    p1["type"] = mj::mkStr("string");
    p1["description"] = mj::mkStr("MCP server name serving the skill.");
    props["server"] = p1;
    mj::Value p2 = mj::mkObj();
    p2["type"] = mj::mkStr("string");
    p2["description"] = mj::mkStr("Resource uri of the file, e.g. skill://hello/scripts/hello.sh.");
    props["uri"] = p2;
    mj::Value p3 = mj::mkObj();
    p3["type"] = mj::mkStr("array");
    mj::Value p3s = mj::mkObj();
    p3s["type"] = mj::mkStr("string");
    p3["items"] = p3s;
    p3["description"] = mj::mkStr("Arguments passed to the script as $1, $2, ...");
    props["args"] = p3;
    schema["properties"] = props;
    mj::Value req = mj::mkArr();
    req.push(mj::mkStr("server"));
    req.push(mj::mkStr("uri"));
    schema["required"] = req;
    fn["parameters"] = schema;
    mj::Value t = mj::mkObj();
    t["type"] = mj::mkStr("function");
    t["function"] = fn;
    return t;
}

// One skill of an MCP server's skills/list: identity is server + uri, never
// the name (names collide across origins).
struct McpSkill {
    std::string server, uri, name, description;
    std::vector<std::string> files; // the entry's resources (scripts, refs, ...)
};

// The registry: metadata only (frontmatter from skills/list, no file fetches
// - per SEP-2640 the host reads files only when a skill is loaded).
static std::vector<McpSkill> mcp_skills_registry() {
    std::vector<McpSkill> out;
    mcp::Config cfg = mcp_config();
    for (const auto& s : cfg.servers) {
        bool dir_read = false;
        std::string err;
        if (!mcp::skills_extension(s, g_tool_timeout.load(), dir_read, err)) continue;
        mj::Value arr = mcp::list_skills(s, g_tool_timeout.load(), err);
        if (!err.empty() || !arr.is_array()) continue;
        for (const auto& e : arr.arr) {
            if (!e.is_object()) continue;
            McpSkill k;
            k.server = s.name;
            k.uri = e.find("uri") ? e.find("uri")->as_string() : "";
            if (const mj::Value* fm = e.find("frontmatter")) {
                k.name = fm->find("name") ? fm->find("name")->as_string() : "";
                k.description = fm->find("description") ? fm->find("description")->as_string() : "";
            }
            if (k.name.empty()) {
                // fall back to the skill path: the name is the segment before
                // the trailing file ("skill://acme/billing/refunds/SKILL.md"
                // -> "refunds")
                std::string path = k.uri;
                size_t scheme = path.find("://");
                if (scheme != std::string::npos) path = path.substr(scheme + 3);
                size_t last = path.rfind('/');
                if (last != std::string::npos) path = path.substr(0, last);
                size_t prev = path.rfind('/');
                k.name = prev == std::string::npos ? path : path.substr(prev + 1);
            }
            // the entry's resources (SEP-2640 skills/list): the files the
            // model can load/run without a directory/read round trip
            if (const mj::Value* res = e.find("resources")) {
                if (res->is_array()) {
                    for (const auto& r : res->arr) {
                        if (const mj::Value* ru = r.find("uri")) {
                            if (ru->is_string()) k.files.push_back(ru->str);
                        }
                    }
                }
            }
            out.push_back(k);
        }
    }
    return out;
}

// The configured MCP server by name, or false.
static bool mcp_server_by_name(const std::string& name, mcp::Server& out) {
    mcp::Config cfg = mcp_config();
    const mcp::Server* s = mcp::find_server(cfg, name);
    if (!s) return false;
    out = *s;
    return true;
}

// resources/read on an MCP server: the concatenated text of result.contents.
static std::string mcp_resource_read(const mcp::Server& s, const std::string& uri,
                                     std::string& err) {
    mj::Value p = mj::mkObj();
    p["uri"] = mj::mkStr(uri);
    mj::Value r = mcp::rpc_method(s, "resources/read", p, g_tool_timeout.load(), err);
    if (!err.empty()) return "";
    const mj::Value* contents = r.find("contents");
    if (!contents || !contents->is_array()) {
        err = "resources/read returned no contents array";
        return "";
    }
    std::string out;
    for (const auto& c : contents->arr) {
        if (const mj::Value* t = c.find("text")) {
            if (t->is_string()) out += t->str;
        }
    }
    return out;
}

static bool tools_have_name(const std::vector<mj::Value>& tools, const std::string& name) {
    for (const auto& t : tools) {
        if (const mj::Value* fn = t.find("function")) {
            if (fn->find("name") && fn->find("name")->as_string() == name) return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------- MCP (mcp.json)

// Load the MCP config from all sources (user home, project directory,
// LLAMA_TUI_MCP_CONFIG - later ones complement/override, see mcp.hpp) and
// announce it. Runs on the main thread before the first connect, and on the
// aux thread for /mcp reload (and /clear).
static void append_mcp_tools(std::vector<mj::Value>& defs); // defined below

static void load_mcp_config(bool announce) {
    const char* env = std::getenv("LLAMA_TUI_MCP_CONFIG");
    mcp::Config cfg = mcp::load_config(env ? env : "");
    mcp::clear_skills_cache(); // capability declarations belong to the old config
    L_INFO("mcp: %zu server(s) from %s", cfg.servers.size(), cfg.path.c_str());
    for (const auto& w : cfg.warnings) L_WARN("mcp: %s", w.c_str());
    {
        std::lock_guard<std::mutex> l(g_mcp_mtx);
        g_mcp = cfg;
        g_mcp_route.clear(); // T15: rebuilt with the tool list below
    }
    // T14: rebuild the tool list the model sees. Before, g_tools kept the
    // MCP tools of the old config until /connect: removed servers stayed
    // visible to the model, new ones invisible.
    if (g_connected.load()) {
        std::vector<mj::Value> tools;
        {
            std::lock_guard<std::mutex> l(g_state_mtx);
            tools = g_base_tools;
        }
        append_mcp_tools(tools);
        std::lock_guard<std::mutex> l(g_state_mtx);
        g_tools = tools;
    }
    if (!announce) return;
    if (!cfg.error.empty()) {
        push_line("MCP: " + cfg.error, 31);
    }
    if (cfg.path.empty()) {
        // no config file found: silent, MCP is optional
    } else if (cfg.servers.empty()) {
        push_line("MCP: no servers in " + cfg.path, 90);
    } else {
        push_line("MCP: " + std::to_string(cfg.servers.size()) +
                  " server(s) from " + cfg.path, 32);
    }
    // Servers defined in several config files: the later file won.
    for (const auto& w : cfg.warnings) push_line("MCP: " + w, 33);
}

// Tool names the server's /tools provides; the client's own built-ins must
// not shadow them (they would run via docker exec instead of POST /tools).
// T17: written by the aux thread (fetch), read by the chat worker (dispatch)
// - protect with a mutex.
static std::mutex g_stn_mtx;
static std::vector<std::string> g_server_tool_names;

static bool server_provides_tool(const std::string& name);

// Append the tools of all configured MCP servers to a list of OpenAI tool
// definitions (named "<server>_<tool>", like llama.cpp's MCP tools).
static void append_mcp_tools(std::vector<mj::Value>& defs) {
    mcp::Config cfg = mcp_config();
    std::map<std::string, std::string> route;
    if (!cfg.servers.empty()) {
        std::vector<std::string> errors;
        auto ts = mcp::all_tool_definitions(cfg, g_tool_timeout.load(), errors, &route);
        for (const auto& e : errors) {
            L_WARN("MCP: %s", e.c_str());
            push_line("MCP: " + e, 33);
        }
        // Collision check (T15): a prefixed MCP tool name that matches a
        // client built-in or a server /tools entry is rejected - the built-in
        // would win the dispatch anyway, so keeping it would only confuse.
        for (auto& d : ts) {
            const mj::Value* fn = d.find("function");
            std::string pname =
                (fn && fn->find("name")) ? fn->find("name")->as_string() : "";
            if (pname.empty()) continue;
            bool collides = false;
            for (const char* n : builtin_tools::names()) {
                if (pname == n) { collides = true; break; }
            }
            if (!collides && server_provides_tool(pname)) collides = true;
            if (collides) {
                push_line("MCP: tool '" + pname +
                              "' collides with a built-in/server tool - rejected",
                          33);
                route.erase(pname);
                continue;
            }
            defs.push_back(d);
        }
    }
    {
        std::lock_guard<std::mutex> l(g_mcp_mtx);
        g_mcp_route = std::move(route);
    }
}

// The configured MCP server a tool call belongs to (exact map from the tool
// list build, T15), or false for built-in / llama.cpp-server tools.
static bool mcp_server_for_tool(const std::string& tool, mcp::Server& out) {
    std::string srv_name;
    {
        std::lock_guard<std::mutex> l(g_mcp_mtx);
        auto it = g_mcp_route.find(tool);
        if (it == g_mcp_route.end()) return false;
        srv_name = it->second;
    }
    mcp::Config cfg = mcp_config();
    for (const auto& s : cfg.servers) {
        if (s.name == srv_name) {
            out = s;
            return true;
        }
    }
    return false;
}

// Interactive tool-call prompt (/tools <server> <tool>): the UI thread asks
// for one value per tool parameter, then executes the tool via POST /tools.
// Only touched by the UI thread (apply_event / submit / handle_keys); an aux
// job hands the parameter schema over via a "tool_prompt" event.
struct ToolPrompt {
    bool active = false;
    std::string server, tool;
    std::vector<std::string> names, types, descs;
    std::vector<bool> required;
    mj::Value params = mj::mkObj(); // collected values, keyed by parameter name
    size_t idx = 0;                 // parameter currently being asked for
};
static ToolPrompt g_tool_prompt;

// Show the question line for the parameter the user is asked for next.
static void push_tool_prompt_line() {
    const ToolPrompt& tp = g_tool_prompt;
    if (tp.idx >= tp.names.size()) return;
    std::string line = "  " + tp.names[tp.idx] + " (" + tp.types[tp.idx] +
        (tp.required[tp.idx] ? ", required" : ", optional") + ")";
    if (!tp.descs[tp.idx].empty()) line += ": " + tp.descs[tp.idx];
    add_line(line, 36);
}

// ---------------------------------------------------------------- Terminal

struct TermiosGuard {
    termios orig;
    bool ok = false;
    TermiosGuard() {
        if (tcgetattr(STDIN_FILENO, &orig) == 0) {
            ok = true;
            termios t = orig;
            t.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
            t.c_iflag &= ~(IXON | ICRNL | INLCR);
            t.c_oflag &= ~OPOST; // we write \r\n explicitly; no ONLCR double CR
            t.c_cc[VMIN] = 0;
            t.c_cc[VTIME] = 0;
            tcsetattr(STDIN_FILENO, TCSANOW, &t);
        }
    }
    void restore() {
        if (ok) {
            tcsetattr(STDIN_FILENO, TCSANOW, &orig);
            ok = false;
        }
    }
    ~TermiosGuard() { restore(); }
};

static void on_signal(int) {
    g_running = 0;
}

static void on_winch(int) {
    g_resized = 1;
}

static void get_size(int& w, int& h) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        w = ws.ws_col;
        h = ws.ws_row;
    } else {
        w = 80;
        h = 24;
    }
}

struct Row {
    std::string text;
    int fg = 37;
    bool bold = false;
    bool dim = false;
    bool rev = false;
};

static std::string style_row(const Row& r, size_t w) {
    std::string t = pad_width(trunc_width(sanitize(r.text), w), w);
    std::string out;
    if (r.rev) out += "\x1b[7m";
    else if (r.dim) out += "\x1b[2m";
    else out += "\x1b[" + std::to_string(r.fg) + "m";
    if (r.bold) out += "\x1b[1m";
    out += t;
    out += "\x1b[0m";
    return out;
}

// Input line as shown on screen: a newline (multi-line paste) is drawn as a pilcrow.
static std::string input_display(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\n') out += "\xC2\xB6";
        else out += c;
    }
    return out;
}

// Styled rows of the last frame, for diff rendering. Rewriting rows the
// user has selected makes the terminal drop the selection, so render() only
// emits rows whose content actually changed since the previous frame.
static std::vector<std::string> g_prev_frame;

static void render() {
    int w, h;
    get_size(w, h);
    if (h < 6) h = 6;
    if (w < 10) w = 10;

    std::vector<Row> rows;
    rows.reserve((size_t)h);

    // top status bar (compact: short model name, no duplicates)
    std::string model;
    size_t ntools;
    {
        std::lock_guard<std::mutex> l(g_state_mtx);
        model = g_model_short;
        ntools = g_tools.size();
    }
    std::string top = " llama-tui · " + (model.empty() ? std::string("-") : model) +
    " · " + std::to_string(ntools) + " tools";
    rows.push_back({top, 37, false, false, true});

    // chat area: exactly chat_h rows (top bar + chat + perf + input = h)
    const size_t chat_h = (size_t)(h - 3);
    size_t total = 0;
    for (auto& ln : g_lines) {
        if (ln.wrapped_w != w || ln.wrapped_len != ln.text.size()) {
            ln.wrapped = wrap_text(sanitize(ln.text), (size_t)w);
            ln.wrapped_w = w;
            ln.wrapped_len = ln.text.size();
        }
        total += ln.wrapped.size();
    }
    // keep the view anchored while scrolled up and new text arrives
    if (g_scroll > 0 && total > g_last_total) g_scroll += total - g_last_total;
    g_last_total = total;
    const size_t max_scroll = total > chat_h ? total - chat_h : 0;
    if (g_scroll > max_scroll) g_scroll = max_scroll;

    const size_t last = total - g_scroll;                    // exclusive
    const size_t first = last > chat_h ? last - chat_h : 0;  // inclusive
    std::vector<Row> vis;
    vis.reserve(chat_h);
    size_t idx = 0;
    for (const auto& ln : g_lines) {
        size_t n = ln.wrapped.size();
        if (idx + n > first && idx < last) {
            for (size_t k = 0; k < n; k++) {
                size_t gi = idx + k;
                if (gi >= first && gi < last) vis.push_back({ln.wrapped[k], ln.fg, ln.bold});
            }
        }
        idx += n;
        if (idx >= last) break;
    }
    // When the content overflows, the first/last visible row becomes a marker.
    // (An off-by-one here would push the input line past row h, and it would
    // never be rendered.)
    if (total > chat_h && !vis.empty()) {
        if (first > 0) vis.front() = Row{"  ... (older messages above)", 90, false, true, false};
        if (g_scroll > 0) vis.back() = Row{"  ... (newer messages below)", 90, false, true, false};
    }
    for (auto& r : vis) rows.push_back(std::move(r));
    // pad so that incl. perf and input line there are exactly h rows
    while ((int)rows.size() < h - 2) {
        rows.push_back(Row{"", 37, false, false, false});
    }

    // Bottom stats line: activity indicator + performance stats.
    // Activity indicator: while the LLM is working an animated spinner shows
    // here, so it is clearly visible that something is happening - also while
    // waiting for the first token (prompt processing): the perf thread pushes
    // "tick" events every 200 ms while busy, so the spinner keeps animating.
    std::string state;
    if (g_connecting.load()) {
        state = "connecting";
    } else if (g_busy.load()) {
        static const char* kSpinner[] = {
            "\xE2\xA0\x8B", "\xE2\xA0\x99", "\xE2\xA0\xB9", "\xE2\xA0\xB8",
            "\xE2\xA0\xBC", "\xE2\xA0\xB4", "\xE2\xA0\xA6", "\xE2\xA0\xA7"};
        state = std::string(kSpinner[(size_t)((now_ms() / 120) % 8)]) + " working";
    } else if (g_aux_busy.load()) {
        state = "busy";
    } else {
        state = g_connected.load() ? "ready" : "OFFLINE";
    }
    std::string bottom = state;
    if (g_perf != "Performance: -") bottom += " · " + g_perf;
    // Per-chat stats: user/total messages, tool calls vs the round limit,
    // tokens used in this chat (reset with the history).
    size_t n_msgs = 0, n_user = 0;
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        n_msgs = g_messages.size();
        for (const auto& m : g_messages) {
            const mj::Value* r = m.find("role");
            if (r && r->is_string() && r->str == "user") n_user++;
        }
    }
    bottom += " · " + std::to_string(n_user) + "u/" +
              std::to_string(n_msgs) + "msg";
    bottom += " · " + std::to_string(g_chat_tool_calls.load()) + "/" +
              std::to_string(g_max_tool_rounds.load()) + " tools";
    {
        long long ct = g_chat_tokens.load();
        char buf[24];
        if (ct >= 100000) snprintf(buf, sizeof(buf), "%lldk", ct / 1000);
        else if (ct >= 1000) snprintf(buf, sizeof(buf), "%.1fk", ct / 1000.0);
        else snprintf(buf, sizeof(buf), "%lld", ct);
        bottom += std::string(" · ") + buf + " tok";
    }
    rows.push_back({bottom, 37, false, true, false});

    // input line: "> " + a window of the input around the cursor
    const size_t avail = (size_t)(w - 3); // text cells; leaves room for the cursor at the end
    std::string disp = input_display(g_input);
    size_t cursor_cells = cell_count(input_display(g_input.substr(0, g_input_pos)));
    size_t start = cursor_cells >= avail ? cursor_cells - avail + 1 : 0;
    rows.push_back({"> " + slice_cells(disp, start, avail), 32, false, false, false});

    // Diff render: position each row absolutely and only rewrite the rows
    // that changed. A full redraw every frame (the spinner ticks and perf
    // updates arrive several times a second) erases any mouse selection:
    // terminals clear the selection as soon as the cells under it change.
    std::vector<std::string> cur;
    cur.reserve(rows.size());
    for (size_t i = 0; i < rows.size() && (int)i < h; i++) {
        cur.push_back(style_row(rows[i], (size_t)w));
    }
    std::string out;
    if (g_clear_screen) {
        out += "\x1b[2J";
        g_clear_screen = false;
        g_prev_frame.clear();
    }
    for (size_t i = 0; i < cur.size(); i++) {
        if (i < g_prev_frame.size() && g_prev_frame[i] == cur[i]) continue;
        out += "\x1b[" + std::to_string(i + 1) + ";1H\x1b[2K" + cur[i];
    }
    // If the frame shrank (terminal got smaller), clear the leftover rows.
    if (g_prev_frame.size() > cur.size()) {
        out += "\x1b[" + std::to_string(cur.size() + 1) + ";1H\x1b[J";
    }
    g_prev_frame = std::move(cur);
    // "> " is 2 cells; cursor sits after prompt + visible input prefix
    int col = (int)(3 + (cursor_cells - start));
    if (col > w) col = w;
    out += "\x1b[" + std::to_string(h) + ";" + std::to_string(col) + "H\x1b[?25h";
    fwrite(out.data(), 1, out.size(), stdout);
    fflush(stdout);
}

// ---------------------------------------------------------------- connection

struct ServerInfo {
    std::string model, model_short, model_path, build_info;
    int n_ctx = 0;
    int total_slots = 0;
    int n_models = 0; // models offered by /v1/models (we use the first one)
    std::vector<mj::Value> tools;
};

// True when the server's /tools listed this tool name: such tools go through
// POST /tools, not the client-side docker-exec built-ins.
static bool server_provides_tool(const std::string& name) {
    std::lock_guard<std::mutex> l(g_stn_mtx);
    for (const auto& n : g_server_tool_names) {
        if (n == name) return true;
    }
    return false;
}

// Talks to the server only; touches no global state (runs on the aux thread).
static bool fetch_server_info(ServerInfo& si, std::string& err) {
    const std::string url = get_url();
    HttpResult r = http_request(url + "/props", "GET", "", auth_headers(), g_http_timeout, is_aborted, kHttpJsonBodyCap);
    if (!r.ok()) {
        err = r.error.empty() ? ("HTTP " + std::to_string(r.status)) : r.error;
        return false;
    }
    mj::Value p;
    try {
        p = mj::parse(r.body);
    } catch (...) {
        err = "Invalid JSON from /props";
        return false;
    }
    if (const mj::Value* v = p.find("model_path")) si.model_path = v->as_string();
    if (const mj::Value* v = p.find("build_info")) si.build_info = v->as_string();
    if (const mj::Value* v = p.find("total_slots")) si.total_slots = mj::clamp_i(v->as_number());
    if (const mj::Value* dgs = p.find("default_generation_settings")) {
        if (const mj::Value* nc = dgs->find("n_ctx")) si.n_ctx = mj::clamp_i(nc->as_number());
    }

    // model ID via /v1/models
    HttpResult m = http_request(url + "/v1/models", "GET", "", auth_headers(), g_http_timeout, is_aborted, kHttpJsonBodyCap);
    if (m.ok()) {
        try {
            mj::Value mv = mj::parse(m.body);
            // some servers return "data", others "models"
            const mj::Value* data = mv.find("data");
            if (!data) data = mv.find("models");
            if (data && data->is_array() && !data->arr.empty()) {
                si.n_models = (int)data->arr.size();
                const mj::Value& first = data->arr[0];
                for (const char* key : {"id", "name", "model"}) {
                    if (const mj::Value* id = first.find(key)) {
                        if (id->is_string() && !id->str.empty()) { si.model = id->str; break; }
                    }
                }
            }
        } catch (...) {}
    }
    if (si.model.empty() && !si.model_path.empty()) {
        size_t slash = si.model_path.find_last_of('/');
        si.model = (slash == std::string::npos) ? si.model_path : si.model_path.substr(slash + 1);
    }
    if (si.model.empty()) si.model = "default";
    {
        size_t slash = si.model.find_last_of('/');
        si.model_short = (slash == std::string::npos) ? si.model : si.model.substr(slash + 1);
        // drop the ".gguf" suffix for display
        const std::string suffix = ".gguf";
        if (si.model_short.size() > suffix.size() &&
            si.model_short.compare(si.model_short.size() - suffix.size(), suffix.size(), suffix) == 0) {
            si.model_short.erase(si.model_short.size() - suffix.size());
            }
    }

    // fetch tools from the server (GET /tools) and adopt them as OpenAI definitions
    bool server_has_builtin = false;
    HttpResult t = http_request(url + "/tools", "GET", "", auth_headers(), g_http_timeout, is_aborted, kHttpJsonBodyCap);
    if (t.ok()) {
        try {
            mj::Value tv = mj::parse(t.body);
            {
                std::lock_guard<std::mutex> l(g_stn_mtx); // T17
                g_server_tool_names.clear();
            }
            if (tv.is_array()) {
                for (const auto& e : tv.arr) {
                    const mj::Value* def = e.find("definition");
                    if (!def || !def->is_object()) continue;
                    si.tools.push_back(*def);
                    // Remember the tool name so call_tool can prefer POST
                    // /tools over the client's docker-exec built-ins.
                    if (const mj::Value* fn = def->find("function")) {
                        if (const mj::Value* nm = fn->find("name")) {
                            if (nm->is_string() && !nm->str.empty()) {
                                std::lock_guard<std::mutex> l(g_stn_mtx); // T17
                                g_server_tool_names.push_back(nm->str);
                            }
                        }
                    }
                    // A tool that belongs to no MCP server is a built-in of
                    // the llama-server itself.
                    bool is_mcp = false;
                    if (const mj::Value* m = e.find("mcp_server")) {
                        if (!m->as_string().empty()) is_mcp = true;
                    }
                    if (!is_mcp) {
                        if (const mj::Value* ty = e.find("type")) {
                            is_mcp = (ty->as_string() == "mcp");
                        }
                    }
                    if (!is_mcp) server_has_builtin = true;
                }
            }
        } catch (...) {}
    }
    // No built-ins from the server (no /tools endpoint, or only MCP tools):
    // llama-tui offers its own, run per call inside the docker container.
    if (!server_has_builtin) {
        for (auto& d : builtin_tools::definitions()) si.tools.push_back(d);
    }
    // The client injects read_image into every tool list (like the client-side
    // skills): it is answered locally, no server support needed.
    if (!tools_have_name(si.tools, "read_image")) si.tools.push_back(make_read_image_tool());
    // SEP-2640 skills loading tools: injected when the server offers none of
    // its own (the server's skills_list/skills_read keep priority - call_tool
    // dispatches both paths identically).
    if (!tools_have_name(si.tools, "skills_list") &&
        !tools_have_name(si.tools, "list")) si.tools.push_back(make_skills_list_tool());
    if (!tools_have_name(si.tools, "skills_read") &&
        !tools_have_name(si.tools, "read")) si.tools.push_back(make_skills_read_tool());
    if (!tools_have_name(si.tools, "skill_exec")) si.tools.push_back(make_skill_exec_tool());
    // Plus the tools of the MCP servers from mcp.json (client-side MCP).
    {
        std::lock_guard<std::mutex> l(g_state_mtx);
        g_base_tools = si.tools; // T14: snapshot for /mcp reload
    }
    append_mcp_tools(si.tools);
    return true;
}

static void connect_job(bool startup) {
    ServerInfo si;
    std::string err;
    bool ok = fetch_server_info(si, err);
    {
        std::lock_guard<std::mutex> l(g_state_mtx);
        if (ok) {
            g_model = si.model;
            g_model_short = si.model_short;
            g_tools = si.tools;
            g_n_ctx = si.n_ctx;
        } else {
            g_model.clear();
            g_model_short.clear();
            g_tools.clear();
            g_n_ctx = 0;
        }
        g_connected = ok;
    }
    g_connecting = false;
    if (ok) {
        L_INFO("connected: url=%s build=%s slots=%d n_ctx=%d tools=%zu",
               get_url().c_str(), si.build_info.c_str(), si.total_slots,
               si.n_ctx, si.tools.size());
        // model and tool count are already in the top bar -> only add the rest here
        push_line("Connected: " + get_url() +
        (!si.build_info.empty() ? (" · build " + si.build_info) : "") +
        " · " + std::to_string(si.total_slots) + " slots" +
        " · n_ctx " + std::to_string(si.n_ctx), 32);
        if (si.n_models > 1) push_line("Note: server offers " + std::to_string(si.n_models) +
            " models - using " + si.model_short, 33);
        if (startup) push_line("/help for commands · ENTER send · CTRL+C abort · /quit exit", 90);
    } else {
        L_ERROR("connection failed: %s", err.c_str());
        push_line("Connection failed: " + err, 31);
        if (startup) {
            push_line("Is llama-server running? Set the URL via LLAMA_TUI_URL, then /connect.", 90);
        }
    }
}

// ---------------------------------------------------------------- background jobs

static bool start_aux(std::function<void()> fn) {
    if (g_aux_busy.exchange(true)) return false;
    try {
        if (g_aux.joinable()) g_aux.join();
        g_aux = std::thread([fn]() {
            try { fn(); } catch (...) {}
            g_aux_busy = false;
        });
    } catch (...) {
        g_aux_busy = false;
        return false;
    }
    return true;
}

static void start_connect(bool startup) {
    if (g_busy.load()) {
        add_line("Busy - please wait for the current response.", 33);
        return;
    }
    g_connecting = true;
    if (!start_aux([startup] { connect_job(startup); })) {
        g_connecting = false;
        add_line("Another command is still running - please wait.", 33);
    }
}

// Render one tool entry: "  <name> [<type>] - <description>" with the
// description wrapped to at most two lines (hanging indent, ellipsis on cut).
static void push_tool_entry(const mj::Value& e, size_t w) {
    std::string name = e.find("tool") ? e.find("tool")->as_string() : "?";
    std::string type = e.find("type") ? e.find("type")->as_string() : "?";
    std::string desc;
    if (const mj::Value* def = e.find("definition")) {
        if (const mj::Value* fn = def->find("function")) {
            if (const mj::Value* d = fn->find("description")) desc = d->as_string();
        }
    }
    // Collapse runs of whitespace (newlines, tabs, multiple spaces)
    // into single spaces so the description wraps as one flowing text.
    std::string flat;
    flat.reserve(desc.size());
    bool space_pending = false;
    for (char c : desc) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            if (!flat.empty()) space_pending = true;
        } else {
            if (space_pending) { flat += ' '; space_pending = false; }
            flat += c;
        }
    }
    std::string prefix = "  " + name + " [" + type + "]";
    if (flat.empty()) {
        push_line(prefix, 36);
        return;
    }
    prefix += " - ";
    const size_t prefix_len = (size_t)cell_count(prefix);
    // The description fills the rest of the first line; continuation
    // lines are indented to line up under it (hanging indent).
    const size_t desc_w = (w > prefix_len + 10) ? (w - prefix_len) : 10;
    std::vector<std::string> dlines = wrap_text(flat, desc_w);
    if (dlines.size() > 2) {
        // Keep at most two lines; mark the cut with an ellipsis.
        std::string l2 = dlines[1];
        while (!l2.empty() && l2.back() == ' ') l2.pop_back();
        if (cell_count(l2) + 1 > desc_w) l2 = trunc_width(l2, desc_w - 1);
        dlines.resize(2);
        dlines[1] = l2 + "\xE2\x80\xA6"; // …
    }
    push_line(prefix + dlines[0], 36);
    if (dlines.size() > 1 && !dlines[1].empty()) {
        push_line(std::string(prefix_len, ' ') + dlines[1], 36);
    }
}

static std::string tool_count_label(size_t n) {
    return std::to_string(n) + (n == 1 ? " tool" : " tools");
}

// The skills tools, with or without the "skills_" server prefix: some MCP
// servers name them "skills_list"/"skills_read", others just "list"/"read"
// (the prefix is then already carried by the server name).
static bool is_skills_list_tool(const std::string& tool) {
    return tool == "skills_list" || tool == "list";
}
static bool is_skills_read_tool(const std::string& tool) {
    return tool == "skills_read" || tool == "read";
}

// Tool results can be large (file reads, command output). The 4 MB cap for
// status-endpoint JSON is too small here; the result is truncated to 4000
// chars for display/history anyway, so a generous transport cap is fine.
static const size_t kToolResultCap = 32u * 1024 * 1024;

// T25: read_image runs on the HOST (the only client-answered tool), so the
// model must not be able to point it at arbitrary files (/etc/shadow, ~/.ssh).
// Resolve the path against the CWD and require it to stay inside: existing
// paths go through realpath() (catches symlink escapes), not-yet-existing
// ones are normalized logically.
static bool resolve_within_cwd(const std::string& path, std::string* out) {
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) return false;
    std::string full = path;
    if (full.empty() || full[0] != '/') full = std::string(cwd) + "/" + full;
    char real[4096];
    std::string resolved;
    if (realpath(full.c_str(), real)) {
        resolved = real;
    } else {
        // not existing: collapse . and .. logically
        std::vector<std::string> parts;
        size_t i = 0;
        while (i < full.size()) {
            size_t j = full.find('/', i);
            if (j == std::string::npos) j = full.size();
            std::string seg = full.substr(i, j - i);
            if (seg == "." || seg.empty()) {
                // skip
            } else if (seg == "..") {
                if (!parts.empty()) parts.pop_back();
            } else {
                parts.push_back(seg);
            }
            i = j + 1;
        }
        resolved = "/";
        for (const auto& p : parts) resolved += p + "/";
        if (resolved.size() > 1 && resolved.back() == '/') resolved.pop_back();
    }
    size_t cwlen = std::strlen(cwd);
    if (resolved.compare(0, cwlen, cwd) != 0) return false;
    if (resolved.size() == cwlen) return true;   // the CWD itself
    if (resolved[cwlen] != '/') return false;
    *out = resolved;
    return true;
}

// Execute a tool and return its result text. `url` is captured by the caller:
// the chat worker fixes it at turn start so a /connect mid-turn does not split
// stream and tool calls across servers. Skills are handled client-side
// (shared by the chat worker's tool loop and the interactive /tools path):
// the read tool is answered from .claude/skills in the CWD first and only
// falls back to the server when the skill is not present locally;
// the list tool is extended with the local skills after the server call.
// Everything else is a plain POST /tools.
static std::string call_tool(const std::string& url, const std::string& tool,
                             const mj::Value& params,
                             std::vector<mj::Value>* images = nullptr) {
    long long t0 = now_ms();
    std::string result;
    bool local_hit = false;
    // read_image is answered client-side: load the file from the CWD and
    // hand the image back as an image_url part of the tool result.
    if (tool == "read_image" && params.is_object()) {
        std::string path;
        for (const char* key : {"path", "file", "filename", "image"}) {
            const mj::Value* v = params.find(key);
            if (v && v->is_string() && !v->str.empty()) { path = v->str; break; }
        }
        std::string resolved_path;
        if (path.empty()) {
            result = "Error: read_image needs a \"path\" parameter.";
        } else if (!resolve_within_cwd(path, &resolved_path)) {
            result = "Error: read_image path is outside the working directory: " + path;
        } else {
            std::string mime, data, err;
            if (!img_load(resolved_path, mime, data, err)) {
                result = "Error: " + err + ": " + path;
            } else {
                std::string data_url = "data:" + mime + ";base64," + base64_encode(data);
                // The image cap (IMAGE_KB) applies here: the encoded data
                // URL must fit (images over 4 MP were already downscaled by
                // img_load).
                long cap_kb = g_image_kb.load();
                if (cap_kb > 0 && (long)data_url.size() > cap_kb * 1024) {
                    result = "Error: image too large: " +
                             std::to_string(data_url.size() / 1024) + " KB > " +
                             std::to_string(cap_kb) + " KB cap (IMAGE_KB)";
                } else {
                    if (images) images->push_back(image_url_part(data_url));
                    result = "Loaded " + path + " (" + fmt_size(data.size()) +
                             ") - the image is attached to this tool result.";
                }
            }
        }
        local_hit = true;
    }
    if (is_skills_read_tool(tool) && params.is_object()) {
        for (const char* key : {"name", "skill", "skill_name"}) {
            const mj::Value* v = params.find(key);
            if (v && v->is_string() && local_skills::valid_name(v->str)) {
                std::string content = local_skills::read_skill(v->str);
                if (!content.empty()) {
                    result = content;
                    local_hit = true;
                }
                break;
            }
        }
        // SEP-2640: MCP-served skills load via resources/read on the origin
        // server (server + uri, or server + name resolved through skills/list).
        if (!local_hit) {
            std::string srv, uri, name;
            if (const mj::Value* v = params.find("server")) srv = v->as_string();
            if (const mj::Value* v = params.find("uri")) uri = v->as_string();
            if (const mj::Value* v = params.find("name")) name = v->as_string();
            if (!srv.empty()) {
                mcp::Server ms;
                if (!mcp_server_by_name(srv, ms)) {
                    result = "Error: unknown MCP server '" + srv + "'.";
                } else {
                    bool dir_read = false;
                    std::string err;
                    if (!mcp::skills_extension(ms, g_tool_timeout.load(), dir_read, err)) {
                        result = "Error: MCP server '" + srv +
                                 "' does not declare the skills extension.";
                    } else if (uri.empty()) {
                        // resolve the name through the server's skills/list
                        std::string lerr;
                        mj::Value arr = mcp::list_skills(ms, g_tool_timeout.load(), lerr);
                        bool found = false;
                        if (!lerr.empty()) {
                            result = "Error: skills/list: " + lerr;
                        } else if (arr.is_array()) {
                            for (const auto& e : arr.arr) {
                                const mj::Value* fm = e.find("frontmatter");
                                std::string en = fm && fm->find("name") ? fm->find("name")->as_string() : "";
                                if (en == name) {
                                    uri = e.find("uri") ? e.find("uri")->as_string() : "";
                                    found = true;
                                    break;
                                }
                            }
                        }
                        if (!found && result.empty()) {
                            result = "Error: no skill named '" + name +
                                     "' on MCP server '" + srv + "'.";
                        }
                    }
                    if (result.empty() && !uri.empty()) {
                        std::string rerr;
                        std::string content = mcp_resource_read(ms, uri, rerr);
                        result = rerr.empty() ? content
                                              : "Error: resources/read: " + rerr;
                    }
                }
                local_hit = true;
            }
        }
    }
    // skill_exec: fetch a supporting file (script) via resources/read and run
    // it in the container - the script goes through stdin, args become $@.
    if (tool == "skill_exec" && params.is_object()) {
        std::string srv, uri;
        if (const mj::Value* v = params.find("server")) srv = v->as_string();
        if (const mj::Value* v = params.find("uri")) uri = v->as_string();
        std::vector<std::string> args;
        if (const mj::Value* v = params.find("args")) {
            if (v->is_array()) {
                for (const auto& a : v->arr) args.push_back(a.as_string());
            }
        }
        if (srv.empty() || uri.empty()) {
            result = "Error: skill_exec needs \"server\" and \"uri\".";
        } else {
            mcp::Server ms;
            if (!mcp_server_by_name(srv, ms)) {
                result = "Error: unknown MCP server '" + srv + "'.";
            } else {
                bool dir_read = false;
                std::string err;
                if (!mcp::skills_extension(ms, g_tool_timeout.load(), dir_read, err)) {
                    result = "Error: MCP server '" + srv +
                             "' does not declare the skills extension.";
                } else {
                    std::string script = mcp_resource_read(ms, uri, err);
                    if (!err.empty()) {
                        result = "Error: resources/read: " + err;
                    } else {
                        std::vector<std::string> argv = {"sh", "-s"};
                        for (const auto& a : args) argv.push_back(a);
                        builtin_tools::CapResult cr =
                            builtin_tools::run_in_container(argv, script,
                                                            g_tool_timeout.load(),
                                                            is_aborted);
                        if (!cr.err.empty()) {
                            result = "Error: " + cr.err;
                        } else {
                            result = cr.out;
                            if (cr.status != 0) {
                                result += "\n(exit status " + std::to_string(cr.status) + ")";
                            }
                        }
                    }
                }
            }
        }
        local_hit = true;
    }
    // MCP dispatch first: a prefixed MCP tool must never be silently
    // shadowed by a same-named client built-in.
    mcp::Server mcp_srv;
    if (!local_hit && mcp_server_for_tool(tool, mcp_srv)) {
        // A tool of an MCP server from mcp.json: JSON-RPC to the server
        // (stdio: fresh docker container per call; http: streamable HTTP).
        std::string bare = tool.substr(mcp_srv.name.size() + 1);
        std::string merr;
        std::string r = mcp::call_tool(mcp_srv, bare, params, g_tool_timeout.load(), merr);
        result = merr.empty() ? r : ("Tool call failed: " + merr);
        local_hit = true;
    }
    if (!local_hit && builtin_tools::is_builtin(tool) && !server_provides_tool(tool)) {
        // A built-in tool offered by the client: runs per call inside the
        // docker container (docker exec), never directly on the host. The
        // TOOL_OUTPUT_KB cap also limits the content write_file/edit_file
        // accept (rejected before anything is spawned).
        std::string berr;
        long wkb = g_tool_write_kb.load();
        std::string r = builtin_tools::exec(tool, params, g_tool_timeout.load(),
                                            wkb > 0 ? (size_t)wkb * 1024 : 0, berr,
                                            is_aborted);
        result = berr.empty() ? r : ("Error: " + berr);
        local_hit = true;
    }
    if (!local_hit) {
        mj::Value body = mj::mkObj();
        body["tool"] = mj::mkStr(tool);
        body["params"] = params;
        HttpResult r = http_request(url + "/tools", "POST", mj::dump(body),
                                    auth_headers(), g_tool_timeout, is_aborted, kToolResultCap);
        if (r.ok()) {
            bool have_plain = false;
            try {
                mj::Value rv = mj::parse(r.body);
                const mj::Value* pt = rv.find("plain_text_response");
                if (pt && pt->is_string()) {
                    result = pt->str;
                    have_plain = true;
                }
            } catch (...) {}
            if (!have_plain) result = r.body;
        } else {
            result = "Tool call failed: HTTP " + std::to_string(r.status) +
                     (r.error.empty() ? "" : " " + r.error) +
                     (r.body.empty() ? "" : " - " + r.body);
        }
    }
    if (is_skills_list_tool(tool)) {
        std::string local = local_skills::list_section();
        if (!local.empty()) {
            if (!result.empty()) result += "\n\n";
            result += local;
        }
        // SEP-2640: MCP-served skills join the listing (metadata only).
        auto reg = mcp_skills_registry();
        if (!reg.empty()) {
            if (!result.empty()) result += "\n\n";
            result += "MCP skills (SEP-2640):\n";
            for (const auto& k : reg) {
                result += "  " + k.name + " (" + k.server + ") " + k.uri;
                if (!k.description.empty()) result += " - " + k.description;
                result += "\n";
                for (const auto& f : k.files) {
                    if (f == k.uri) continue; // the SKILL.md itself is shown above
                    result += "    " + f + "\n";
                }
            }
        }
    }
    // Cap the result every tool may return (built-ins, MCP, server tools).
    long cap_kb = g_tool_read_kb.load();
    if (cap_kb > 0 && (long)result.size() > cap_kb * 1024) {
        result = utf8_truncate(result, (size_t)(cap_kb * 1024)) +
                 " ... (truncated to " + std::to_string(cap_kb) + " KB)";
    }
    long long t_el = now_ms() - t0;
    L_INFO("tool: %s params=%zuB result=%zuB %lldms",
           tool.c_str(), mj::dump(params).size(), result.size(), t_el);
    if (t_el >= (long long)g_tool_timeout.load() * 1000) {
        L_WARN("tool timeout: %s took %lldms (cap %lds)", tool.c_str(), t_el,
               g_tool_timeout.load());
    }
    if (result.rfind("Error:", 0) == 0) {
        L_WARN("tool error: %s: %.200s", tool.c_str(), result.c_str());
    }
    return result;
}

// Execute a tool directly (from /tools <server> <tool>) on the aux thread:
// same client-side skill handling as the chat worker, result shown like a
// tool-call result.
static void exec_manual_tool(const std::string& server, const std::string& tool,
                             const mj::Value& params) {
    push_line("Tool call: " + server + "." + tool + " " + mj::dump(params), 33, true);
    std::vector<mj::Value> imgs;
    std::string result = call_tool(get_url(), tool, params, &imgs);
    if (result.size() > 4000) {
        result = utf8_truncate(result, 4000) + " ... (truncated)";
    }
    push_line("  <- " + result, 35);
    for (size_t i = 0; i < imgs.size(); i++) {
        push_line("  <- (image attached)", 35);
    }
}

// ENTER while a tool call is being collected: take the typed value for the
// current parameter, then ask the next one - or execute when all are done.
static void tool_prompt_enter(const std::string& value) {
    ToolPrompt& tp = g_tool_prompt;
    const size_t i = tp.idx;
    if (value.empty()) {
        if (tp.required[i]) {
            add_line("  " + tp.names[i] + " is required - enter a value (CTRL+C cancels).", 31);
            return; // stay on this parameter
        }
        add_line("  " + tp.names[i] + " = (skipped)", 90);
    } else {
        // Values are parsed as JSON when possible (numbers, booleans, arrays,
        // objects); anything else is taken as a string.
        mj::Value v;
        bool parsed = false;
        try { v = mj::parse(value); parsed = true; } catch (...) {}
        if (!parsed) v = mj::mkStr(value);
        tp.params[tp.names[i]] = v;
        add_line("  " + tp.names[i] + " = " + mj::dump(v), 36);
    }
    g_input.clear();
    g_input_pos = 0;
    tp.idx++;
    if (tp.idx < tp.names.size()) {
        push_tool_prompt_line();
        return;
    }
    // All values collected: execute the tool on the aux thread.
    tp.active = false;
    std::string server = tp.server, tool = tp.tool;
    mj::Value params = tp.params;
    if (!start_aux([server, tool, params] { exec_manual_tool(server, tool, params); })) {
        add_line("Another command is still running - please wait.", 33);
    }
}

// /tools                 -> list the built-in tools (the ones the llama.cpp
//                           server offers without an MCP server, e.g.
//                           read_file, edit_file, exec_shell_command), then
//                           the MCP servers with their tool counts.
// /tools <server>        -> list all tools of that MCP server.
// /tools <server> <tool> -> call the tool directly: the parameter schema is
//                           handed to the UI thread, which asks for one value
//                           per parameter, then executes via POST /tools.
// Tools of type "mcp" (or with an "mcp_server" field) belong to an MCP
// server; everything else is built-in.

// The MCP server a tool belongs to, or "" for built-in server tools.
// Newer llama.cpp builds name it in the "mcp_server" field. Older builds
// only mark the tool as "type": "mcp" and name it "<server>_<tool>", so the
// server is derived from the name prefix up to the first underscore (that
// guess is wrong only when the server's own name contains an underscore -
// which is exactly why newer builds add the field).
static std::string mcp_server_of(const mj::Value& e) {
    if (const mj::Value* m = e.find("mcp_server")) {
        std::string ms = m->as_string();
        if (!ms.empty()) return ms;
    }
    std::string type = e.find("type") ? e.find("type")->as_string() : "";
    if (type != "mcp") return "";
    std::string name = e.find("tool") ? e.find("tool")->as_string() : "";
    // Prefix-scan over the real server names from mcp.json: the longest
    // "<server>_" prefix wins (the old first-underscore guess broke on
    // server names containing underscores).
    mcp::Config cfg = mcp_config();
    std::string best;
    for (const auto& s : cfg.servers) {
        std::string pfx = s.name + "_";
        if (name.size() > pfx.size() && name.compare(0, pfx.size(), pfx) == 0 &&
            pfx.size() > best.size()) {
            best = pfx.substr(0, pfx.size() - 1);
        }
    }
    if (!best.empty()) return best;
    // No mcp.json names to match against (or none configured - the common case
    // for old llama.cpp builds): fall back to the first-underscore prefix, the
    // naming convention those builds use.
    size_t u = name.find('_');
    if (u > 0 && u + 1 < name.size()) return name.substr(0, u);
    return "(unknown)"; // type "mcp" but no "<server>_" prefix at all
}
static void job_tools(const std::string& server, const std::string& tool) {
    HttpResult r = http_request(get_url() + "/tools", "GET", "", auth_headers(), g_http_timeout, is_aborted, kHttpJsonBodyCap);
    if (!r.ok()) {
        push_line("/tools failed: " + (r.error.empty() ? std::to_string(r.status) : r.error), 31);
        return;
    }
    {
        // The server's tools (GET /tools) plus the tools of the MCP servers
        // from mcp.json (client-side MCP, same "<server>_<tool>" naming).
        std::vector<mj::Value> entries;
        try {
            mj::Value v = mj::parse(r.body);
            if (v.is_array()) {
                for (const auto& e : v.arr) {
                    if (e.find("definition")) entries.push_back(e);
                }
            }
        } catch (...) {}
        mcp::Config cfg = mcp_config();
        std::map<std::string, std::string> mcp_errs; // server -> list failure
        for (const auto& s : cfg.servers) {
            std::string err;
            auto tools = mcp::list_tools(s, g_tool_timeout.load(), err);
            if (!err.empty()) {
                mcp_errs[s.name] = err;
                push_line("MCP " + s.name + ": " + err, 33);
                continue;
            }
            for (const auto& t : tools) {
                std::string name = t.find("name") ? t.find("name")->as_string() : "";
                if (name.empty()) continue;
                mj::Value e = mj::mkObj();
                e["tool"] = mj::mkStr(s.name + "_" + name);
                e["type"] = mj::mkStr("mcp");
                e["mcp_server"] = mj::mkStr(s.name);
                mj::Value fn = mj::mkObj();
                fn["name"] = mj::mkStr(s.name + "_" + name);
                fn["description"] = t.find("description") ? *t.find("description") : mj::mkStr("");
                fn["parameters"] = t.find("inputSchema") ? *t.find("inputSchema") : mj::mkObj();
                mj::Value def = mj::mkObj();
                def["type"] = mj::mkStr("function");
                def["function"] = fn;
                e["definition"] = def;
                entries.push_back(e);
            }
        }
        // Like fetch_server_info: when the server offers no built-in tools,
        // the client's own built-ins join the list (docker-executed).
        bool has_builtin_entry = false;
        for (const auto& e : entries) {
            if (mcp_server_of(e).empty()) { has_builtin_entry = true; break; }
        }
        if (!has_builtin_entry) {
            for (const auto& d : builtin_tools::definitions()) {
                std::string name = d.find("function") && d.find("function")->find("name")
                                       ? d.find("function")->find("name")->as_string() : "";
                mj::Value e = mj::mkObj();
                e["tool"] = mj::mkStr(name);
                e["type"] = mj::mkStr("builtin");
                e["definition"] = d;
                entries.push_back(e);
            }
        }
        if (entries.empty()) {
            push_line("No tools (start llama-server with --tools, or configure mcp.json).", 33);
            return;
        }

        // Grouping level 1: the MCP servers (by "mcp_server" field, or derived
        // from the "<server>_<tool>" name on older servers). Tools that belong
        // to no MCP server are collected under "built-in".
        std::map<std::string, std::vector<const mj::Value*>> servers;
        std::vector<const mj::Value*> builtin;
        for (const auto& e : entries) {
            std::string ms = mcp_server_of(e);
            if (ms.empty()) builtin.push_back(&e);
            else servers[ms].push_back(&e);
        }
        // The client-injected read_image tool belongs to the built-in group.
        static mj::Value read_image_entry;
        if (!read_image_entry.is_object()) {
            read_image_entry = mj::mkObj();
            read_image_entry["tool"] = mj::mkStr("read_image");
            read_image_entry["definition"] = make_read_image_tool();
        }
        builtin.push_back(&read_image_entry);
        // The client-injected SEP-2640 skills tools belong to the built-in
        // group too (they are answered client-side, see call_tool).
        static mj::Value skills_list_entry, skills_read_entry, skill_exec_entry;
        if (!skills_list_entry.is_object()) {
            skills_list_entry = mj::mkObj();
            skills_list_entry["tool"] = mj::mkStr("skills_list");
            skills_list_entry["definition"] = make_skills_list_tool();
        }
        if (!skills_read_entry.is_object()) {
            skills_read_entry = mj::mkObj();
            skills_read_entry["tool"] = mj::mkStr("skills_read");
            skills_read_entry["definition"] = make_skills_read_tool();
        }
        if (!skill_exec_entry.is_object()) {
            skill_exec_entry = mj::mkObj();
            skill_exec_entry["tool"] = mj::mkStr("skill_exec");
            skill_exec_entry["definition"] = make_skill_exec_tool();
        }
        builtin.push_back(&skills_list_entry);
        builtin.push_back(&skills_read_entry);
        builtin.push_back(&skill_exec_entry);

        if (server.empty()) {
            // Built-in tools first (the tools llama-server offers without any
            // MCP server), then the MCP servers with their tool counts.
            if (!builtin.empty()) {
                push_line("built-in (" + tool_count_label(builtin.size()) + "):", 33, true);
                int tw, th;
                get_size(tw, th);
                // Same minimum as render(), so the pre-wrapped lines are not
                // re-wrapped.
                const size_t w = (size_t)std::max(tw, 10);
                for (const mj::Value* e : builtin) push_tool_entry(*e, w);
            }
            push_line("MCP servers (" + std::to_string(servers.size()) + "):", 33, true);
            if (servers.empty()) push_line("  (none)", 90);
            for (const auto& g : servers) {
                push_line("  " + g.first + " (" + tool_count_label(g.second.size()) + ")" +
                          "  -  /tools " + g.first, 36);
            }
            return;
        }

        // Grouping level 2: all tools of one MCP server.
        const std::vector<const mj::Value*>* group = nullptr;
        if (server == "built-in") {
            group = &builtin;
        } else {
            auto it = servers.find(server);
            if (it != servers.end()) group = &it->second;
        }
        if (!group) {
            // A configured server whose tool list failed (e.g. no docker
            // container): show its error instead of "unknown".
            auto err_it = mcp_errs.find(server);
            if (err_it != mcp_errs.end()) {
                push_line("MCP " + server + ": " + err_it->second, 31);
                return;
            }
            push_line("Unknown MCP server: " + server, 31);
            push_line("Available servers:", 33, true);
            for (const auto& g : servers) {
                push_line("  " + g.first + " (" + tool_count_label(g.second.size()) + ")", 36);
            }
            return;
        }

        if (tool.empty()) {
            push_line(server + " (" + tool_count_label(group->size()) + "):", 33, true);
            int tw, th;
            get_size(tw, th);
            // Same minimum as render(), so the pre-wrapped lines are not re-wrapped.
            const size_t w = (size_t)std::max(tw, 10);
            for (const mj::Value* e : *group) push_tool_entry(*e, w);
            return;
        }

        // Level 3: call the tool directly. Find it in the server's tools.
        // The MCP server grouping already conveys the server, so the
        // "<server>_" prefix in the tool name is redundant: accept both the
        // full ID ("lightpanda_goto") and the bare name behind the prefix
        // ("goto") - for every tool, not just skills.
        const mj::Value* entry = nullptr;
        const std::string prefix = server + "_";
        for (const auto& e : *group) {
            std::string name = e->find("tool") ? e->find("tool")->as_string() : std::string();
            if (name == tool ||
                (name.size() > prefix.size() &&
                 name.compare(0, prefix.size(), prefix) == 0 &&
                 name.substr(prefix.size()) == tool)) { entry = e; break; }
        }
        if (!entry) {
            push_line("Unknown tool: " + server + "." + tool, 31);
            push_line("Tools of " + server + ":", 33, true);
            for (const mj::Value* e : *group) {
                push_line("  " + (e->find("tool") ? e->find("tool")->as_string() : std::string("?")), 36);
            }
            return;
        }
        std::string tname = entry->find("tool") ? entry->find("tool")->as_string() : tool;

        // Parameter schema from the OpenAI definition (function.parameters).
        const mj::Value* params = nullptr;
        if (const mj::Value* def = entry->find("definition")) {
            if (const mj::Value* fn = def->find("function")) params = fn->find("parameters");
        }
        mj::Value pay = mj::mkObj();
        pay["server"] = mj::mkStr(server);
        pay["tool"] = mj::mkStr(tname);
        mj::Value parr = mj::mkArr();
        if (params) {
            std::vector<std::string> req;
            if (const mj::Value* rq = params->find("required")) {
                if (rq->is_array()) {
                    for (const auto& x : rq->arr) req.push_back(x.as_string());
                }
            }
            if (const mj::Value* props = params->find("properties")) {
                if (props->is_object()) {
                    for (const auto& kv : props->obj) {
                        mj::Value p = mj::mkObj();
                        p["name"] = mj::mkStr(kv.first);
                        std::string ty = "string";
                        if (const mj::Value* t = kv.second.find("type")) ty = t->as_string(ty);
                        p["type"] = mj::mkStr(ty);
                        std::string desc;
                        if (const mj::Value* d = kv.second.find("description")) desc = d->as_string();
                        p["desc"] = mj::mkStr(desc);
                        p["required"] = mj::mkBool(
                            std::find(req.begin(), req.end(), kv.first) != req.end());
                        parr.push(p);
                    }
                }
            }
        }
        pay["params"] = parr;

        if (parr.arr.empty()) {
            // No parameters: execute right away.
            exec_manual_tool(server, tname, mj::mkObj());
            return;
        }
        // Hand the schema to the UI thread, which asks for the values.
        push_event({"tool_prompt", mj::dump(pay)});
    }
}

// /mcp            -> the configured MCP servers (mcp.json) with type/target
// /mcp <server>   -> list the tools of that server (live tools/list)
// /mcp reload     -> reload mcp.json
static void job_mcp(const std::string& arg) {
    if (arg == "reload") {
        load_mcp_config(true);
        return;
    }
    mcp::Config cfg = mcp_config();
    if (cfg.servers.empty()) {
        push_line(cfg.error.empty() ? "No MCP servers configured (mcp.json)."
                                    : "MCP: " + cfg.error, 33);
        if (!cfg.path.empty()) push_line("  config: " + cfg.path, 90);
        return;
    }
    if (arg.empty()) {
        push_line("MCP servers (" + std::to_string(cfg.servers.size()) +
                  "), config: " + cfg.path + ":", 33, true);
        const std::string docker = mcp::docker_container();
        for (const auto& s : cfg.servers) {
            std::string target;
            if (s.type == "stdio") {
                target = docker.empty()
                             ? "(needs LLAMA_TUI_MCP_DOCKER) " + s.command
                             : "docker exec " + docker + ": " + s.command;
            } else {
                target = s.url;
            }
            push_line("  " + s.name + " (" + s.type + ")  -  " + target, 36);
        }
        push_line("/mcp <server> lists a server's tools · /mcp reload re-reads mcp.json", 90);
        return;
    }
    const mcp::Server* s = mcp::find_server(cfg, arg);
    if (!s) {
        push_line("Unknown MCP server: " + arg, 31);
        return;
    }
    // copy: the pointer dies with cfg at the end of this scope
    mcp::Server srv = *s;
    std::string err;
    auto tools = mcp::list_tools(srv, g_tool_timeout.load(), err);
    if (!err.empty()) {
        push_line("MCP " + srv.name + ": " + err, 31);
        return;
    }
    push_line(srv.name + " (" + tool_count_label(tools.size()) + "):", 33, true);
    int tw, th;
    get_size(tw, th);
    const size_t w = (size_t)std::max(tw, 10);
    for (const auto& t : tools) {
        mj::Value e = mj::mkObj();
        std::string name = srv.name + "_" + (t.find("name") ? t.find("name")->as_string() : "?");
        e["tool"] = mj::mkStr(name);
        e["type"] = mj::mkStr("mcp");
        mj::Value fn = mj::mkObj();
        fn["description"] = t.find("description") ? *t.find("description") : mj::mkStr("");
        mj::Value def = mj::mkObj();
        def["function"] = fn;
        e["definition"] = def;
        push_tool_entry(e, w);
    }
}

static void job_props() {
    HttpResult r = http_request(get_url() + "/props", "GET", "", auth_headers(), g_http_timeout, is_aborted, kHttpJsonBodyCap);
    if (!r.ok()) {
        push_line("/props failed: " + (r.error.empty() ? std::to_string(r.status) : r.error), 31);
        return;
    }
    try {
        mj::Value p = mj::parse(r.body);
        push_line("Server properties (/props):", 33, true);
        if (const mj::Value* v = p.find("model_path")) push_line("  Model: " + v->as_string(), 36);
        if (const mj::Value* v = p.find("build_info")) push_line("  Build: " + v->as_string(), 36);
        if (const mj::Value* v = p.find("total_slots"))
            push_line("  Slots: " + std::to_string(mj::clamp_i(v->as_number())), 36);
        if (const mj::Value* dgs = p.find("default_generation_settings")) {
            if (const mj::Value* nc = dgs->find("n_ctx"))
                push_line("  n_ctx: " + std::to_string(mj::clamp_i(nc->as_number())), 36);
        }
        if (const mj::Value* v = p.find("is_sleeping"))
            push_line(std::string("  sleeping: ") + (v->as_bool() ? "yes" : "no"), 36);
    } catch (...) {
        push_line("/props: invalid JSON", 31);
    }
}

// ---------------------------------------------------------------- perf thread

static std::atomic<bool> g_perf_busy{false};

// Runs in its own thread so the performance bar always shows live stats:
// - while generating: the *current* tokens/s, measured over a sliding ~1 s
//   window of the streamed chunks (no HTTP traffic, updated every 200 ms).
//   A window - not the average since the first token - so the number tracks
//   the present speed instead of creeping up whenever the server's rate
//   changes (warm-up, a reasoning -> content transition, tool-call gaps).
// - while idle: nothing to poll - the chat worker pushes a summary of the
//   last turn's stream counters ("last: …") when a turn ends, and that
//   stays on the bar. All stats come from the OpenAI stream itself.
// It also pushes a "tick" event while busy, so the activity spinner keeps
// animating even when no tokens arrive (e.g. during prompt processing).
static void perf_loop() {
    // Sliding window of (time_ms, chunks) samples for the live rate.
    std::deque<std::pair<long long, unsigned long long>> window;
    unsigned long long last_chunks = 0;
    // Only g_running stops this thread: Ctrl+C sets g_abort to cancel the
    // current turn, but the app keeps running and the perf bar must stay live.
    while (g_running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (!g_running) break;

        // Reset the window when not generating, so a new turn starts fresh.
        if (!g_generating.load()) {
            window.clear();
            last_chunks = 0;
        }

        if (g_busy.load() || g_generating.load()) {
            push_event({"tick", ""}); // animate the spinner
            if (g_generating.load()) {
                unsigned long long chunks = g_live_chunks.load();
                long long now = now_ms();
                if (chunks < last_chunks) {
                    window.clear(); // the counter was reset (a new turn)
                }
                last_chunks = chunks;
                window.push_back({now, chunks});
                while (window.size() > 2 && now - window.front().first > 1000) {
                    window.pop_front();
                }
                if (window.size() >= 2) {
                    long long dt = now - window.front().first;
                    unsigned long long dc = chunks - window.front().second;
                    if (dt >= 200 && dc > 0) {
                        double rate = (double)dc * 1000.0 / (double)dt;
                        char buf[96];
                        snprintf(buf, sizeof(buf), "live: %.1f t/s (%llu tok)", rate, chunks);
                        push_event({"perf", buf});
                    }
                }
            }
        }
        // Idle: no polling. The bar keeps showing the last "live:" rate or
        // the "last: …" turn summary pushed by the chat worker.
    }
}

static void start_perf_thread() {
    g_perf_busy = true;
    try {
        g_perf_thread = std::thread([] {
            try { perf_loop(); } catch (...) {}
            g_perf_busy = false;
        });
    } catch (...) {
        g_perf_busy = false;
    }
}

// ---------------------------------------------------------------- chat worker

struct ToolCall {
    std::string id;
    std::string name;
    std::string args;
};

static mj::Value make_assistant(const std::string& text) {
    mj::Value am = mj::mkObj();
    am["role"] = mj::mkStr("assistant");
    am["content"] = mj::mkStr(text);
    return am;
}

// True for an assistant message carrying tool_calls. llama-server wants tool
// results after every such message; one that ends the history makes it reject
// the request with "Cannot continue an assistant message that contains tool
// calls." (HTTP 400).
static bool msg_has_tool_calls(const mj::Value& m) {
    const mj::Value* r = m.find("role");
    if (!r || !r->is_string() || r->str != "assistant") return false;
    const mj::Value* tc = m.find("tool_calls");
    return tc && tc->is_array() && !tc->arr.empty();
}

// Scrub llama-server media markers from one outgoing message (see
// scrub_media_markers in sanitize.hpp): plain or multimodal content, echoed
// reasoning and tool-call arguments - every string the server tokenizes.
// Done in place, so the committed history is cleaned too.
static void scrub_msg_media_markers(mj::Value& m) {
    if (const mj::Value* c = m.find("content")) {
        if (c->is_string()) {
            if (c->str.find("<__media") != std::string::npos) {
                m["content"] = mj::mkStr(scrub_media_markers(c->str));
            }
        } else if (c->is_array()) {
            for (auto& p : m["content"].arr) {
                if (const mj::Value* t = p.find("text")) {
                    if (t->is_string() &&
                        t->str.find("<__media") != std::string::npos) {
                        p["text"] = mj::mkStr(scrub_media_markers(t->str));
                    }
                }
            }
        }
    }
    if (const mj::Value* rc = m.find("reasoning_content")) {
        if (rc->is_string() && rc->str.find("<__media") != std::string::npos) {
            m["reasoning_content"] = mj::mkStr(scrub_media_markers(rc->str));
        }
    }
    if (const mj::Value* tc = m.find("tool_calls")) {
        if (tc->is_array()) {
            for (auto& e : m["tool_calls"].arr) {
                if (const mj::Value* fn = e.find("function")) {
                    if (const mj::Value* ar = fn->find("arguments")) {
                        if (ar->is_string() &&
                            ar->str.find("<__media") != std::string::npos) {
                            e["function"]["arguments"] =
                                mj::mkStr(scrub_media_markers(ar->str));
                        }
                    }
                }
            }
        }
    }
}

// The comparable text of a message: plain string content, or the text parts
// of a multimodal content array (user messages sent with /img attachments
// carry an array). Used to recognise "the same message again" on resend -
// comparing only string content missed every image message, so resending
// after a failed turn stacked the identical message twice in the history.
static std::string msg_content_text(const mj::Value& m) {
    const mj::Value* c = m.find("content");
    if (!c) return "";
    if (c->is_string()) return c->str;
    if (c->is_array()) {
        std::string out;
        for (const auto& p : c->arr) {
            const mj::Value* t = p.find("text");
            if (t && t->is_string()) {
                if (!out.empty()) out += "\n";
                out += t->str;
            }
        }
        return out;
    }
    return "";
}

// Long agentic sessions accumulate history until the context window is
// exceeded. When the last request used more than COMPACT_THRESHOLD percent
// (default 80%) of the window (or the server rejects the prompt as too
// long), old messages are dropped: a
// leading system message and the most recent ones are kept, within a
// budget of ~60% of the context. The cut point is always a user or plain
// assistant message, so tool_calls/tool-result pairs are never split and
// the history stays well-formed. Returns how many messages were dropped.
//
// Chars-per-token is 3, not 4: German text, JSON tool arguments and code
// tokenize denser, and an optimistic estimate leaves the next request over
// the limit anyway (the "compaction does nothing" case).
// Context window in tokens: from /props when known, else the CONTEXT_SIZE
// fallback (0 = unknown).
static int effective_n_ctx() {
    int n = g_n_ctx.load();
    return n > 0 ? n : (int)g_context_size.load();
}

static size_t trim_messages(std::vector<mj::Value>& msgs, int prompt_n, bool force,
                            size_t* kept_from = nullptr) {
    const int n_ctx = effective_n_ctx();
    const int thr = g_compact_threshold.load();
    // 64-bit: prompt_n * 100 overflows int for huge prompt counts.
    if (!force && (n_ctx <= 0 ||
                   (long long)prompt_n * 100 <= (long long)n_ctx * thr)) {
        return 0; // below the threshold (and n_ctx known)
    }
    if (msgs.size() < 4) return 0; // nothing sensible to trim
    // budget in chars (~3 chars per token; unknown n_ctx -> 16k chars)
    const size_t budget = (n_ctx > 0) ? (size_t)n_ctx * 6 / 10 * 3 : (size_t)16384;
    size_t start = 0;
    if (const mj::Value* r = msgs[0].find("role")) {
        if (r->is_string() && r->str == "system") start = 1;
    }
    // walk back from the end, keeping messages while they fit the budget
    size_t chars = 0;
    size_t keep_from = msgs.size();
    for (size_t i = msgs.size(); i-- > start;) {
        const mj::Value& m = msgs[i];
        size_t len = 0;
        if (const mj::Value* c = m.find("content")) {
            if (c->is_string()) len += c->str.size();
            else if (c->is_array()) {
                for (const mj::Value& p : c->arr) {
                    if (p.find("image_url")) len += 2000; // fixed per-image estimate
                }
            }
        }
        if (const mj::Value* rc = m.find("reasoning_content")) {
            if (rc->is_string()) len += rc->str.size();
        }
        if (const mj::Value* tc = m.find("tool_calls")) {
            if (tc->is_array()) len += mj::dump(*tc).size();
        }
        if (chars + len > budget && i < msgs.size() - 1) {
            keep_from = i + 1;
            break;
        }
        chars += len;
        keep_from = i;
    }
    // T08: align the cut to a tool-call group. The old forward scan looked
    // for a user or plain assistant message - inside a long tool turn (the
    // tail is one chain of assistant(tool_calls)/tool messages, the turn has
    // not produced a plain answer yet) it ran to the end and the trim did
    // nothing. Now: a cut that lands on a tool result walks back to the
    // assistant(tool_calls) that starts its group (pair stays intact); a cut
    // on a user or assistant message is already a group/turn boundary.
    if (keep_from > start && keep_from < msgs.size()) {
        const mj::Value& m = msgs[keep_from];
        const mj::Value* r = m.find("role");
        std::string role = (r && r->is_string()) ? r->str : std::string();
        if (role == "tool") {
            for (size_t g = keep_from; g-- > start;) {
                const mj::Value& gm = msgs[g];
                const mj::Value* gr = gm.find("role");
                if (gr && gr->is_string() && gr->str == "assistant" &&
                    gm.find("tool_calls")) {
                    keep_from = g;
                    break;
                }
            }
        }
    }
    if (keep_from <= start || keep_from >= msgs.size()) return 0;
    if (kept_from) *kept_from = keep_from;
    std::vector<mj::Value> kept;
    if (start == 1) kept.push_back(msgs[0]); // keep the system prompt
    kept.insert(kept.end(), msgs.begin() + (long)keep_from, msgs.end());
    size_t removed = msgs.size() - kept.size();
    msgs = std::move(kept);
    return removed;
}

// Character length of one message (content + reasoning + tool calls) - the
// same measure trim_messages uses for its budget.
static size_t msg_chars(const mj::Value& m) {
    size_t len = 0;
    if (const mj::Value* c = m.find("content")) {
        if (c->is_string()) len += c->str.size();
        else if (c->is_array()) {
            for (const mj::Value& p : c->arr) {
                if (const mj::Value* t = p.find("text")) {
                    if (t->is_string()) len += t->str.size();
                }
                // Image parts count towards the budget too, so old images
                // are dropped with the rest of the history instead of riding
                // along free. The vision encoder's output is bounded (a few
                // hundred tokens regardless of file size), so a fixed
                // estimate (~660 tokens) is used, not the data URL size.
                if (p.find("image_url")) len += 2000;
            }
        }
    }
    if (const mj::Value* rc = m.find("reasoning_content")) {
        if (rc->is_string()) len += rc->str.size();
    }
    if (const mj::Value* tc = m.find("tool_calls")) {
        if (tc->is_array()) len += mj::dump(*tc).size();
    }
    return len;
}

// Ask the model to summarize a chunk of conversation (non-streaming POST).
// Used by the LLM-summarized compaction (COMPACT=3); returns "" on any
// failure, in which case compaction falls back to plain trimming.
static std::string llm_summarize(const std::vector<mj::Value>& dropped,
                                 const std::string& focus) {
    std::string model;
    {
        std::lock_guard<std::mutex> l(g_state_mtx);
        model = g_model;
    }
    std::string instr = "Summarize the conversation so far for an assistant that "
        "will continue it. Keep: the user's goals, decisions made and why, "
        "files changed and how, open tasks. Be concrete and compact.";
    if (!focus.empty()) instr += "\nFocus on: " + focus;

    mj::Value req = mj::mkObj();
    req["model"] = mj::mkStr(model);
    mj::Value marr = mj::mkArr();
    mj::Value sys = mj::mkObj();
    sys["role"] = mj::mkStr("system");
    sys["content"] = mj::mkStr(instr);
    marr.push(sys);
    // cap the input: keep the tail of the dropped part that fits ~24k chars
    size_t start = dropped.size(), chars = 0;
    for (size_t i = dropped.size(); i-- > 0;) {
        size_t len = msg_chars(dropped[i]);
        if (chars + len > 24000 && i < dropped.size() - 1) break;
        chars += len;
        start = i;
    }
    // T18: the summary conversation must not start with a tool result (some
    // servers reject a tool message without a preceding assistant tool_call).
    if (start < dropped.size()) {
        const mj::Value* r = dropped[start].find("role");
        if (r && r->is_string() && r->str == "tool") {
            mj::Value u = mj::mkObj();
            u["role"] = mj::mkStr("user");
            u["content"] = mj::mkStr("(compacted context continues)");
            marr.push(u);
        }
    }
    for (size_t i = start; i < dropped.size(); i++) marr.push(dropped[i]);
    req["messages"] = marr;
    req["stream"] = mj::mkBool(false);

    // T19: a non-streaming LLM request (the summary) can take as long as a
    // streamed one - the idle deadline is SSE_TIMEOUT, not TOOL_TIMEOUT.
    HttpResult r = http_request(get_url() + "/v1/chat/completions", "POST",
                                mj::dump(req), auth_headers(), http_sse_deadline(),
                                is_aborted, kHttpJsonBodyCap);
    if (!r.ok()) return "";
    try {
        mj::Value v = mj::parse(r.body);
        const mj::Value* ch = v.find("choices");
        if (!ch || !ch->is_array() || ch->arr.empty()) return "";
        const mj::Value* m = ch->arr[0].find("message");
        if (!m) return "";
        if (const mj::Value* c = m->find("content")) {
            if (c->is_string()) return c->str;
        }
    } catch (...) {}
    return "";
}

// Plan the compaction of `msgs` (a snapshot): drop old messages with the
// same budget and cut rules as trim_messages - and, in LLM mode
// (COMPACT=3), replace the dropped part with a model-generated summary kept
// as a system message. `focus` (from /compact [focus]) steers the summary;
// `force` compacts even below the COMPACT_THRESHOLD percent. prompt_n is
// only used when !force. Returns the new history; `removed`/`summarized`
// report what happened. Blocks on the network in LLM mode - T18: the
// callers hold NO lock while this runs, so the UI stays responsive; they
// apply the result only when the history did not change in the meantime.
static std::vector<mj::Value> compact_plan(const std::vector<mj::Value>& msgs,
                                           int prompt_n,
                                           const std::string& focus, bool force,
                                           bool& summarized, size_t& removed) {
    summarized = false;
    removed = 0;
    std::vector<mj::Value> out;
    if (msgs.size() < 4) return out; // nothing sensible to trim
    std::vector<mj::Value> probe = msgs;
    size_t n_removed = trim_messages(probe, prompt_n, force);
    if (n_removed == 0) return out;
    removed = n_removed;
    std::vector<mj::Value> dropped(msgs.begin(),
                                   msgs.end() - (long)probe.size());
    std::string summary;
    if (g_compact_mode.load() == 3) {
        summary = llm_summarize(dropped, focus);
        summarized = !summary.empty();
    }
    if (!msgs.empty()) {
        const mj::Value* r = msgs[0].find("role");
        if (r && r->is_string() && r->str == "system") out.push_back(msgs[0]);
    }
    if (summarized) {
        mj::Value sm = mj::mkObj();
        sm["role"] = mj::mkStr("system");
        sm["content"] = mj::mkStr("[Summary of the compacted conversation]\n" + summary);
        out.push_back(sm);
    }
    out.insert(out.end(), probe.begin(), probe.end());
    return out;
}

static void run_chat_turn();
static bool compact_restart_session(int prompt_n);

static void trim_history_if_needed(int prompt_n) {
    if (g_compact_in_restart.load()) return; // internal restart turn
    bool pressure = false;
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        const int n_ctx = effective_n_ctx();
        pressure = n_ctx > 0 &&
                   (long long)prompt_n * 100 > (long long)n_ctx * g_compact_threshold.load();
    }
    // At the threshold: COMPACT=2 restarts the session, COMPACT=0 leaves the
    // history alone, everything else trims (COMPACT=3 summarizes first).
    if (pressure) {
        int mode = g_compact_mode.load();
        if (mode == 2 && compact_restart_session(prompt_n)) return;
        if (mode == 0) return;
    }
    // T18: snapshot, plan (the LLM call runs without the lock), apply only
    // if the history did not change in the meantime.
    std::vector<mj::Value> snap;
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        snap = g_messages;
    }
    bool summarized = false;
    size_t removed = 0;
    std::vector<mj::Value> planned = compact_plan(snap, prompt_n, std::string(),
                                                  false, summarized, removed);
    if (removed > 0) {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        // T18: adopt only if the history did not change while the summary ran
        // (size + last message: any concurrent append/clear changes one of them)
        bool unchanged = g_messages.size() == snap.size();
        if (unchanged && !snap.empty()) {
            const mj::Value* a = g_messages.back().find("content");
            const mj::Value* b = snap.back().find("content");
            unchanged = (a ? a->as_string() : std::string()) ==
                        (b ? b->as_string() : std::string());
        }
        if (unchanged) {
            g_messages = std::move(planned);
        } else {
            removed = 0; // history changed during the summary: drop the result
        }
    }
    if (removed > 0) {
        push_event({"info", std::string(summarized
            ? "Context limit reached - summarized and dropped "
            : "Context limit reached - dropped ") +
            std::to_string(removed) + " older messages (" +
            std::to_string(g_messages.size()) + " kept)."});
    }
}

// True when a failed request looks like a context-length rejection: the
// server's error text mentions "context" (llama-server, vLLM and friends
// all word it that way).
static bool err_is_context(const std::string& err) {
    std::string lower = err;
    for (auto& c : lower) c = (char)std::tolower((unsigned char)c);
    return lower.find("context") != std::string::npos;
}

// True when the server's error describes a malformed request body (broken
// JSON: missing quote, unbalanced brace/bracket, empty input). llama-server
// reports this as HTTP 400 with an nlohmann parse error - or as HTTP 500
// when the body never reaches the JSON parser - so match on the error text,
// not just the status code.
static bool err_is_malformed_request(const std::string& err) {
    std::string lower = err;
    for (auto& c : lower) c = (char)std::tolower((unsigned char)c);
    static const char* needles[] = {
        "parse_error", "parse error", "invalid_request_error",
        "json.exception", "malformed", "unterminated",
        "missing closing quote", "unexpected end of input",
        "invalid string",
    };
    for (const char* n : needles) {
        if (lower.find(n) != std::string::npos) return true;
    }
    return false;
}

static size_t queue_size() {
    std::lock_guard<std::mutex> l(g_queue_mtx);
    return g_prompt_queue.size();
}

static size_t clear_queue() {
    std::lock_guard<std::mutex> l(g_queue_mtx);
    size_t n = g_prompt_queue.size();
    g_prompt_queue.clear();
    return n;
}

// ---------------------------------------------------------- thinking loop guard
//
// Reads along with the reasoning stream: the reasoning is split into units
// (lines / sentence fragments at ASCII punctuation - byte-safe for UTF-8,
// since continuation bytes are never <= 0x7F) and counted in a sliding
// window. When the same unit (>= kMinUnit chars) shows up kRepeat times or
// more in the window, the model is going in circles: run_chat_turn() cuts
// the stream off and sends the nudge (LLAMA_TUI_LOOP_NUDGE / /set
// LOOP_NUDGE). Threshold via LLAMA_TUI_LOOP_REPEAT / /set LOOP_REPEAT
// (0 = off).
struct ThinkingLoopGuard {
    static constexpr size_t kWindow  = 48;  // units considered at once
    static constexpr size_t kMinUnit = 12;  // ignore fragments shorter than this

    std::string pending;                    // delta tail, not split off yet
    std::vector<std::string> window;        // recent units, oldest first
    std::unordered_map<std::string, int> freq;

    void reset() { pending.clear(); window.clear(); freq.clear(); }

    // Feed one reasoning delta; splits it into units at punctuation.
    void feed(const std::string& delta) {
        pending += delta;
        size_t start = 0;
        for (size_t i = 0; i < pending.size(); i++) {
            char c = pending[i];
            if (c == '\n' || c == '.' || c == '!' || c == '?' || c == ':' || c == ';') {
                push_unit(trim_ws(pending.substr(start, i - start)));
                start = i + 1;
            }
        }
        pending.erase(0, start);
    }

    // True when some unit repeats often enough to count as a loop.
    bool looped() const {
        const int kRepeat = (int)g_loop_repeat.load();
        if (kRepeat < 2) return false; // 0/1 = guard off
        for (const auto& kv : freq) {
            if (kv.second >= kRepeat) return true;
        }
        return false;
    }

private:
    void push_unit(const std::string& u) {
        if (u.size() < kMinUnit) return;
        if (window.size() >= kWindow) {
            auto it = freq.find(window.front());
            if (it != freq.end() && --(it->second) <= 0) freq.erase(it);
            window.erase(window.begin());
        }
        window.push_back(u);
        freq[u]++;
    }
};

// One chat turn: streams the current g_messages until the assistant answers
// without tool calls (or the round limit / abort is hit) and commits the turn
// to the history. The queue loop below calls this once per prompt.
static void run_chat_turn() {
    std::vector<mj::Value> msgs;
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        msgs = g_messages; // includes the user message that started this turn
    }
    long long t_turn_start = now_ms();
    L_INFO("turn start: messages=%zu", msgs.size());
    size_t base = msgs.size();      // index of this turn's first message (moves when trimmed)
    const size_t base0 = base;      // untouched original: the commit path needs it
    // T05: self-healing drops work on this COPY (msgs) only. The committed
    // history (g_messages) is replaced with the healed copy only when a
    // retry actually succeeds - a permanent 400 then leaves the history
    // byte-identical instead of eating it message by message.
    bool healed = false;
    bool completed = false;
    std::string fail_reason;
    int last_prompt_n = 0;
    int ctx_retries = 0;            // forced trims after server-side context errors
    // Message drops after bad-request (400) errors. A TURN-WIDE total that is
    // NOT reset by successful rounds: a server that persistently rejects the
    // image-bearing request makes the model re-issue the same tool call, and
    // each drop/retry cycle then looks like a "fresh" success - resetting the
    // counter here looped forever (drop tool result -> model calls read_image
    // again -> 400 again -> ...) until the tool-round limit.
    int req_drops = 0;

    // live stats for the perf thread
    g_generating = false;
    g_live_chunks = 0;

    // Stream-derived stats for this turn (perf bar idle display). Everything
    // comes from the OpenAI stream itself: the usage counters of the final
    // chunk (stream_options include_usage), the timings object and the
    // streamed chunks - no /metrics involved.
    long long turn_prompt_tokens = 0;      // usage.prompt_tokens
    long long turn_completion_tokens = 0;  // usage.completion_tokens
    unsigned long long turn_chunks = 0;    // streamed delta chunks (fallback count)
    long long turn_first_chunk_ms = 0;
    long long turn_last_chunk_ms = 0;
    double turn_pred_per_second = -1;      // timings.predicted_per_second, if sent
    double turn_prompt_per_second = -1;    // timings.prompt_per_second, if sent

    // Thinking-loop guard state (see ThinkingLoopGuard above).
    ThinkingLoopGuard loop_guard;
    int loop_nudges = 0; // nudges sent this turn (bounded, so a stubborn loop ends)

    for (int round = 1; ; round++) {
        loop_guard.reset(); // fresh window for every round
        if (g_abort.load()) { fail_reason = "aborted"; break; }
        if (round > g_max_tool_rounds) {
            push_event({"info", "Tool round limit (" + std::to_string(g_max_tool_rounds) +
                ") reached - stopping."});
            // keep the history well-formed: it has to end with an assistant message
            msgs.push_back(make_assistant("(Stopped: tool round limit reached.)"));
            completed = true;
            break;
        }

        // Compaction between tool rounds: a long agentic turn can outgrow
        // the context without ever reaching the end-of-turn check. Trim the
        // working set and the committed history together, so the next request
        // - and later turns - actually see the smaller history.
        if (round > 1 && last_prompt_n > 0) {
            size_t removed = 0;
            size_t kept_from = base;
            {
                std::lock_guard<std::mutex> l(g_msg_mtx);
                removed = trim_messages(msgs, last_prompt_n, false, &kept_from);
                if (removed > 0) trim_messages(g_messages, last_prompt_n, false);
            }
            if (removed > 0) {
                // T08: the cut is explicit now, not derived from sizes - the
                // old base = msgs.size() - new_count was wrong whenever the
                // trim cut into the current turn (lost or duplicated at commit).
                base = kept_from;
            push_event({"info", "Context pressure - dropped " + std::to_string(removed) +
                    " older messages mid-turn."});
            }
        }

        // Pre-send invariant: a self-healing drop can leave the history
        // ending with an assistant(tool_calls) message (its tool results were
        // dropped) - llama-server rejects that with "Cannot continue ...".
        // Remove the dangling message here so the round does not burn a retry
        // on the known 400.
        bool dropped_dangling = false;
        {
            std::lock_guard<std::mutex> l(g_msg_mtx);
            size_t before = msgs.size();
            while (msgs.size() > 1 && msg_has_tool_calls(msgs.back())) msgs.pop_back();
            dropped_dangling = msgs.size() < before;
            base = std::min(base, msgs.size());
        }
        if (dropped_dangling) {
            healed = true;
            push_event({"info", "Dropped dangling assistant message "
                "(tool_calls without tool results) before sending."});
        }

        // snapshot of the server info for this round
        std::string model;
        std::vector<mj::Value> tools;
        std::string url = get_url();
        {
            std::lock_guard<std::mutex> l(g_state_mtx);
            model = g_model;
            tools = g_tools;
        }

        mj::Value req = mj::mkObj();
        req["model"] = mj::mkStr(model);
        mj::Value marr = mj::mkArr();
        // Scrub media markers from every outgoing message: a marker in the
        // text without a matching image is a permanent 400 "Failed to
        // tokenize prompt" (llama.cpp #27249) - e.g. from a /props tool
        // result that quoted the server's own media_marker.
        for (auto& m : msgs) {
            scrub_msg_media_markers(m);
            marr.push(m);
        }
        req["messages"] = marr;
        // Debug: dump every request to LLAMA_TUI_DEBUG_REQUESTS (one JSON
        // object per line) to see exactly what the model is fed.
        std::string dbg = env_get("LLAMA_TUI_DEBUG_REQUESTS"); // T17
        if (!dbg.empty()) {
            if (FILE* df = std::fopen(dbg.c_str(), "a")) {
                std::string line = mj::dump(req);
                std::fwrite(line.data(), 1, line.size(), df);
                std::fputc('\n', df);
                std::fclose(df);
            }
        }
        req["stream"] = mj::mkBool(true);
        // Ask for the usage counters in a final stream chunk.
        mj::Value so = mj::mkObj();
        so["include_usage"] = mj::mkBool(true);
        req["stream_options"] = so;
        if (!tools.empty()) {
            mj::Value tarr = mj::mkArr();
            for (const auto& t : tools) tarr.push(t);
            req["tools"] = tarr;
        }

        std::string content;
        std::string reasoning;
        std::vector<ToolCall> calls;
        mj::Value timings;
        std::string err;
        long status = 0;

        // counts every streamed chunk for the live tokens/s display and
        // tracks the turn's wall-clock window for the final summary
        auto note_chunk = [&]() {
            if (!g_generating.exchange(true)) {
                g_live_chunks = 0;
                g_live_start_ms = now_ms();
            }
            g_live_chunks.fetch_add(1);
            turn_chunks++;
            long long t = now_ms();
            if (turn_first_chunk_ms == 0) turn_first_chunk_ms = t;
            turn_last_chunk_ms = t;
        };

        // Set when the loop guard trips: ends the stream like an abort, but
        // is handled as a nudge round below instead of a failed request.
        bool loop_break = false;
        // T11: an error object mid-stream (data: {"error": ...}) used to be
        // ignored - the turn counted as successful with an empty answer.
        std::string stream_error;
        bool saw_done = false;
        bool saw_finish = false; // any delta carrying a finish_reason

        bool ok = http_sse(url + "/v1/chat/completions", mj::dump(req), auth_headers(),
                           [&]() { return g_abort.load() || loop_break; },
                           [&](const std::string& payload) {
                               if (payload == "[DONE]") { saw_done = true; return; }
                               mj::Value v;
                               try {
                                   v = mj::parse(payload);
                               } catch (...) {
                                   return;
                               }
                               // T11: error object mid-stream -> fail the round
                               if (const mj::Value* e = v.find("error")) {
                                   if (e->is_object()) {
                                       if (const mj::Value* m = e->find("message")) {
                                           if (m->is_string()) stream_error = m->str;
                                       }
                                   } else if (e->is_string()) {
                                       stream_error = e->str;
                                   }
                                   if (stream_error.empty()) stream_error = "server error in stream";
                                   loop_break = true;
                                   return;
                               }
                               // timings may also arrive in separate final chunks
                               if (const mj::Value* t = v.find("timings")) {
                                   if (!t->is_null()) timings = *t;
                               }
                               // usage counters arrive in a final chunk with
                               // empty choices (stream_options include_usage)
                               if (const mj::Value* u = v.find("usage")) {
                                   if (u->is_object()) {
                                       if (const mj::Value* pt = u->find("prompt_tokens")) {
                                           if (pt->is_number()) turn_prompt_tokens = mj::clamp_ll(pt->as_number());
                                       }
                                       if (const mj::Value* ct = u->find("completion_tokens")) {
                                           if (ct->is_number()) turn_completion_tokens = mj::clamp_ll(ct->as_number());
                                       }
                                   }
                               }
                               const mj::Value* ch = v.find("choices");
                               if (!ch || !ch->is_array() || ch->arr.empty()) return;
                               const mj::Value& c = ch->arr[0];
                               if (const mj::Value* fr = c.find("finish_reason")) {
                                   if (fr->is_string() && !fr->str.empty()) saw_finish = true;
                               }
                               const mj::Value* d = c.find("delta");
                               if (!d) return;
                               if (const mj::Value* dc = d->find("content")) {
                                   if (dc->is_string() && !dc->str.empty()) {
                                       content += dc->str;
                                       note_chunk();
                                       push_event({"delta", dc->str});
                                   }
                               }
                               if (const mj::Value* rc = d->find("reasoning_content")) {
                                   if (rc->is_string() && !rc->str.empty()) {
                                       reasoning += rc->str;
                                       note_chunk();
                                       push_event({"reasoning", rc->str});
                                       // Loop guard: watch the reasoning for repetition.
                                       loop_guard.feed(rc->str);
                                       if (!loop_break && loop_nudges < 3 && loop_guard.looped()) {
                                           loop_break = true;
                                       }
                                   }
                               }
                               if (const mj::Value* tcs = d->find("tool_calls")) {
                                   if (!tcs->is_array()) return;
                                   for (const auto& tc : tcs->arr) {
                                       int idx = 0;
                                       if (const mj::Value* ix = tc.find("index")) {
                                           idx = mj::clamp_i(ix->as_number());
                                       }
                                       if (idx < 0) idx = (int)calls.size();
                                       if (idx > 256) continue; // sanity limit
                                       while ((int)calls.size() <= idx) calls.emplace_back();
                                       ToolCall& slot = calls[(size_t)idx];
                                       if (const mj::Value* id = tc.find("id")) {
                                           if (id->is_string()) slot.id = id->str;
                                       }
                                       if (const mj::Value* fn = tc.find("function")) {
                                           if (const mj::Value* nm = fn->find("name")) {
                                               if (nm->is_string()) slot.name = nm->str;
                                           }
                                           if (const mj::Value* ar = fn->find("arguments")) {
                                               if (ar->is_string()) slot.args += ar->str;
                                           }
                                       }
                                   }
                               }
                           },
                           err, status, "POST", &saw_done);

        // T11: a mid-stream error object fails the round with its message;
        // a stream that ended without [DONE] is reported as truncated.
        if (!stream_error.empty()) {
            err = stream_error;
            ok = false;
        } else if (ok && !saw_done && !saw_finish &&
                   !g_abort.load() && !loop_break) {
            // T11: no [DONE] AND no finish_reason - the stream was cut.
            err = "Stream ended without [DONE] (truncated)";
            ok = false;
        }

        // Thinking loop detected: the stream was cut off on purpose. Keep the
        // (looped) reasoning in the history, then tell the model to stop
        // thinking and work, and continue with a fresh round. (A mid-stream
        // error object also sets loop_break to cut the stream, but that is
        // handled as a failed round below, not as a nudge.)
        if (loop_break && stream_error.empty()) {
            loop_nudges++;
            push_event({"info", "Thinking loop detected (" +
                std::to_string(loop_nudges) + "/3) - reasoning cut off, nudging the model."});
            mj::Value am = make_assistant(content);
            if (!reasoning.empty()) am["reasoning_content"] = mj::mkStr(reasoning);
            msgs.push_back(am);
            // System role, not user: as a user message the model counts the
            // nudge as "the user repeating themselves"; as system it is just
            // an instruction. Never stack identical nudges: a turn can nudge
            // up to 3 times and the nudges stay in the history - several
            // identical system messages read to the model like the user
            // resending the same message. Drop any earlier identical nudge.
            std::string nudge = get_loop_nudge();
            for (size_t i = msgs.size(); i-- > 0;) {
                const mj::Value* rr = msgs[i].find("role");
                const mj::Value* cc = msgs[i].find("content");
                if (rr && rr->is_string() && rr->str == "system" &&
                    cc && cc->is_string() && cc->str == nudge) {
                    msgs.erase(msgs.begin() + (long)i);
                    break;
                }
            }
            mj::Value um = mj::mkObj();
            um["role"] = mj::mkStr("system");
            um["content"] = mj::mkStr(nudge);
            msgs.push_back(um);
            continue;
        }

        if (!ok) {
            // Context exhausted on the server side: drop old messages from
            // the working set and retry the round instead of giving up.
            if (err_is_context(err) && ctx_retries < 3 && msgs.size() > 2) {
                ctx_retries++;
                size_t removed = 0;
                size_t kept_from = base;
                {
                    std::lock_guard<std::mutex> l(g_msg_mtx);
                    removed = trim_messages(msgs, last_prompt_n, true, &kept_from);
                    if (removed > 0) trim_messages(g_messages, last_prompt_n, true);
                }
                if (removed > 0) {
                    base = kept_from; // T08: explicit cut, see above
                    push_event({"info", "Context exhausted - dropped " +
                        std::to_string(removed) + " older messages, retrying."});
                    continue;
                }
            }
            // Bad request (HTTP 400, or a parse error the server reports as
            // 5xx): the server rejects the request itself - usually a message
            // in the history it cannot parse (a broken tool result, an
            // interrupted-turn artifact, malformed JSON with a missing quote
            // or unbalanced brace, ...). Such an error is permanent:
            // retrying sends the same poison and fails the same way, leaving
            // the session broken until /clear. Heal instead: drop the newest
            // message (the poison is usually the most recent one) and retry
            // the round.
            // llama-server's specific complaint about a dangling
            // assistant(tool_calls) as the last message: drop that message
            // directly instead of wasting a retry on it.
            bool dangling_tc =
                err.find("Cannot continue an assistant message") != std::string::npos ||
                err.find("cannot continue an assistant message") != std::string::npos;
            // T05: heal ONLY parse/tokenize-shaped errors. A plain 400 that
            // is not a parse error (unknown model, unsupported parameter,
            // rate limit, ...) is a request problem, not history poison -
            // dropping messages for it just eats the history.
            bool bad_request = dangling_tc || err_is_malformed_request(err);
            if (bad_request && req_drops < 8 && msgs.size() > 1) {
                req_drops++;
                healed = true;
                {
                    std::lock_guard<std::mutex> l(g_msg_mtx);
                    if (dangling_tc) {
                        while (msgs.size() > 1 && msg_has_tool_calls(msgs.back())) {
                            msgs.pop_back();
                        }
                    } else {
                        msgs.pop_back();
                    }
                    base = std::min(base, msgs.size());
                }
                std::string why = err.empty() ? ("HTTP " + std::to_string(status))
                                              : utf8_truncate(err, 160);
                push_event({"warn", "Server rejected the request (" + why +
                    ") - dropped the newest message, retrying (" +
                    std::to_string(req_drops) + "/8)."});
                continue;
            }
            fail_reason = g_abort.load() ? "aborted"
            : (err.empty() ? ("HTTP " + std::to_string(status)) : err);
            if (g_abort.load()) {
                push_event({"error", "Generation aborted."});
            } else {
                push_event({"error", "Request failed: " + fail_reason});
            }
            break;
        }
        if (g_abort.load()) { fail_reason = "aborted"; break; }

        // fill in missing ids/arguments
        for (size_t k = 0; k < calls.size(); k++) {
            if (calls[k].id.empty()) {
                calls[k].id = "call_" + std::to_string(round) + "_" + std::to_string(k);
            }
            if (calls[k].args.empty()) calls[k].args = "{}";
        }

        // assistant message into history
        mj::Value am = make_assistant(content);
        if (!reasoning.empty()) am["reasoning_content"] = mj::mkStr(reasoning);
        if (!calls.empty()) {
            mj::Value tca = mj::mkArr();
            for (const auto& tc : calls) {
                mj::Value e = mj::mkObj();
                e["id"] = mj::mkStr(tc.id);
                e["type"] = mj::mkStr("function");
                mj::Value fn = mj::mkObj();
                fn["name"] = mj::mkStr(tc.name);
                fn["arguments"] = mj::mkStr(tc.args);
                e["function"] = fn;
                tca.push(e);
            }
            am["tool_calls"] = tca;
        }
        msgs.push_back(am);

        if (!timings.is_null()) {
            if (const mj::Value* pn = timings.find("prompt_n")) {
                if (pn->is_number()) last_prompt_n = mj::clamp_i(pn->as_number());
            }
        }
        {
            // usage.prompt_tokens is the reliable prompt size; without it
            // (servers that send no timings object) compaction would never
            // trigger - the larger of the two counts wins. Kept outside the
            // timings check: many servers send usage but no timings, and then
            // mid-turn compaction used to stay dead.
            if (turn_prompt_tokens > last_prompt_n) last_prompt_n = (int)turn_prompt_tokens;
            if (const mj::Value* pps = timings.find("predicted_per_second")) {
                if (pps->is_number()) turn_pred_per_second = pps->as_number();
            }
            if (const mj::Value* prs = timings.find("prompt_per_second")) {
                if (prs->is_number()) turn_prompt_per_second = prs->as_number();
            }
        }

        if (calls.empty()) {
            completed = true;
            break;
        }

        // execute tools via POST /tools (no confirmation - by design)
        for (const auto& tc : calls) {
            push_event({"tool", tc.name + (tc.args == "{}" ? "" : " " + tc.args)});
            g_chat_tool_calls.fetch_add(1);

            std::string result;
            mj::Value params;
            std::string perr;
            std::vector<mj::Value> imgs; // image_url parts (read_image)
            try {
                params = mj::parse(tc.args);
                if (!params.is_object()) perr = "arguments must be a JSON object";
            } catch (const std::exception& ex) {
                perr = ex.what();
            }
            if (!perr.empty()) {
                // let the model see the problem and retry instead of running with empty params
                result = "Error: invalid tool arguments (" + perr +
                "). Call the tool again with a valid JSON object.";
            } else {
                // Skills (skills_list/skills_read) and read_image are handled
                // client-side inside call_tool; everything else is a plain
                // POST /tools. read_image hands images back via the out-param.
                result = call_tool(url, tc.name, params, &imgs);
            }
            // Tool output can quote the server's media_marker (e.g. an agent
            // curling /props): scrub it here so the marker never enters the
            // history and wedges every later request (llama.cpp #27249).
            result = scrub_media_markers(result);
            if (result.size() > 4000) {
                result = utf8_truncate(result, 4000) + " ... (truncated)";
            }
            push_event({"toolres", result + (imgs.empty() ? std::string() :
                " (+" + std::to_string(imgs.size()) + " image)")});

            mj::Value tm = mj::mkObj();
            tm["role"] = mj::mkStr("tool");
            tm["tool_call_id"] = mj::mkStr(tc.id);
            if (!imgs.empty()) {
                // Multimodal tool result: text + image_url parts, the format
                // llama-server's OpenAI API expects (vision model w/ mmproj).
                mj::Value carr = mj::mkArr();
                mj::Value tp = mj::mkObj();
                tp["type"] = mj::mkStr("text");
                tp["text"] = mj::mkStr(result);
                carr.push(tp);
                for (const auto& im : imgs) carr.push(im);
                tm["content"] = carr;
            } else {
                tm["content"] = mj::mkStr(result);
            }
            msgs.push_back(tm);
        }
    }

    // Commit the turn to the history. The size check guards against /clear
    // having emptied the history underneath this turn (then the epoch check
    // in the queue loop stops the batch and the turn is simply dropped).
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        bool produced = completed || msgs.size() > base;
        if (healed && produced && !g_messages.empty()) {
            // A drop was followed by a successful round: commit the healed
            // working set wholesale - it is the full history (minus the
            // dropped poison) plus this turn's messages. The empty check
            // guards against /clear having emptied the history mid-turn.
            g_messages = msgs;
        } else if (produced && g_messages.size() >= base) {
            if (!completed) {
                // some rounds (with tool results) happened before the failure: keep them
                // and close the turn so the history stays well-formed. Keep the
                // reason short - the full error is on screen, and a 2 KB server
                // error blob in the history is resent with every request.
                std::string reason = fail_reason;
                if (reason.size() > 200) reason = utf8_truncate(reason, 200) + " ...";
                msgs.push_back(make_assistant("[Generation interrupted: " + reason + "]"));
            }
            g_messages.insert(g_messages.end(), msgs.begin() + (long)base, msgs.end());
        } else if (g_messages.size() == (healed ? base0 : base) &&
                   (healed ? base0 : base) > 0) {
            // nothing was produced: drop the dangling user message. With a
            // failed heal the committed history was never touched, so the
            // comparison uses the ORIGINAL turn base.
            g_messages.pop_back();
            if (!g_abort.load()) {
                push_event({"info", "Message not kept in history (press ↑ to edit and resend)."});
            }
        }
    }

    // keep long sessions within the context window
    if (last_prompt_n > 0) trim_history_if_needed(last_prompt_n);

    // Perf bar idle display: a summary of this turn, derived entirely from
    // the stream (usage counters, timings, chunk timing). Stays on the bar
    // until the next turn overwrites it.
    if (turn_chunks > 0 || turn_completion_tokens > 0) {
        long long tokens = (turn_completion_tokens > 0)
                         ? turn_completion_tokens : (long long)turn_chunks;
        double tps = turn_pred_per_second;
        if (tps <= 0 && turn_last_chunk_ms > turn_first_chunk_ms) {
            tps = (double)tokens * 1000.0 / (double)(turn_last_chunk_ms - turn_first_chunk_ms);
        }
        L_INFO("turn end: completed=%d reason=%s tokens=%lld prompt_tokens=%lld chunks=%llu tps=%.1f duration=%lldms",
               completed ? 1 : 0, fail_reason.c_str(), tokens, turn_prompt_tokens,
               turn_chunks, tps, now_ms() - t_turn_start);
        g_turn_count.fetch_add(1);
        g_chat_tokens += (turn_prompt_tokens > 0 ? turn_prompt_tokens : 0) +
                         (turn_completion_tokens > 0 ? turn_completion_tokens : 0);
        std::string s = "last: " + std::to_string(tokens) + " tok";
        if (tps > 0) {
            char buf[32];
            snprintf(buf, sizeof(buf), " · %.1f t/s", tps);
            s += buf;
        }
        if (turn_prompt_tokens > 0) {
            s += " · prompt " + std::to_string(turn_prompt_tokens);
            if (turn_prompt_per_second > 0) {
                char buf[32];
                snprintf(buf, sizeof(buf), " tok @ %.1f t/s", turn_prompt_per_second);
                s += buf;
            }
        }
        push_event({"perf", s});
    }
}

// Context-threshold session restart (COMPACT=2): the model documents the
// project state (COMPACT_PROMPT, agentic round with tools), then
// writes a short continuation prompt; llama-tui clears the session and runs a
// fresh turn with that prompt. Returns false when the model produced no
// prompt (then the caller falls back to plain trimming).
static bool compact_restart_session(int prompt_n) {
    (void)prompt_n;
    std::vector<mj::Value> hist;
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        hist = g_messages;
    }
    if (hist.empty()) return false;
    g_compact_in_restart = true;
    // T07: RAII guard - the flag must come back down on EVERY exit path:
    // the empty-continuation fallback below returns false early, and a
    // throwing run_chat_turn() would leave the flag set, disabling
    // compaction for the rest of the session.
    struct Guard { ~Guard() { g_compact_in_restart = false; } } guard;
    push_event({"info", "Context threshold - documenting state ..."});

    // 1. documentation round: full agentic turn with the COMPACT_PROMPT
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        mj::Value m = mj::mkObj();
        m["role"] = mj::mkStr("user");
        m["content"] = mj::mkStr(compact_prompt());
        g_messages.push_back(m);
    }
    run_chat_turn();

    // 2. continuation prompt: one non-streaming request over the new history
    std::vector<mj::Value> snap;
    std::string model;
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        snap = g_messages;
    }
    {
        std::lock_guard<std::mutex> l(g_state_mtx);
        model = g_model;
    }
    std::string resume;
    {
        mj::Value req = mj::mkObj();
        req["model"] = mj::mkStr(model);
        mj::Value marr = mj::mkArr();
        for (const auto& m : snap) marr.push(m);
        mj::Value um = mj::mkObj();
        um["role"] = mj::mkStr("user");
        um["content"] = mj::mkStr(compact_resume_prompt());
        marr.push(um);
        req["messages"] = marr;
        req["stream"] = mj::mkBool(false);
        // T19: SSE_TIMEOUT, not TOOL_TIMEOUT (see llm_summarize)
        HttpResult r = http_request(get_url() + "/v1/chat/completions", "POST",
                                    mj::dump(req), auth_headers(), http_sse_deadline(),
                                    is_aborted, kHttpJsonBodyCap);
        if (r.ok()) {
            try {
                mj::Value v = mj::parse(r.body);
                const mj::Value* ch = v.find("choices");
                if (ch && ch->is_array() && !ch->arr.empty()) {
                    const mj::Value* m = ch->arr[0].find("message");
                    if (m) {
                        if (const mj::Value* c = m->find("content")) {
                            if (c->is_string()) resume = c->str;
                        }
                    }
                }
            } catch (...) {}
        }
    }
    if (resume.empty()) {
        push_event({"warn", "Continuation prompt empty - falling back to trimming."});
        return false;
    }

    // 3. fresh session with the new prompt (keep a leading system message)
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        mj::Value sys;
        bool have_sys = false;
        if (!g_messages.empty()) {
            const mj::Value* r = g_messages[0].find("role");
            have_sys = r && r->is_string() && r->str == "system";
            if (have_sys) sys = g_messages[0];
        }
        g_messages.clear();
        if (have_sys) g_messages.push_back(sys);
        mj::Value m = mj::mkObj();
        m["role"] = mj::mkStr("user");
        m["content"] = mj::mkStr(resume);
        g_messages.push_back(m);
        reset_chat_stats();
    }
    push_event({"info", "Session restarted - continuing with: " +
                 utf8_truncate(resume, 120)});
    run_chat_turn();
    return true; // guard resets g_compact_in_restart
}

// The worker loop. A turn started by ENTER (queued == false) runs the current
// history first; a turn started by /run (queued == true) goes straight to the
// queue. After that, the queue is drained: every queued prompt starts a new
// chat - the history is reset (a leading system message is kept) so each
// prompt runs with a free context. The loop ends when the queue is empty,
// CTRL+C was pressed (the UI thread then kills the whole queue) or /clear
// reset everything (epoch change).
static void chat_worker_run(bool queued) {
    const unsigned long long epoch0 = g_clear_epoch.load();
    bool ran_any = false;

    // Plain message turn: the user message is already in g_messages.
    if (!queued) {
        {
            std::lock_guard<std::mutex> l(g_msg_mtx);
            if (g_messages.empty()) return;
        }
        run_chat_turn();
        ran_any = true;
        if (g_abort.load()) return;
        if (g_clear_epoch.load() != epoch0) return;
    }

    for (;;) {
        std::string next;
        {
            std::lock_guard<std::mutex> l(g_queue_mtx);
            if (g_prompt_queue.empty()) break;
            next = g_prompt_queue.front();
            g_prompt_queue.pop_front();
        }
        if (ran_any) push_event({"info", "── new chat (fresh context) ──"});
        L_INFO("queue: running: %s", next.c_str());
        {
            std::lock_guard<std::mutex> l(g_msg_mtx);
            // fresh context: drop everything, keep a leading system message
            mj::Value sys;
            bool have_sys = false;
            if (!g_messages.empty()) {
                const mj::Value* r = g_messages[0].find("role");
                if (r && r->is_string() && r->str == "system") {
                    sys = g_messages[0];
                    have_sys = true;
                }
            }
            g_messages.clear();
            if (have_sys) g_messages.push_back(sys);
            mj::Value msg = mj::mkObj();
            msg["role"] = mj::mkStr("user");
            msg["content"] = mj::mkStr(next);
            g_messages.push_back(msg);
            reset_chat_stats();
        }
        push_event({"info", "You: " + next});
        run_chat_turn();
        ran_any = true;
        if (g_abort.load()) break;                  // CTRL+C killed the queue
        if (g_clear_epoch.load() != epoch0) break;  // /clear reset everything
    }
}

static void chat_worker(bool queued) {
    try {
        chat_worker_run(queued);
    } catch (const std::exception& ex) {
        push_event({"error", std::string("Internal error: ") + ex.what()});
    } catch (...) {
        push_event({"error", "Internal error"});
    }
    push_event({"done", ""});
    g_generating = false;
    g_busy = false;
    // Clear the abort flag once the turn is over (it was set by Ctrl+C), so
    // later commands and the next turn are not affected by it.
    g_abort = false;
}

// ---------------------------------------------------------------- help

struct HelpEntry {
    const char* key;
    const char* desc;
};

static const HelpEntry kHelpCommands[] = {
    {"/help",     "show help"},
    {"/tools",    "list MCP servers; /tools <server> <tool> calls a tool"},
    {"/mcp",      "MCP servers from mcp.json: /mcp lists them, /mcp <server> their tools, /mcp reload re-reads"},
    {"/props",    "show props"},
    {"/connect",  "reconnect, optionally to a new URL: /connect http://host:port"},
    {"/set",      "override a setting at runtime: /set MAX_TOOL_ROUNDS=123"},
    {"/run",      "queue a prompt: /run <prompt> (each runs in a fresh chat); a multi-line paste queues one prompt per line"},
    {"/queue",    "list queued prompts; /queue rm <n> removes one"},
    {"/img",      "attach an image to the next message: /img [filter] (selector), /img <path>, /img clear"},
    {"/save",     "save the chat to chats/<date>/ as .md + resumable .json state (/save X: last X messages, /save X code: last X code blocks)"},
    {"/compact",  "compact the history now (/compact <focus>: with COMPACT=3 the summary focuses on <focus>); COMPACT: 0 overflow only, 1 simple, 2 intelligent session restart via COMPACT_PROMPT + COMPACT_RESUME (default), 3 LLM auto-compaction"},
    {"/load",     "resume a session: /load <path to a chat .json or .md export> (also: --load at startup)"},
    {"/clear",    "delete chat history, queue and screen; re-load .env, mcp.json and CLAUDE.md/AGENTS.md like a fresh start"},
    {"/quit",     "exit the app"},
    {"//text",    "send a message that starts with a slash (\"/text\")"},
};

static const HelpEntry kHelpKeys[] = {
    {"ENTER",               "send message"},
    {"CTRL+C",              "abort the current processing and clear the queue"},
    {"CTRL+D",              "exit the app (when the input line is empty)"},
    {"←/→",                 "move cursor in the input line"},
    {"↑/↓",                 "previous/next input (history)"},
    {"HOME/END, CTRL+A/E",  "cursor to start/end of input"},
    {"CTRL+K/U/W",          "delete to end / clear line / delete word"},
    {"DEL",                 "delete codepoint at cursor"},
    {"PGUP/PGDN",           "scroll the chat"},
    {"CTRL+L",              "redraw the screen"},
    {"(paste)",             "multi-line paste stays one message (newline shown as ¶); a paste starting with /run queues one prompt per line"},
};

static std::string help_row(const HelpEntry& e) {
    return "  " + pad_width(e.key, 22) + e.desc;
}

// ---------------------------------------------------------------- commands

// Parse a /set value as a non-negative integer. Returns false if the value is
// not a plain integer (no trailing junk) or negative.
static bool parse_set_long(const std::string& s, long& out) {
    if (s.empty()) return false;
    const char* start = s.c_str();
    char* end = nullptr;
    long n = std::strtol(start, &end, 10);
    if (end == start || *end != '\0' || n < 0) return false;
    out = n;
    return true;
}

// Show all settings and their current values (used when /set has no argument).
static void show_settings() {
    add_line("Settings (change with /set NAME=value):", 33, true);
    add_line("  URL             = " + get_url(), 36);
    {
        std::lock_guard<std::mutex> l(g_api_key_mtx);
        add_line("  API_KEY         = " + (g_api_key.empty() ? std::string("(none)") : std::string("(set)")), 36);
    }
    add_line("  HTTP_TIMEOUT    = " + std::to_string(g_http_timeout.load()) + " s", 36);
    add_line("  TOOL_TIMEOUT    = " + std::to_string(g_tool_timeout.load()) + " s", 36);
    add_line("  TOOL_READ_KB    = " + std::to_string(g_tool_read_kb.load()) + " KB", 36);
    add_line("  TOOL_WRITE_KB   = " + std::to_string(g_tool_write_kb.load()) + " KB", 36);
    add_line("  IMAGE_KB        = " + std::to_string(g_image_kb.load()) + " KB", 36);
    add_line("  MAX_TOOL_ROUNDS = " + std::to_string(g_max_tool_rounds.load()), 36);
    add_line("  CONTEXT_SIZE    = " +
             (g_context_size.load() > 0
                  ? std::to_string(g_context_size.load()) + " tokens (fallback when /props reports no n_ctx)"
                  : std::string("(no fallback: from /props only)")), 36);
    // The COMPACT settings stay together: mode, threshold, then the prompts.
    add_line(std::string("  COMPACT         = ") + compact_mode_name(), 36);
    add_line("  COMPACT_THRESHOLD = " + std::to_string(g_compact_threshold.load()) +
             " % of the context window", 36);
    {
        std::lock_guard<std::mutex> l(g_compact_prompt_mtx);
        add_line("  COMPACT_PROMPT  = " + utf8_truncate(g_compact_prompt, 60) + "...", 36);
        add_line("  COMPACT_RESUME  = " + utf8_truncate(g_compact_resume_prompt, 60) + "...", 36);
    }
    add_line("  CONNECT_TIMEOUT = " + std::to_string(http_connect_timeout()) + " s", 36);
    add_line("  SSE_TIMEOUT     = " + std::to_string(http_sse_deadline()) + " s", 36);
    add_line("  SCROLLBACK      = " + std::to_string(g_scrollback.load()) +
             (g_scrollback.load() == 0 ? " (unlimited)" : " lines"), 36);
    add_line("  LOOP_REPEAT     = " + std::to_string(g_loop_repeat.load()) +
             (g_loop_repeat.load() < 2 ? " (off)" : ""), 36);
    add_line("  LOOP_NUDGE       = " + get_loop_nudge(), 36);
    std::string ca = http_ca_bundle();
    add_line("  CA_BUNDLE       = " + (ca.empty() ? std::string("(auto)") : ca), 36);
    add_line("  INSECURE        = " + std::string(http_insecure() ? "on" : "off"), 36);
}

// /set NAME=value - override a setting at runtime. NAME may carry the
// LLAMA_TUI_ prefix and is case-insensitive. Numeric settings take effect on
// the next use; URL reconnects; API_KEY applies to the next request.
static void handle_set(const std::string& arg) {
    if (arg.empty()) { show_settings(); return; }
    size_t eq = arg.find('=');
    if (eq == std::string::npos) {
        add_line("Usage: /set NAME=value (e.g. /set MAX_TOOL_ROUNDS=123)", 33);
        show_settings();
        return;
    }
    std::string name = trim_ws(arg.substr(0, eq));
    std::string value = trim_ws(arg.substr(eq + 1));
    // Normalize: uppercase, then drop an optional LLAMA_TUI_ prefix.
    for (auto& c : name) c = (char)std::toupper((unsigned char)c);
    if (name.size() > 10 && name.compare(0, 10, "LLAMA_TUI_") == 0) name = name.substr(10);

    if (name == "URL") {
        if (g_busy.load()) { add_line("Busy - please wait for the current response.", 33); return; }
        // Same normalization/validation as /connect.
        std::string url = value;
        if (scheme_len(url) == 0) url = "http://" + url;
        while (url.size() > 1 && url.back() == '/') url.pop_back();
        size_t sl = scheme_len(url);
        bool bad = sl == 0 || url.size() <= sl;
        for (size_t i = sl; i < url.size() && !bad; i++) {
            unsigned char c = (unsigned char)url[i];
            if (c <= 0x20 || c == 0x7F) bad = true;
        }
        if (bad) { add_line("Invalid URL: " + value + " (only http:// and https:// are supported)", 31); return; }
        set_url(url);
        add_line("URL set to " + url, 32);
        add_line("Connecting to " + url + " ...", 90);
        start_connect(false);
        return;
    }
    if (name == "API_KEY") {
        std::lock_guard<std::mutex> l(g_api_key_mtx);
        g_api_key = value;
        add_line(value.empty() ? "API_KEY cleared" : "API_KEY set", 32);
        return;
    }

    if (name == "LOOP_NUDGE") { // string setting, not numeric
        std::lock_guard<std::mutex> l(g_nudge_mtx);
        g_loop_nudge = value.empty() ? std::string(kDefaultLoopNudge) : value;
        add_line("LOOP_NUDGE = " + g_loop_nudge, 32);
        return;
    }
    if (name == "CA_BUNDLE") { // string setting: PEM bundle path, empty = auto
        http_set_ca_bundle(value);
        add_line(value.empty() ? "CA_BUNDLE = (auto)" : "CA_BUNDLE = " + value, 32);
        return;
    }

    if (name == "COMPACT_PROMPT" || name == "COMPACT_RESUME") {
        std::lock_guard<std::mutex> l(g_compact_prompt_mtx);
        if (name == "COMPACT_PROMPT") g_compact_prompt = value;
        else g_compact_resume_prompt = value;
        add_line(name + " updated (" + std::to_string(value.size()) + " chars)", 32);
        return;
    }
    if (name == "COMPACT") { // 0 = overflow only, 1 = simple, 2 = restart, 3 = llm summary
        long n;
        if (!parse_set_long(value, n) || n < 0 || n > 3) {
            add_line("Invalid value for COMPACT: '" + value +
                     "' (expected 0=overflow only, 1=simple, 2=restart, 3=llm summary)", 31); // names shown via compact_mode_name()
            return;
        }
        g_compact_mode = (int)n;
        add_line("COMPACT = " + std::to_string(n) + " (" + compact_mode_name() + ")", 32);
        return;
    }

    bool numeric = (name == "HTTP_TIMEOUT" || name == "TOOL_TIMEOUT" || name == "TOOL_READ_KB" ||
                    name == "TOOL_WRITE_KB" || name == "IMAGE_KB" || name == "MAX_TOOL_ROUNDS" ||
                    name == "CONNECT_TIMEOUT" || name == "SSE_TIMEOUT" || name == "SCROLLBACK" ||
                    name == "LOOP_REPEAT" || name == "INSECURE" ||
                    name == "CONTEXT_SIZE" || name == "COMPACT_THRESHOLD");
    if (!numeric) { add_line("Unknown setting: " + name + " (see /help)", 31); return; }

    // SCROLLBACK and LOOP_REPEAT accept 0 (unlimited / guard off);
    // INSECURE accepts 0/1.
    long min_val = (name == "SCROLLBACK" || name == "LOOP_REPEAT" ||
                    name == "INSECURE" || name == "CONTEXT_SIZE" ||
                    name == "COMPACT_THRESHOLD" ||
                    name == "TOOL_READ_KB" || name == "TOOL_WRITE_KB" ||
                    name == "IMAGE_KB") ? 0 : 1;
    long n;
    if (!parse_set_long(value, n) || n < min_val) {
        add_line("Invalid value for " + name + ": '" + value + "' (expected a number >= " +
                 std::to_string(min_val) + ")", 31);
        return;
    }
    if (name == "HTTP_TIMEOUT") g_http_timeout = n;
    else if (name == "TOOL_TIMEOUT") g_tool_timeout = n;
    else if (name == "TOOL_READ_KB") g_tool_read_kb = n;
    else if (name == "TOOL_WRITE_KB") g_tool_write_kb = n;
    else if (name == "IMAGE_KB") g_image_kb = n;
    else if (name == "MAX_TOOL_ROUNDS") g_max_tool_rounds = (int)std::min<long>(n, 1000000);
    else if (name == "CONNECT_TIMEOUT") http_set_connect_timeout(n);
    else if (name == "SSE_TIMEOUT") http_set_sse_deadline(n);
    else if (name == "SCROLLBACK") g_scrollback = (size_t)n;
    else if (name == "LOOP_REPEAT") g_loop_repeat = n;
    else if (name == "INSECURE") http_set_insecure(n != 0);
    else if (name == "CONTEXT_SIZE") g_context_size = n;
    else if (name == "COMPACT_THRESHOLD") {
        if (n < 1 || n > 100) {
            add_line("Invalid value for COMPACT_THRESHOLD: '" + value +
                     "' (expected 1-100)", 31);
            return;
        }
        g_compact_threshold = (int)n;
    }
    std::string suffix = (name == "SCROLLBACK" && n == 0) ? " (unlimited)"
                       : (name == "LOOP_REPEAT" && n < 2) ? " (off)" : "";
    add_line(name + " = " + std::to_string(n) + suffix, 32);
}

// ---------------------------------------------------------------- save

static bool save_session_json(const std::string& path,
                              const std::vector<mj::Value>& conv);

// /save exports the chat to chats/<date>/ in the working directory:
//   /save          the whole conversation
//   /save X        the last X messages
//   /save X code   the last X code blocks found in the conversation
// Messages are written as markdown (role headers, tool calls and tool
// results included); code blocks are extracted from fenced ``` regions.
// Saving is synchronous: it is local file I/O on a small snapshot of the
// history, no connection needed.

// Collect the fenced code blocks (``` ... ```) of a markdown text. `langs`
// and `codes` receive the language tag (possibly empty) and the block body,
// in order of appearance; an unterminated block at the end is ignored.
static void collect_code_blocks(const std::string& text,
                                std::vector<std::string>& langs,
                                std::vector<std::string>& codes) {
    bool in = false;
    std::string lang, cur;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = (nl == std::string::npos) ? text.substr(pos)
                                                     : text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string core = trim_ws(line);
        if (core.compare(0, 3, "```") == 0) {
            if (!in) {
                in = true;
                lang = trim_ws(core.substr(3));
                cur.clear();
            } else {
                langs.push_back(lang);
                codes.push_back(cur);
                in = false;
            }
        } else if (in) {
            cur += line;
            cur += '\n';
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
}

// One history message as markdown: a role header, the content, the tool
// calls (if any) and, for tool results, the call id. The reasoning content
// is not exported - it is internal scratch space, not part of the chat.
static std::string message_to_md(const mj::Value& m) {
    const mj::Value* r = m.find("role");
    std::string role = (r && r->is_string()) ? r->str : std::string("unknown");
    std::string out = "## " + role + "\n\n";
    if (const mj::Value* c = m.find("content")) {
        if (c->is_string()) out += c->str;
        out += "\n";
    }
    if (const mj::Value* tc = m.find("tool_calls")) {
        if (tc->is_array()) {
            for (const mj::Value& e : tc->arr) {
                std::string name, args;
                if (const mj::Value* fn = e.find("function")) {
                    if (const mj::Value* nm = fn->find("name")) {
                        if (nm->is_string()) name = nm->str;
                    }
                    if (const mj::Value* ar = fn->find("arguments")) {
                        if (ar->is_string()) args = ar->str;
                    }
                }
                out += "**tool call:** " + name + " " + args + "\n";
            }
        }
    }
    if (role == "tool") {
        if (const mj::Value* id = m.find("tool_call_id")) {
            if (id->is_string()) out += "(tool_call_id: " + id->str + ")\n";
        }
    }
    return out;
}

static void handle_save(const std::string& arg) {
    // ---- parse the argument: [X] [code], in any order, at most one of each
    long want = 0; // 0 = everything
    bool code_mode = false;
    std::string rest = trim_ws(arg);
    while (!rest.empty()) {
        size_t sp = rest.find(' ');
        std::string tok = (sp == std::string::npos) ? rest : trim_ws(rest.substr(0, sp));
        rest = (sp == std::string::npos) ? std::string() : trim_ws(rest.substr(sp + 1));
        if (tok == "code") {
            if (code_mode) { add_line("Usage: /save [X [code]]", 31); return; }
            code_mode = true;
            continue;
        }
        long n = 0;
        if (!parse_set_long(tok, n) || n < 1) {
            add_line("Usage: /save | /save X | /save X code  (X >= 1)", 31);
            return;
        }
        if (want != 0) { add_line("Usage: /save [X [code]]", 31); return; }
        want = n;
    }

    // ---- snapshot the conversation (a leading system message is not part
    // of the chat itself and is not saved)
    std::vector<mj::Value> conv;
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        size_t start = 0;
        if (!g_messages.empty()) {
            const mj::Value* r = g_messages[0].find("role");
            if (r && r->is_string() && r->str == "system") start = 1;
        }
        conv.assign(g_messages.begin() + (long)start, g_messages.end());
    }
    if (conv.empty()) {
        add_line("Nothing to save - the chat history is empty.", 31);
        return;
    }

    // ---- chats/<date>/ in the working directory (one folder per chat day)
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char datebuf[32], timebuf[32];
    strftime(datebuf, sizeof(datebuf), "%Y-%m-%d", &tmv);
    strftime(timebuf, sizeof(timebuf), "%H-%M-%S", &tmv);
    // chats/ (once) and chats/<date>/ (one folder per chat day)
    std::string dir = "chats/" + std::string(datebuf);
    const std::string dirs[2] = {"chats", dir};
    for (const std::string& d : dirs) {
        if (mkdir(d.c_str(), 0755) != 0 && errno != EEXIST) {
            add_line(std::string("Cannot create ") + d + ": " + std::strerror(errno), 31);
            return;
        }
    }

    if (code_mode) {
        // collect the code blocks of every message (with their roles)
        std::vector<std::string> langs, codes, roles;
        for (const mj::Value& m : conv) {
            const mj::Value* c = m.find("content");
            if (!c || !c->is_string()) continue;
            size_t before = codes.size();
            collect_code_blocks(c->str, langs, codes);
            const mj::Value* r = m.find("role");
            std::string role = (r && r->is_string()) ? r->str : std::string("unknown");
            // one role entry per block found in this message
            for (size_t k = before; k < codes.size(); k++) roles.push_back(role);
        }
        if (codes.empty()) {
            add_line("No code blocks found in the chat.", 31);
            return;
        }
        size_t take = want ? std::min((size_t)want, codes.size()) : codes.size();
        size_t first = codes.size() - take; // the last `take` blocks, in chat order
        std::string path = dir + "/code-" + timebuf + ".md";
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) {
            add_line(std::string("Cannot write ") + path + ": " + std::strerror(errno), 31);
            return;
        }
        fprintf(f, "# Code blocks - %s %s\n\n", datebuf, timebuf);
        if (take < codes.size()) {
            fprintf(f, "(last %zu of %zu blocks in the chat)\n\n", take, codes.size());
        }
        for (size_t i = first; i < codes.size(); i++) {
            fprintf(f, "## %zu. %s\n\n", i - first + 1, roles[i].c_str());
            // a block that itself contains ``` needs a longer fence
            const char* fence = codes[i].find("```") != std::string::npos ? "````" : "```";
            fprintf(f, "%s%s\n%s%s\n\n", fence, langs[i].c_str(), codes[i].c_str(), fence);
        }
        fclose(f);
        add_line("Saved " + path + " (" + std::to_string(take) + " code block" +
                 (take == 1 ? "" : "s") + ")", 32);
        return;
    }

    // ---- message export: the last `want` messages (or all of them)
    size_t start = 0;
    if (want && (size_t)want < conv.size()) start = conv.size() - (size_t)want;
    std::string path = dir + "/chat-" + timebuf + ".md";
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        add_line(std::string("Cannot write ") + path + ": " + std::strerror(errno), 31);
        return;
    }
    fprintf(f, "# Chat export - %s %s\n\n", datebuf, timebuf);
    if (start > 0) {
        fprintf(f, "(last %zu of %zu messages)\n\n", conv.size() - start, conv.size());
    }
    for (size_t i = start; i < conv.size(); i++) {
        fprintf(f, "%s\n", message_to_md(conv[i]).c_str());
    }
    fclose(f);
    // Companion JSON state file (same base name, .json): the exact message
    // array, so `llama-tui --load <file>` / `/load <file>` can resume the
    // session without parsing the markdown back in.
    std::string json_path = path.substr(0, path.size() - 3) + ".json";
    bool have_json = save_session_json(json_path,
        std::vector<mj::Value>(conv.begin() + (long)start, conv.end()));
    add_line("Saved " + path + " (" + std::to_string(conv.size() - start) +
             " message" + (conv.size() - start == 1 ? "" : "s") + ")", 32);
    if (have_json) {
        add_line("State: " + json_path + " (resume with /load or --load)", 90);
    }
}

// ---------------------------------------------------------------- load

// Write the conversation as a JSON state file: {"version":1,"messages":[...]}.
static bool save_session_json(const std::string& path,
                              const std::vector<mj::Value>& conv) {
    mj::Value root = mj::mkObj();
    root["version"] = mj::mkNum(1);
    mj::Value marr = mj::mkArr();
    for (const mj::Value& m : conv) marr.push(m);
    root["messages"] = marr;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    std::string s = mj::dump(root);
    fwrite(s.data(), 1, s.size(), f);
    fclose(f);
    return true;
}

// Re-import a markdown chat export (the lossy companion path: no reasoning,
// tool-call ids are regenerated as call_md_N unless a (tool_call_id: ...) line
// says otherwise). Sections are "## <role>" headers; "**tool call:** name args"
// lines become tool_calls on the assistant message.
static std::vector<mj::Value> parse_chat_md(const std::string& text) {
    std::vector<mj::Value> out;
    std::string cur_role, cur_content, cur_id;
    mj::Value cur_calls = mj::mkArr();
    std::deque<std::string> pending_ids; // ids of the last assistant's calls
    bool has_content = false;
    size_t seq = 0;

    auto flush = [&]() {
        if (cur_role.empty()) return;
        mj::Value m = mj::mkObj();
        m["role"] = mj::mkStr(cur_role);
        if (has_content) m["content"] = mj::mkStr(trim_ws(cur_content));
        if (!cur_calls.arr.empty()) m["tool_calls"] = cur_calls;
        if (cur_role == "tool") {
            std::string id = cur_id;
            if (id.empty() && !pending_ids.empty()) {
                id = pending_ids.front();
                pending_ids.pop_front();
            }
            if (id.empty()) id = "call_md_orphan";
            m["tool_call_id"] = mj::mkStr(id);
        }
        out.push_back(m);
        cur_content.clear();
        has_content = false;
        cur_calls = mj::mkArr();
        cur_id.clear();
    };

    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = (nl == std::string::npos) ? text.substr(pos)
                                                     : text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.compare(0, 3, "## ") == 0) {
            // T21: only a known role name starts a new message - "##
            // Zusammenfassung" inside an answer is content, not a role.
            std::string role = trim_ws(line.substr(3));
            if (role == "system" || role == "user" ||
                role == "assistant" || role == "tool") {
                flush();
                cur_role = role;
            } else if (!cur_role.empty()) {
                if (has_content) cur_content += "\n";
                cur_content += line;
                has_content = true;
            }
        } else if (!cur_role.empty()) {
            if (line.compare(0, 15, "**tool call:** ") == 0) {
                std::string rest = trim_ws(line.substr(15));
                size_t sp = rest.find(' ');
                std::string name = (sp == std::string::npos) ? rest
                                       : rest.substr(0, sp);
                std::string args = (sp == std::string::npos) ? "{}"
                                       : rest.substr(sp + 1);
                if (args.empty()) args = "{}";
                std::string id = "call_md_" + std::to_string(seq++);
                mj::Value e = mj::mkObj();
                e["id"] = mj::mkStr(id);
                e["type"] = mj::mkStr("function");
                mj::Value fn = mj::mkObj();
                fn["name"] = mj::mkStr(name);
                fn["arguments"] = mj::mkStr(args);
                e["function"] = fn;
                cur_calls.push(e);
                pending_ids.push_back(id);
            } else if (line.compare(0, 15, "(tool_call_id: ") == 0) {
                size_t end = line.rfind(')');
                if (end != std::string::npos) cur_id = trim_ws(line.substr(15, end - 15));
            } else {
                if (has_content) cur_content += "\n";
                cur_content += line;
                has_content = true;
            }
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    flush();
    return out;
}

// Load a session from a JSON state file (written by /save; a bare message
// array works too) or from a markdown chat export. Returns false with `err`
// set when the file cannot be read or understood.
static bool load_session_file(const std::string& path,
                              std::vector<mj::Value>& out, std::string& err) {
    std::string text;
    if (!read_text_file(path, text)) {
        err = "cannot read " + path;
        return false;
    }
    std::string head = trim_ws(text);
    if (!head.empty() && (head[0] == '{' || head[0] == '[')) {
        try {
            mj::Value v = mj::parse(text);
            const mj::Value* marr = v.is_array() ? &v : v.find("messages");
            if (!marr || !marr->is_array()) {
                err = "no messages array in " + path;
                return false;
            }
            for (const mj::Value& m : marr->arr) {
                if (m.is_object()) out.push_back(m);
            }
            if (out.empty()) {
                err = "no messages in " + path;
                return false;
            }
            return true;
        } catch (const std::exception& ex) {
            err = std::string("invalid JSON: ") + ex.what();
            return false;
        }
    }
    out = parse_chat_md(text);
    if (out.empty()) {
        err = "no messages found in " + path + " (expected a chat export or .json state file)";
        return false;
    }
    return true;
}

// Replace the chat history with a loaded session (a leading system message
// of the current project context is kept unless the session has its own).
static bool do_load_session(const std::string& path, std::string& err) {
    std::vector<mj::Value> loaded;
    if (!load_session_file(path, loaded, err)) return false;
    std::lock_guard<std::mutex> l(g_msg_mtx);
    bool has_sys = false;
    if (!loaded.empty()) {
        const mj::Value* r = loaded[0].find("role");
        has_sys = r && r->is_string() && r->str == "system";
    }
    g_messages.clear();
    if (!has_sys && !g_context_text.empty()) g_messages.push_back(make_system(g_context_text));
    g_messages.insert(g_messages.end(), loaded.begin(), loaded.end());
    reset_chat_stats();
    return true;
}

static void run_aux_command(std::function<void()> job) {
    if (!g_connected.load()) {
        add_line("Not connected. Run /connect.", 31);
        return;
    }
    if (!start_aux(job)) add_line("Another command is still running - please wait.", 33);
}

static void run_command(const std::string& cmd) {
    L_INFO("command: %s", mask_api_key_cmd(cmd).c_str());
    if (cmd == "/help" || cmd == "/h") {
        add_line("Inside App:", 33, true);
        for (const auto& e : kHelpCommands) add_line(help_row(e), 36);
        add_line("", 37);
        add_line("Keys:", 33, true);
        for (const auto& e : kHelpKeys) add_line(help_row(e), 36);
        return;
    }
    if (cmd == "/quit" || cmd == "/q" || cmd == "/exit") {
        g_running = 0;
        return;
    }
    if (cmd == "/clear") {
        // Clear everything: screen, chat history and the /run prompt queue.
        // A running turn is aborted; the worker notices g_abort and the epoch
        // change and stops without committing to the cleared history.
        if (g_busy.load()) g_abort = true;
        g_clear_epoch.fetch_add(1);
        clear_queue();
        g_lines.clear();
        g_cur_line = std::string::npos;
        g_cur_reason_line = std::string::npos;
        g_scroll = 0;
        g_last_total = 0;
        {
            std::lock_guard<std::mutex> l(g_msg_mtx);
            g_messages.clear();
        }
        reset_chat_stats();
        // Reinstate everything a fresh start would load: .env files (and
        // the settings they carry - T06), the MCP servers (mcp.json) and the
        // project context (CLAUDE.md/AGENTS.md - load_context_files re-reads
        // them and re-inserts the system message).
        load_dotenv_files();
        apply_env_settings();
        load_mcp_config(true);
        load_context_files();
        g_pending_images.clear();
        g_img_sel.active = false;
        g_input.clear();
        g_input_pos = 0;
        return;
    }
    if (cmd == "/save" || cmd.compare(0, 6, "/save ") == 0) {
        handle_save((cmd.size() > 6) ? cmd.substr(6) : std::string());
        return;
    }
    if (cmd == "/compact" || cmd.compare(0, 9, "/compact ") == 0) {
        // Manual compaction. COMPACT=3 summarizes the dropped messages with
        // the model first (the optional argument steers the summary); the LLM
        // call blocks, so it runs as an aux job.
        std::string focus = (cmd.size() > 9) ? trim_ws(cmd.substr(9)) : std::string();
        if (g_busy.load()) {
            add_line("Busy - please wait for the current response.", 33);
            return;
        }
        run_aux_command([focus] {
            // T18: snapshot, plan (the COMPACT=3 summary runs without the
            // lock - the UI stays responsive), apply only if the history did
            // not change. g_busy keeps new turns out while this runs.
            g_busy = true;
            bool summarized = false;
            size_t removed = 0;
            std::vector<mj::Value> snap;
            {
                std::lock_guard<std::mutex> l(g_msg_mtx);
                snap = g_messages;
            }
            std::vector<mj::Value> planned =
                compact_plan(snap, 0, focus, true, summarized, removed);
            size_t kept = 0;
            if (removed > 0) {
                std::lock_guard<std::mutex> l(g_msg_mtx);
                // T18: adopt only if unchanged (see trim_history_if_needed)
                bool unchanged = g_messages.size() == snap.size();
                if (unchanged && !snap.empty()) {
                    const mj::Value* a = g_messages.back().find("content");
                    const mj::Value* b = snap.back().find("content");
                    unchanged = (a ? a->as_string() : std::string()) ==
                                (b ? b->as_string() : std::string());
                }
                if (unchanged) {
                    g_messages = std::move(planned);
                    kept = g_messages.size();
                } else {
                    removed = 0; // history changed during the summary
                }
            }
            g_busy = false;
            if (removed == 0) {
                push_event({"info", "Nothing to compact - the history is too short."});
                return;
            }
            push_event({"info", std::string(summarized
                ? "Compacted: summarized and dropped "
                : "Compacted: dropped ") +
                std::to_string(removed) + " older messages (" +
                std::to_string(kept) + " kept)."});
        });
        return;
    }
    if (cmd == "/load" || cmd.compare(0, 6, "/load ") == 0) {
        std::string path = (cmd.size() > 6) ? trim_ws(cmd.substr(6)) : std::string();
        if (path.empty()) {
            add_line("Usage: /load <path> (a chat .json state file or a chat export .md)", 31);
            return;
        }
        if (g_busy.load()) {
            add_line("Busy - please wait for the current response.", 33);
            return;
        }
        std::string err;
        if (!do_load_session(path, err)) {
            add_line("/load: " + err, 31);
            return;
        }
        std::lock_guard<std::mutex> l(g_msg_mtx);
        add_line("Loaded " + std::to_string(g_messages.size()) + " messages from " +
                 path + " - continue away.", 32);
        return;
    }
    if (cmd == "/run" || cmd.compare(0, 5, "/run ") == 0) {
        // /run <prompt>: queue one prompt. Each queued prompt runs as its own
        // chat turn with a fresh context (see chat_worker_run). If no turn is
        // running the worker starts immediately; otherwise the running worker
        // picks the prompt up when it becomes free.
        std::string arg = (cmd.size() > 5) ? trim_ws(cmd.substr(5)) : std::string();
        if (arg.empty()) {
            add_line("Usage: /run <prompt>", 31);
            return;
        }
        if (g_connecting.load()) {
            add_line("Connecting - please wait.", 33);
            return;
        }
        if (!g_connected.load()) {
            add_line("Not connected. Run /connect to (re)connect.", 31);
            return;
        }
        if (g_tool_prompt.active) {
            add_line("Already collecting values for " + g_tool_prompt.server + "." +
                     g_tool_prompt.tool + " (CTRL+C cancels).", 33);
            return;
        }
        {
            std::lock_guard<std::mutex> l(g_queue_mtx);
            g_prompt_queue.push_back(arg);
            L_INFO("queue: queued (%zu): %s", g_prompt_queue.size(), arg.c_str());
        }
        add_line("Queued (" + std::to_string(queue_size()) + "): " + arg, 33);
        if (!g_busy.load()) {
            g_scroll = 0;
            g_cur_line = std::string::npos;
            g_abort = false;
            // wait for the old worker to finish before assigning a new thread
            if (g_worker.joinable()) g_worker.join();
            g_busy = true;
            try {
                g_worker = std::thread(chat_worker, true);
            } catch (...) {
                g_busy = false;
                add_line("Error: could not start worker thread.", 31);
            }
        }
        return;
    }
    if (cmd == "/queue" || cmd.compare(0, 7, "/queue ") == 0) {
        // /queue        -> list the queued prompts
        // /queue rm <n> -> remove queued prompt number n (1-based)
        std::string arg = (cmd.size() > 7) ? trim_ws(cmd.substr(7)) : std::string();
        if (arg.empty()) {
            std::lock_guard<std::mutex> l(g_queue_mtx);
            if (g_prompt_queue.empty()) {
                add_line("Queue is empty.", 33);
                return;
            }
            add_line("Queued prompts:", 33, true);
            int i = 1;
            for (const auto& p : g_prompt_queue) {
                add_line("  " + std::to_string(i++) + ". " + p, 36);
            }
            add_line("Remove one: /queue rm <n>", 90);
            return;
        }
        if (arg == "rm" || arg.compare(0, 3, "rm ") == 0) {
            std::string num = (arg.size() > 3) ? trim_ws(arg.substr(3)) : std::string();
            bool ok = !num.empty();
            for (char ch : num) {
                if (ch < '0' || ch > '9') { ok = false; break; }
            }
            if (!ok) {
                add_line("Usage: /queue rm <n>  (n is the number shown by /queue)", 31);
                return;
            }
            long n = std::atol(num.c_str());
            std::lock_guard<std::mutex> l(g_queue_mtx);
            if (n < 1 || (size_t)n > g_prompt_queue.size()) {
                add_line("No prompt " + std::to_string(n) + " in the queue (" +
                         std::to_string(g_prompt_queue.size()) + " queued).", 31);
                return;
            }
            std::string removed = g_prompt_queue[(size_t)n - 1];
            g_prompt_queue.erase(g_prompt_queue.begin() + (n - 1));
            add_line("Removed: " + removed, 32);
            return;
        }
        add_line("Usage: /queue | /queue rm <n>", 31);
        return;
    }
    if (cmd == "/set" || cmd.compare(0, 5, "/set ") == 0) {
        std::string arg = (cmd.size() > 5) ? trim_ws(cmd.substr(5)) : std::string();
        handle_set(arg);
        return;
    }
    if (cmd == "/tools" || cmd.compare(0, 7, "/tools ") == 0) {
        // /tools                 -> list the MCP servers with tool counts
        // /tools <server>        -> list the tools of that MCP server
        // /tools <server> <tool> -> call the tool directly (the client then
        //                           asks for the parameter values). The last
        //                           token is the tool name, everything before
        //                           it the server name (which may contain
        //                           spaces).
        std::string arg = (cmd.size() > 7) ? trim_ws(cmd.substr(7)) : std::string();
        std::string server = arg, tool;
        size_t sp = arg.find_last_of(' ');
        if (sp != std::string::npos) {
            server = trim_ws(arg.substr(0, sp));
            tool = trim_ws(arg.substr(sp + 1));
        }
        if (g_tool_prompt.active) {
            add_line("Already collecting values for " + g_tool_prompt.server + "." +
                     g_tool_prompt.tool + " (CTRL+C cancels).", 33);
            return;
        }
        run_aux_command([server, tool] { job_tools(server, tool); });
        return;
    }
    if (cmd == "/mcp" || cmd.compare(0, 5, "/mcp ") == 0) {
        std::string arg = (cmd.size() > 5) ? trim_ws(cmd.substr(5)) : std::string();
        run_aux_command([arg] { job_mcp(arg); });
        return;
    }
    if (cmd == "/img" || cmd.compare(0, 5, "/img ") == 0) {
        // /img            -> browser over the CWD (subdirs + image files)
        // /img <filter>   -> browser, filtered by substring
        // /img <dir>      -> browser starting at that directory
        // /img <path>     -> attach the file directly (when it is an image)
        // /img clear      -> drop the images attached to the next message
        std::string arg = (cmd.size() > 5) ? trim_ws(cmd.substr(5)) : std::string();
        if (arg == "clear") {
            g_pending_images.clear();
            add_line("Pending images dropped.", 33);
            return;
        }
        if (g_img_sel.active) img_selector_cancel();
        if (!arg.empty() && has_image_ext(arg)) {
            struct stat st;
            if (stat(arg.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                img_attach(arg);
                return;
            }
            // not a file: fall through and use it as a selector filter
        }
        if (!arg.empty()) {
            struct stat st;
            if (stat(arg.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                img_selector_open(arg, "");
                if (!g_img_sel.active) add_line("No images or subdirectories in " + arg, 33);
                return;
            }
        }
        img_selector_show(arg);
        return;
    }
    if (cmd == "/props") { run_aux_command(job_props); return; }
    if (cmd == "/connect" || cmd.compare(0, 9, "/connect ") == 0) {
        // /connect            -> reconnect to the current URL
        // /connect <url>      -> reconnect to a different server
        L_INFO("reconnect: %s", cmd.c_str());
        if (g_busy.load()) {
            add_line("Busy - please wait for the current response.", 33);
            return;
        }
        std::string arg = (cmd.size() > 9) ? trim_ws(cmd.substr(9)) : std::string();
        if (!arg.empty()) {
            // be lenient: a bare "host:port" gets the http:// scheme
            if (scheme_len(arg) == 0) arg = "http://" + arg;
            while (arg.size() > 1 && arg.back() == '/') arg.pop_back();
            // same basic rules as the HTTP client: no whitespace/control chars,
            // non-empty host
            size_t sl = scheme_len(arg);
            bool bad = sl == 0 || arg.size() <= sl;
            for (size_t i = sl; i < arg.size() && !bad; i++) {
                unsigned char c = (unsigned char)arg[i];
                if (c <= 0x20 || c == 0x7F) bad = true;
            }
            if (bad) {
                add_line("Invalid URL: " + arg + " (only http:// and https:// are supported)", 31);
                return;
            }
            set_url(arg);
            add_line("Connecting to " + arg + " ...", 90);
        }
        start_connect(false);
        return;
    }
    add_line("Unknown command: " + cmd + " (/help for help)", 31);
}

// ---------------------------------------------------------------- input

static void hist_prev() {
    if (g_history.empty()) return;
    if (g_hist_idx < 0) {
        g_hist_tmp = g_input;
        g_hist_idx = (int)g_history.size() - 1;
    } else if (g_hist_idx > 0) {
        g_hist_idx--;
    } else {
        return;
    }
    g_input = g_history[(size_t)g_hist_idx];
    g_input_pos = g_input.size();
}

static void hist_next() {
    if (g_history.empty() || g_hist_idx < 0) return;
    if (g_hist_idx < (int)g_history.size() - 1) {
        g_hist_idx++;
        g_input = g_history[(size_t)g_hist_idx];
        g_input_pos = g_input.size();
    } else {
        g_hist_idx = -1;
        g_input = g_hist_tmp;
        g_input_pos = g_input.size();
    }
}

static void submit() {
    std::string text = trim_ws(g_input);
    // While a tool call is being collected, ENTER feeds the current parameter
    // (an empty value skips optional parameters; required ones must be filled).
    if (g_tool_prompt.active) {
        tool_prompt_enter(text);
        return;
    }
    if (text.empty()) {
        g_input.clear();
        g_input_pos = 0;
        return;
    }

    // Multi-line paste starting with /run: each line is its own command, so
    // one paste queues many prompts at once (instead of one big message).
    // Lines may carry their own "/run " prefix or be bare prompts.
    if (text.size() > 4 && text.compare(0, 4, "/run") == 0 &&
        (text[4] == ' ' || text[4] == '\n') && text.find('\n') != std::string::npos) {
        if (g_connecting.load()) { add_line("Connecting - please wait.", 33); return; }
        if (!g_connected.load()) {
            add_line("Not connected. Run /connect to (re)connect.", 31);
            return;
        }
        if (g_tool_prompt.active) {
            add_line("Already collecting values for " + g_tool_prompt.server + "." +
                     g_tool_prompt.tool + " (CTRL+C cancels).", 33);
            return;
        }
        std::vector<std::string> lines;
        size_t start = 0;
        while (true) {
            size_t nl = text.find('\n', start);
            if (nl == std::string::npos) {
                lines.push_back(text.substr(start));
                break;
            }
            lines.push_back(text.substr(start, nl - start));
            start = nl + 1;
        }
        for (const std::string& raw : lines) {
            std::string line = trim_ws(raw);
            if (line.empty() || line == "/run") continue; // nothing to queue
            std::string prompt = (line.compare(0, 5, "/run ") == 0)
                ? trim_ws(line.substr(5)) : line;
            if (prompt.empty()) continue;
            push_history("/run " + prompt);
            run_command("/run " + prompt);
        }
        g_input.clear();
        g_input_pos = 0;
        g_hist_idx = -1;
        return;
    }

    // "/command" runs a command; "//text" sends "/text" as a normal message
    bool is_command = text[0] == '/' && !(text.size() >= 2 && text[1] == '/');
    if (is_command) {
        // Commands join the input history too, so ↑/↓ cycles through them.
        // Exception: /set API_KEY=... stays out of the history so the up-arrow
        // cannot reveal the key on screen.
        if (!sets_api_key(text)) push_history(text);
        g_input.clear();
        g_input_pos = 0;
        g_hist_idx = -1;
        run_command(text);
        return;
    }
    if (text[0] == '/') text.erase(0, 1);

    // In the cases below the input stays in the line, so nothing typed is lost.
    if (g_connecting.load()) {
        add_line("Connecting - please wait.", 33);
        return;
    }
    if (!g_connected.load()) {
        add_line("Not connected. Run /connect to (re)connect.", 31);
        return;
    }
    if (g_busy.load()) {
        add_line("Busy - please wait for the current response.", 33);
        return;
    }

    g_input.clear();
    g_input_pos = 0;
    g_hist_idx = -1;
    push_history(text);
    mj::Value msg = mj::mkObj();
    msg["role"] = mj::mkStr("user");
    msg["content"] = mj::mkStr(text);
    // Images attached via /img ride along as image_url parts (OpenAI
    // multimodal content); the model needs an mmproj on the server.
    if (!g_pending_images.empty()) {
        mj::Value carr = mj::mkArr();
        mj::Value tp = mj::mkObj();
        tp["type"] = mj::mkStr("text");
        tp["text"] = mj::mkStr(text);
        carr.push(tp);
        for (const auto& im : g_pending_images) carr.push(image_url_part(im.data_url));
        msg["content"] = carr;
        add_line("You: " + text + " (+" + std::to_string(g_pending_images.size()) +
                 (g_pending_images.size() == 1 ? " image)" : " images)"), 36, true);
        g_pending_images.clear();
    } else {
        add_line("You: " + text, 36, true);
    }
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        // Resend after an interrupted/failed turn replaces that turn instead
        // of appending: otherwise the same user message sits in the history
        // twice (and the model counts it as "the user repeating themselves").
        // Condition: the last turn starts with a user message of identical
        // content and ends with an assistant marker ("[Generation interrupted:")
        // or the turn produced nothing at all.
        for (size_t k = g_messages.size(); k-- > 0;) {
            const mj::Value* r = g_messages[k].find("role");
            if (!r || !r->is_string() || r->str != "user") continue;
            if (msg_content_text(g_messages[k]) != text) break;
            // An identical resend replaces the previous identical turn
            // wholesale. Keeping both stacked the same user message twice in
            // the history - the model then complains about "the user repeating
            // themselves" - and doubled the context for no reason.
            g_messages.erase(g_messages.begin() + (long)k, g_messages.end());
            break;
        }
        g_messages.push_back(msg);
    }

    g_scroll = 0; // jump to the bottom
    g_cur_line = std::string::npos;
    g_abort = false;
    // wait for the old worker to finish before assigning a new thread
    // (assigning to a joinable thread would otherwise trigger terminate/abort)
    if (g_worker.joinable()) g_worker.join();
    g_busy = true;
    try {
        g_worker = std::thread(chat_worker, false);
    } catch (...) {
        g_busy = false;
        std::lock_guard<std::mutex> l(g_msg_mtx);
        if (!g_messages.empty()) g_messages.pop_back();
        add_line("Error: could not start worker thread.", 31);
    }
}

// Cursor movement within g_input (byte offset, always at a codepoint boundary)
static void cur_left() {
    if (g_input_pos == 0) return;
    size_t pos = g_input_pos - 1;
    while (pos > 0 && ((unsigned char)g_input[pos] & 0xC0) == 0x80) pos--;
    g_input_pos = pos;
}

static void cur_right() {
    if (g_input_pos >= g_input.size()) return;
    size_t pos = g_input_pos + 1; // next codepoint, then jump to its boundary
    while (pos < g_input.size() && ((unsigned char)g_input[pos] & 0xC0) == 0x80) pos++;
    g_input_pos = pos;
}

static void cur_home() { g_input_pos = 0; }
static void cur_end() { g_input_pos = g_input.size(); }

static void delete_at_cursor() {
    if (g_input_pos >= g_input.size()) return;
    size_t len = 1;
    while (g_input_pos + len < g_input.size() &&
        ((unsigned char)g_input[g_input_pos + len] & 0xC0) == 0x80) len++;
    g_input.erase(g_input_pos, len);
}

static void delete_word_left() {
    if (g_input_pos == 0) return;
    size_t end = g_input_pos;
    size_t pos = end;
    while (pos > 0 && g_input[pos - 1] == ' ') pos--; // trailing spaces
    while (pos > 0 && g_input[pos - 1] != ' ') pos--; // word
    g_input.erase(pos, end - pos);
    g_input_pos = pos;
}

static void insert_bytes(const std::string& s) {
    g_input.insert(g_input_pos, s);
    g_input_pos += s.size();
}

static void scroll_page(bool up) {
    int w, h;
    get_size(w, h);
    size_t page = (size_t)std::max(1, h - 4);
    if (up) g_scroll += page;                                  // clamped in render()
    else g_scroll = g_scroll > page ? g_scroll - page : 0;
}

static void handle_csi(const std::string& params, char fin) {
    switch (fin) {
        case 'A': hist_prev(); break;
        case 'B': hist_next(); break;
        case 'C': cur_right(); break;
        case 'D': cur_left(); break;
        case 'H': cur_home(); break;
        case 'F': cur_end(); break;
        case '~': {
            int n = std::atoi(params.c_str()); // "3" or "3;5"
            if (n == 1 || n == 7) cur_home();
            else if (n == 4 || n == 8) cur_end();
            else if (n == 3) delete_at_cursor();
            else if (n == 5) scroll_page(true);
            else if (n == 6) scroll_page(false);
            break;
        }
        default: break;
    }
}

static bool g_in_paste = false;     // inside a bracketed paste (ESC[200~ ... ESC[201~)
static std::string g_key_pending;   // incomplete escape sequence carried over to the next read()

static void handle_keys(const std::string& incoming) {
    static const std::string kPasteEnd = "\x1b[201~";
    std::string data = g_key_pending + incoming;
    g_key_pending.clear();
    // The /img selector owns the keyboard while it is up.
    if (g_img_sel.active) {
        img_selector_keys(data);
        return;
    }
    // Set once the paste-end marker has been seen in this read. A pasted text
    // can contain a literal ESC[201~, which ends paste mode early and is
    // indistinguishable from the real marker. Everything after it in the same
    // read is then untrusted: control keys (Enter, Ctrl+U, Ctrl+D, ...) are
    // ignored so copied web text cannot run commands or clear/exit the line.
    // Printable bytes still land in the input line, where they are visible.
    // Multi-line /run pastes are unaffected: their newlines arrive before the
    // end marker, and the submitting ENTER is a later read.
    bool after_paste_end = false;

    for (size_t i = 0; i < data.size(); i++) {
        unsigned char c = (unsigned char)data[i];

        if (g_in_paste) {
            if (c == 3) { // Ctrl+C: abort the current processing (don't exit)
                if (g_busy.load()) {
                    L_INFO("CTRL+C (paste): aborting turn and clearing the queue");
                    g_abort = true;
                    clear_queue(); // kill the whole /run queue
                }
                continue;
            }
            if (c == 27) {
                size_t rem = data.size() - i;
                if (rem < kPasteEnd.size() && kPasteEnd.compare(0, rem, data, i, rem) == 0) {
                    g_key_pending = data.substr(i); // end marker split across reads
                    return;
                }
                if (data.compare(i, kPasteEnd.size(), kPasteEnd) == 0) {
                    g_in_paste = false;
                    after_paste_end = true;
                    i += kPasteEnd.size() - 1;
                }
                continue; // any other ESC inside a paste is dropped
            }
            if (c == '\r') {
                insert_bytes("\n");
                if (i + 1 < data.size() && data[i + 1] == '\n') i++;
            } else if (c == '\n') {
                insert_bytes("\n");
            } else if (c == '\t') {
                insert_bytes("    ");
            } else if (c >= 32 && c != 127) {
                insert_bytes(std::string(1, (char)c));
            }
            continue;
        }

        // After a paste-end marker in this read: drop control keys (Enter,
        // Ctrl+U/D/W/..., ESC sequences, DEL) so an injected marker cannot turn
        // the rest of the pasted text into typed commands.
        if (after_paste_end && (c < 32 || c == 127)) continue;

        if (c == 27) { // ESC: CSI / SS3 sequences (arrows, Home/End, Delete, ...)
            if (i + 1 >= data.size()) { // lone ESC or the start of a split sequence
                g_key_pending = data.substr(i);
                return;
            }
            if (data[i + 1] == '[') {
                size_t j = i + 2;
                size_t pstart = j;
                while (j < data.size() && data[j] >= 0x30 && data[j] <= 0x3F) j++; // parameter bytes
                std::string params = data.substr(pstart, j - pstart);
                while (j < data.size() && data[j] >= 0x20 && data[j] <= 0x2F) j++; // intermediate bytes
                if (j >= data.size()) {
                    g_key_pending = data.substr(i); // incomplete: wait for more
                    return;
                }
                char fin = data[j];
                if (fin == '~' && params == "200") g_in_paste = true;
                else handle_csi(params, fin);
                i = j;
            } else if (data[i + 1] == 'O') { // SS3: application-mode arrows/Home/End
                if (i + 2 >= data.size()) {
                    g_key_pending = data.substr(i);
                    return;
                }
                handle_csi("", data[i + 2]);
                i += 2;
            }
            // other ESC <char> combinations: the ESC is dropped, the char handled normally
            continue;
        }
        if (c == 3) { // Ctrl+C: abort the current processing (CTRL+D exits)
            if (g_tool_prompt.active) {
                g_tool_prompt = ToolPrompt();
                add_line("Tool call cancelled.", 33);
            } else if (g_busy.load()) {
                // The chat worker notices g_abort, stops the turn and resets it.
                // The whole /run queue is killed with it.
                L_INFO("CTRL+C: aborting turn and clearing the queue");
                g_abort = true;
                size_t dropped = clear_queue();
                add_line(dropped > 0
                    ? "Aborting - queue cleared (" + std::to_string(dropped) + " prompts dropped)."
                    : "Aborting.", 33);
            } else if (queue_size() > 0) {
                size_t dropped = clear_queue();
                add_line("Queue cleared (" + std::to_string(dropped) + " prompts dropped).", 33);
            } else {
                add_line("Nothing to abort.", 33);
            }
            continue;
        }
        if (c == 1) { cur_home(); continue; }                        // Ctrl+A: cursor to start
        if (c == 5) { cur_end(); continue; }                         // Ctrl+E: cursor to end
        if (c == 11) { g_input.resize(g_input_pos); continue; }      // Ctrl+K: delete to end
        if (c == 21) { g_input.clear(); g_input_pos = 0; continue; } // Ctrl+U: clear line
        if (c == 23) { delete_word_left(); continue; }               // Ctrl+W: delete word
        if (c == 4) { // Ctrl+D
            if (g_input.empty() && !g_busy.load()) g_running = 0;
            continue;
        }
        if (c == 12) { // Ctrl+L: redraw
            g_clear_screen = true;
            continue;
        }
        if (c == 13 || c == 10) {
            submit();
            continue;
        }
        if (c == 127 || c == 8) { // Backspace: delete codepoint before cursor
            if (g_input_pos > 0) {
                cur_left();
                delete_at_cursor();
            }
            continue;
        }
        if (c >= 32) {
            g_input.insert(g_input_pos, 1, (char)c);
            g_input_pos++;
        }
    }
}

// ---------------------------------------------------------------- Events

static void apply_event(const Event& e) {
    if (e.kind == "delta") {
        // start a new content line unless one is being streamed right now
        // (otherwise interleaved reasoning/content would end up on the same line)
        if (g_cur_line == std::string::npos || g_cur_line != g_lines.size() - 1) {
            if (g_cur_reason_line != std::string::npos && g_cur_reason_line == g_lines.size() - 1 &&
                !g_lines[g_cur_reason_line].text.empty()) {
                g_lines.push_back({"", 37, false}); // blank line between reasoning and answer
            }
            g_lines.push_back({"", 37, false});
            g_cur_line = g_lines.size() - 1;
        }
        g_lines[g_cur_line].text += e.text;
        return;
    }
    if (e.kind == "reasoning") {
        // new reasoning block if the last reasoning line is no longer the last line
        // (e.g. content started in between)
        if (g_cur_reason_line == std::string::npos || g_cur_reason_line != g_lines.size() - 1) {
            g_lines.push_back({"… reasoning …", 90, false});
            g_lines.push_back({"", 90, false});
            g_cur_reason_line = g_lines.size() - 1;
        }
        g_lines[g_cur_reason_line].text += e.text;
        return;
    }
    if (e.kind == "line") {
        add_line(e.text, e.fg, e.bold);
        return;
    }
    if (e.kind == "tool") {
        add_line("Tool call: " + e.text, 33, true);
        return;
    }
    if (e.kind == "tool_prompt") {
        // An aux job found the tool and hands its parameter schema over; the
        // UI thread now asks for one value per parameter (see ToolPrompt).
        try {
            mj::Value v = mj::parse(e.text);
            ToolPrompt tp;
            tp.active = true;
            if (const mj::Value* s = v.find("server")) tp.server = s->as_string();
            if (const mj::Value* t = v.find("tool")) tp.tool = t->as_string();
            if (const mj::Value* ps = v.find("params")) {
                if (ps->is_array()) {
                    for (const auto& p : ps->arr) {
                        tp.names.push_back(p.find("name") ? p.find("name")->as_string() : std::string("?"));
                        tp.types.push_back(p.find("type") ? p.find("type")->as_string() : std::string("string"));
                        tp.descs.push_back(p.find("desc") ? p.find("desc")->as_string() : std::string());
                        tp.required.push_back(p.find("required") && p.find("required")->as_bool());
                    }
                }
            }
            g_tool_prompt = tp;
            add_line("Call tool " + g_tool_prompt.server + "." + g_tool_prompt.tool +
                     " - enter a value for each parameter (CTRL+C cancels):", 33, true);
            push_tool_prompt_line();
        } catch (...) {
            add_line("/tools: invalid tool_prompt payload", 31);
        }
        return;
    }
    if (e.kind == "toolres") {
        std::string t = e.text;
        if (t.size() > 600) t = utf8_truncate(t, 600) + " ... (truncated)";
        add_line("  <- " + t, 35);
        return;
    }
    if (e.kind == "error") {
        add_line("Error: " + e.text, 31);
        return;
    }
    if (e.kind == "status" || e.kind == "info" || e.kind == "warn") {
        add_line(e.text, e.kind == "warn" ? 33 : 90);
        return;
    }
    if (e.kind == "perf") {
        g_perf = e.text; // live stats from the perf thread
        return;
    }
    if (e.kind == "done") {
        g_cur_line = std::string::npos;
        g_cur_reason_line = std::string::npos;
        return;
    }
}

// ---------------------------------------------------------------- main

static void print_usage() {
    printf(
        "----------------------------------\n"
        "llama-tui - llama.cpp cli chat app\n"
        "----------------------------------\n"
        "\n"
        "Invocation:\n"
        "\n"
        "  ./llama-tui [Options] [URL]\n"
        "\n"
        "Options:\n"
        "  URL                   llama.cpp server (http:// or https://), default: http://127.0.0.1:8080\n"
        "  -h, --help            this help\n"
        "  -p PROMPT             headless mode: run one agentic turn with PROMPT and\n"
        "                        exit; piped stdin is added as context, the assistant\n"
        "                        response streams to stdout (tool progress to stderr)\n"
        "  --load PATH           resume a session: load a /save state file (.json) or\n"
        "                        a markdown chat export before the first turn\n"
        "  -v, -vv, -vvv         log verbosity: -v DEBUG, -vv TRACE, -vvv TRACE + wire\n"
        "                        dump (default INFO); LLAMA_TUI_LOG=<path|stderr|\n"
        "                        syslog|off> picks the sink (default: the state dir)\n"
        "\n"
        "Example (agent loop as a shell primitive):\n"
        "\n"
        "  git diff | llama-tui -p \"Review this diff and fix any bugs using edit_file\"\n"
        "\n"
        "Environment:\n"
        "  LLAMA_TUI_URL=             llama.cpp server (http:// or https://), default: http://127.0.0.1:8080\n"
        "                             Option overrides this!\n"
        "  LLAMA_TUI_API_KEY=         API-Key if needed\n"
        "  LLAMA_TUI_LOG=            log sink: path, \"stderr\", \"syslog\" or \"off\"\n"
        "                            (default: $XDG_STATE_HOME/llama-tui/llama-tui.log)\n"
        "  LLAMA_TUI_LOG_LEVEL=      ERROR/WARN/INFO/DEBUG/TRACE (default INFO;\n"
        "                            the -v flags override)\n"
        "  LLAMA_TUI_HTTP_TIMEOUT=    info fetch timeout in s (default 10)\n"
        "  LLAMA_TUI_TOOL_TIMEOUT=    tool execution timeout in s (default 120)\n"
        "  LLAMA_TUI_TOOL_READ_KB=    max size of a tool result in KB - read_file,\n"
        "                             grep_search, exec_shell_command output, MCP\n"
        "                             and server tools (default 128, 0=unlimited)\n"
        "  LLAMA_TUI_TOOL_WRITE_KB=   max content size write_file accepts and\n"
        "                             edit_file's new_text (default 128, 0=unlimited)\n"
        "  LLAMA_TUI_IMAGE_KB=        max image size for read_image and /img in KB\n"
        "                             (default 8192, 0=unlimited)\n"
        "  LLAMA_TUI_MAX_TOOL_ROUNDS= tool rounds per chat turn (default 300)\n"
        "  LLAMA_TUI_CONTEXT_SIZE=   fallback context window in tokens for servers\n"
        "                            that do not report n_ctx via /props (plain\n"
        "                            OpenAI-compatible APIs; default 512K, 0 = none)\n"
        "  LLAMA_TUI_COMPACT_THRESHOLD= percentage of the context window that\n"
        "                            triggers compaction (default 80, 1-100)\n"
        "  LLAMA_TUI_CONNECT_TIMEOUT= TCP connect timeout in s (default 30)\n"
        "  LLAMA_TUI_SSE_TIMEOUT=     chat stream deadline in s (default 1800)\n"
        "  LLAMA_TUI_SCROLLBACK=      max chat lines kept (default 50000, 0=unlimited)\n"
        "  LLAMA_TUI_LOOP_REPEAT=     reasoning repetition threshold: the same sentence\n"
        "                             this often cuts the thinking off (default 4, 0=off)\n"
        "  LLAMA_TUI_LOOP_NUDGE=      message sent to the model when the loop guard cuts\n"
        "                             off looping reasoning (default: see kDefaultLoopNudge)\n"
        "  LLAMA_TUI_CA_BUNDLE=       PEM CA bundle (or a single cert) for TLS verification\n"
        "  LLAMA_TUI_INSECURE=        1 = skip TLS verification (self-signed servers)\n"
        "  LLAMA_TUI_CONTEXT_FILE=    load this file as project context instead of\n"
        "                             CLAUDE.md + AGENTS.md (/dev/null disables it)\n"
        "  LLAMA_TUI_COMPACT=         compaction mode: 0 = compact only on context\n"
        "                             overflow, 1 = simple (drop old messages),\n"
        "                             2 = intelligent session restart (default),\n"
        "                             3 = LLM auto-compaction (dropped messages\n"
        "                             summarized first, kept as a system message)\n"
        "  LLAMA_TUI_COMPACT_PROMPT=  instruction for the model at the context\n"
        "                             threshold: secure/document the state (default:\n"
        "                             see g_compact_prompt)\n"
        "  LLAMA_TUI_COMPACT_RESUME=  instruction for the model to write the prompt\n"
        "                             the fresh session continues with (default: see\n"
        "                             g_compact_resume_prompt)\n"
        "  LLAMA_TUI_MCP_CONFIG=      path to an additional MCP server config (merged\n"
        "                             after ~/.config/llama-tui/mcp.json and\n"
        "                             ./mcp.json; later files override earlier ones)\n"
        "  .env                       KEY=VALUE files for LLAMA_TUI_* settings, loaded\n"
        "                             from ~/.config/llama-tui/.env and ./.env (real\n"
        "                             environment variables win)\n"
        "  LLAMA_TUI_MCP_DOCKER=      docker container the stdio MCP servers run in\n"
        "                             (required for stdio servers; per call:\n"
        "                             docker exec -i <container> ...)\n"
        "\n"
        "  All of these can be changed while running with /set NAME=value\n"
        "  (NAME without the LLAMA_TUI_ prefix), e.g. /set MAX_TOOL_ROUNDS=1000\n"
        "\n"
        "Inside App:\n"
        "\n");
    for (const auto& e : kHelpCommands) printf("%s\n", help_row(e).c_str());
    printf("\nKeys:\n\n");
    for (const auto& e : kHelpKeys) printf("%s\n", help_row(e).c_str());
}

// Waits (bounded) for a worker to finish, then joins it. A worker stuck in a call
// that cannot be interrupted (DNS) is detached instead. Returns false in that case.
static bool join_or_detach(std::thread& t, std::atomic<bool>& busy, int timeout_ms) {
    if (!t.joinable()) return true;
    for (int waited = 0; busy.load() && waited < timeout_ms; waited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (busy.load()) {
        t.detach();
        return false;
    }
    t.join();
    return true;
}

// ---------------------------------------------------------------- headless

// Read all of stdin (capped); used for the piped-context part of -p mode.
static std::string read_stdin_all() {
    std::string s;
    char buf[8192];
    for (;;) {
        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        s.append(buf, (size_t)n);
        if (s.size() > 4u * 1024 * 1024) break; // cap the piped context
    }
    return s;
}

// T12: sanitize one streamed delta for a tty, holding back an incomplete
// trailing UTF-8 sequence so multi-byte characters are not split across
// chunks (the sanitizer would turn them into U+FFFD).
static std::string sanitize_delta(std::string& pending, const std::string& chunk) {
    pending += chunk;
    size_t n = pending.size();
    // scan forward: cut = end of the last COMPLETE character; an incomplete
    // trailing sequence stays in pending for the next chunk
    size_t cut = n;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t len;
        if (mj::utf8_decode(pending, i, cp, len)) {
            if (i + len > n) { cut = i; break; } // incomplete tail
            i += len;
        } else {
            i++; // invalid byte: let the sanitizer deal with it
        }
    }
    std::string out = sanitize_text(pending.substr(0, cut));
    pending.erase(0, cut);
    return out;
}

// Ctrl+C in headless mode: cancel the turn (the worker notices g_abort).
static void on_headless_signal(int) {
    g_running = 0;
    g_abort = true;
}

// Headless / pipe mode (llama-tui -p "..." or piped stdin): connect, run the
// full agentic tool-calling turn on a worker thread, stream the assistant
// deltas to stdout (everything else to stderr) and exit. No raw terminal,
// no alternate screen, no perf thread.
static int run_headless(const std::string& prompt, const std::string& load_path) {
    g_headless = true;

    // Session resume (--load) first, then the project context, then the
    // prompt (piped stdin rides along as context).
    if (!load_path.empty()) {
        std::string err;
        if (!do_load_session(load_path, err)) {
            fprintf(stderr, "llama-tui: %s\n", err.c_str());
            return 1;
        }
    }
    load_context_files();

    std::string stdin_text;
    if (!isatty(STDIN_FILENO)) stdin_text = read_stdin_all();

    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        bool has_sys = false;
        if (!g_messages.empty()) {
            const mj::Value* r = g_messages[0].find("role");
            has_sys = r && r->is_string() && r->str == "system";
        }
        if (!has_sys && !g_context_text.empty()) g_messages.push_back(make_system(g_context_text));
        std::string user = prompt;
        if (!stdin_text.empty()) {
            if (!user.empty()) user += "\n\n";
            user += "[Piped input]\n" + stdin_text;
        }
        mj::Value msg = mj::mkObj();
        msg["role"] = mj::mkStr("user");
        msg["content"] = mj::mkStr(user);
        g_messages.push_back(msg);
    }

    // Connect synchronously - there is no UI to keep responsive.
    ServerInfo si;
    std::string err;
    if (!fetch_server_info(si, err)) {
        L_ERROR("headless connection failed: %s", err.c_str());
        fprintf(stderr, "llama-tui: connection failed: %s\n", err.c_str());
        return 1;
    }
    {
        std::lock_guard<std::mutex> l(g_state_mtx);
        g_model = si.model;
        g_model_short = si.model_short;
        g_tools = si.tools;
        g_n_ctx = si.n_ctx;
        g_connected = true;
    }

    // Run the turn on the worker thread; drain its events here so the
    // response streams to stdout while the tools are still running.
    g_busy = true;
    try {
        g_worker = std::thread(chat_worker, false);
    } catch (...) {
        g_busy = false;
        L_ERROR("could not start worker thread");
        fprintf(stderr, "llama-tui: could not start worker thread\n");
        return 1;
    }
    // T12: a hostile or buggy server must not drive the terminal through the
    // headless output. stderr is always sanitized; stdout is sanitized on a
    // tty and left raw on a pipe (the bytes are for the next program, not
    // for this terminal).
    const bool out_tty = isatty(STDOUT_FILENO);
    std::string pending; // UTF-8 carry across delta chunks
    for (;;) {
        Event e;
        while (pop_event(e)) {
            if (e.kind == "delta") {
                if (out_tty) {
                    std::string s = sanitize_delta(pending, e.text);
                    if (!s.empty()) {
                        fwrite(s.data(), 1, s.size(), stdout);
                        fflush(stdout);
                    }
                } else {
                    fwrite(e.text.data(), 1, e.text.size(), stdout);
                    fflush(stdout);
                }
            } else if (e.kind == "reasoning") {
                std::string s = sanitize_text(e.text);
                fprintf(stderr, "%s", s.c_str());
                fflush(stderr);
            } else if (e.kind == "tool") {
                std::string s = sanitize_text(e.text);
                fprintf(stderr, "tool: %s\n", s.c_str());
            } else if (e.kind == "toolres") {
                std::string t = sanitize_text(e.text);
                if (t.size() > 300) t = utf8_truncate(t, 300) + " ...";
                fprintf(stderr, "  <- %s\n", t.c_str());
            } else if (e.kind == "error") {
                g_headless_failed = true;
                std::string s = sanitize_text(e.text);
                fprintf(stderr, "error: %s\n", s.c_str());
            } else if (e.kind == "status" || e.kind == "info" || e.kind == "warn") {
                std::string s = sanitize_text(e.text);
                fprintf(stderr, "%s\n", s.c_str());
            }
            // "perf" and "done": ignored
        }
        if (!g_busy.load()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    g_worker.join();
    if (out_tty && !pending.empty()) {
        // flush the carried-over tail of the last delta
        std::string s = sanitize_text(pending);
        pending.clear();
        fwrite(s.data(), 1, s.size(), stdout);
    }
    fputc('\n', stdout);
    fflush(stdout);
    L_INFO("session end: uptime=%llds turns=%d headless=%d failed=%d",
           g_session_start_ms ? (now_ms() - g_session_start_ms) / 1000 : -1,
           g_turn_count.load(), 1, g_headless_failed ? 1 : 0);
    return g_headless_failed ? 1 : 0;
}

// T06: every LLAMA_TUI_* setting, read from the environment. Called AFTER
// load_dotenv_files() (startup and /clear) so values from the .env files
// apply like real environment variables - before, the settings were read
// first and the .env files were simply ignored.
static void apply_env_settings() {
    // Configurable limits/timeouts (defaults in parentheses):
    //   LLAMA_TUI_HTTP_TIMEOUT=      info fetch timeout (10 s)
    //   LLAMA_TUI_TOOL_TIMEOUT=      tool execution timeout (120 s)
    //   LLAMA_TUI_MAX_TOOL_ROUNDS=   tool rounds per chat turn (300)
    //   LLAMA_TUI_CONNECT_TIMEOUT=   TCP connect timeout (30 s)
    //   LLAMA_TUI_SSE_TIMEOUT=       overall chat stream deadline (1800 s)
    //   LLAMA_TUI_SCROLLBACK=        max chat lines kept (50000; 0 = unlimited)
    //   LLAMA_TUI_LOOP_REPEAT=       thinking-loop repetition threshold (4; 0 = off)
    //   LLAMA_TUI_LOOP_NUDGE=        message sent to the model when the loop guard trips
    g_http_timeout = env_long("LLAMA_TUI_HTTP_TIMEOUT", 10);
    g_tool_timeout = env_long("LLAMA_TUI_TOOL_TIMEOUT", 120);
    // 0 = unlimited is allowed here, so parse like SCROLLBACK (env_long
    // would reject 0 and fall back to the default).
    if (const char* v = std::getenv("LLAMA_TUI_TOOL_READ_KB")) {
        char* end = nullptr;
        long n = std::strtol(v, &end, 10);
        if (end != v && *end == '\0' && n >= 0) g_tool_read_kb = n;
    }
    if (const char* v = std::getenv("LLAMA_TUI_TOOL_WRITE_KB")) {
        char* end = nullptr;
        long n = std::strtol(v, &end, 10);
        if (end != v && *end == '\0' && n >= 0) g_tool_write_kb = n;
    }
    if (const char* v = std::getenv("LLAMA_TUI_IMAGE_KB")) {
        char* end = nullptr;
        long n = std::strtol(v, &end, 10);
        if (end != v && *end == '\0' && n >= 0) g_image_kb = n;
    }
    g_max_tool_rounds = (int)std::min<long>(env_long("LLAMA_TUI_MAX_TOOL_ROUNDS", 300), 1000000);
    http_set_connect_timeout(env_long("LLAMA_TUI_CONNECT_TIMEOUT", 30));
    http_set_sse_deadline(env_long("LLAMA_TUI_SSE_TIMEOUT", 1800));
    if (const char* sb = std::getenv("LLAMA_TUI_SCROLLBACK")) {
        char* end = nullptr;
        long n = std::strtol(sb, &end, 10);
        if (end != sb && *end == '\0' && n >= 0) g_scrollback = (size_t)n; // 0 = unlimited
    }
    if (const char* lr = std::getenv("LLAMA_TUI_LOOP_REPEAT")) {
        char* end = nullptr;
        long n = std::strtol(lr, &end, 10);
        if (end != lr && *end == '\0' && n >= 0) g_loop_repeat = n; // 0 = off
    }
    if (const char* cp = std::getenv("LLAMA_TUI_COMPACT_PROMPT")) {
        std::lock_guard<std::mutex> l(g_compact_prompt_mtx);
        g_compact_prompt = cp;
    }
    if (const char* cr = std::getenv("LLAMA_TUI_COMPACT_RESUME")) {
        std::lock_guard<std::mutex> l(g_compact_prompt_mtx);
        g_compact_resume_prompt = cr;
    }
    if (const char* ln = std::getenv("LLAMA_TUI_LOOP_NUDGE")) {
        std::lock_guard<std::mutex> l(g_nudge_mtx);
        g_loop_nudge = ln;
    }
    if (const char* ca = std::getenv("LLAMA_TUI_CA_BUNDLE")) http_set_ca_bundle(ca);
    if (const char* ins = std::getenv("LLAMA_TUI_INSECURE")) {
        std::string v = ins;
        for (auto& c : v) c = (char)std::tolower((unsigned char)c);
        http_set_insecure(v == "1" || v == "true" || v == "yes" || v == "on");
    }
    if (const char* k = std::getenv("LLAMA_TUI_API_KEY")) g_api_key = k;
    if (const char* u = std::getenv("LLAMA_TUI_URL")) g_url = u;
    g_context_size = env_long("LLAMA_TUI_CONTEXT_SIZE", 512 * 1024);
    {
        long t = env_long("LLAMA_TUI_COMPACT_THRESHOLD", 80);
        g_compact_threshold = (int)std::max(1L, std::min(100L, t));
    }
    if (std::getenv("LLAMA_TUI_COMPACT")) {
        long n = env_long("LLAMA_TUI_COMPACT", 2);
        g_compact_mode = (int)std::max(0L, std::min(3L, n));
    }
    // LLAMA_TUI_MCP_DOCKER is the one global docker setting and required for
    // stdio servers, which run per call via `docker exec -i <container> ...`.
    if (const char* d = std::getenv("LLAMA_TUI_MCP_DOCKER")) {
        mcp::set_docker_container(d);
    }
}

int main(int argc, char** argv) {
    // UTF-8 aware wcwidth() on glibc; musl does not need it but it is harmless
    std::setlocale(LC_CTYPE, "");

    // SIGPIPE must not kill the app: child processes (docker exec, MCP stdio
    // servers) may exit before their stdin was fully read; the write loops
    // then report EPIPE and handle it. Children reset it to SIG_DFL before
    // execvp (they should die on it like any normal command).
    signal(SIGPIPE, SIG_IGN);
    // T23: CTRL+C also ends running tool calls (MCP stdio/http, built-ins).
    mcp::set_abort_hook(is_aborted);

    // .env files (user home, then the project directory) BEFORE the settings
    // are read, so LLAMA_TUI_* values in .env apply like real environment
    // variables (T06 - before, the settings were read first and the .env
    // files were simply ignored).
    load_dotenv_files();
    apply_env_settings();
    load_mcp_config(true);

    bool have_url_arg = false;
    std::string headless_prompt;   // -p PROMPT
    std::string load_path;         // --load PATH
    int verbosity = 0;             // -v count
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        }
    }
    // (LLAMA_TUI_URL was applied by apply_env_settings(); a positional URL
    // argument below overrides it.)
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "-p") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "-p needs a prompt argument\n");
                return 2;
            }
            headless_prompt = argv[++i];
            continue;
        }
        if (std::strcmp(argv[i], "--load") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--load needs a path argument\n");
                return 2;
            }
            load_path = argv[++i];
            continue;
        }
        if (std::strcmp(argv[i], "-v") == 0) { verbosity = 1; continue; }
        if (std::strcmp(argv[i], "-vv") == 0) { verbosity = 2; continue; }
        if (std::strcmp(argv[i], "-vvv") == 0) { verbosity = 3; continue; }
        if (argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "Unknown option: %s (see --help)\n", argv[i]);
            return 2;
        }
        if (have_url_arg) {
            fprintf(stderr, "Unexpected argument: %s (see --help)\n", argv[i]);
            return 2;
        }
        g_url = argv[i];
        have_url_arg = true;
    }
    // Logging: sink from LLAMA_TUI_LOG (path/stderr/syslog/off), level from
    // -v/-vv/-vvv (default INFO), LLAMA_TUI_LOG_LEVEL as the env fallback.
    {
        log_::Level lvl = log_::INFO;
        if (const char* lv = std::getenv("LLAMA_TUI_LOG_LEVEL")) lvl = log_::parse_level(lv);
        if (verbosity == 1) lvl = log_::DEBUG;
        if (verbosity >= 2) lvl = log_::TRACE;
        log_::set_wire(verbosity >= 3);
        const char* dest = std::getenv("LLAMA_TUI_LOG");
        log_::init(dest ? dest : "", lvl);
        g_session_start_ms = now_ms();
        char cwd[4096];
        L_INFO("startup: url=%s cwd=%s verbosity=%d level=%s",
               mask_url(g_url).c_str(), getcwd(cwd, sizeof(cwd)) ? cwd : "?",
               verbosity, log_::level_name(lvl));
    }
    // remove trailing slash
    while (g_url.size() > 1 && g_url.back() == '/') g_url.pop_back();
    if (scheme_len(g_url) == 0) {
        fprintf(stderr, "Invalid URL: %s (only http:// and https:// are supported)\n", g_url.c_str());
        return 1;
    }
    // Headless mode: -p was given, or stdin is piped. No terminal needed.
    bool headless = !headless_prompt.empty() || !isatty(STDIN_FILENO);
    if (headless) {
        for (int sig : {SIGINT, SIGTERM}) {
            struct sigaction sa;
            std::memset(&sa, 0, sizeof(sa));
            sa.sa_handler = on_headless_signal;
            sigaction(sig, &sa, nullptr);
        }
        return run_headless(headless_prompt, load_path);
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "llama-tui needs an interactive terminal (stdin and stdout must be a tty).\n");
        return 1;
    }

    // sigaction instead of signal(): portable, without restart semantics
    for (int sig : {SIGINT, SIGTERM, SIGHUP, SIGWINCH}) {
        struct sigaction sa;
        std::memset(&sa, 0, sizeof(sa));
        sa.sa_handler = (sig == SIGWINCH) ? on_winch : on_signal;
        sigaction(sig, &sa, nullptr);
    }

    TermiosGuard tg;
    {
        // alternate screen, hide cursor, clear, enable bracketed paste
        const char* seq = "\x1b[?1049h\x1b[?25l\x1b[2J\x1b[?2004h";
        fwrite(seq, 1, std::strlen(seq), stdout);
        fflush(stdout);
    }

    // Wake-up pipe: worker threads write a byte on every event so poll()
    // returns immediately - streaming is not throttled by the poll timeout.
    if (pipe(g_wake_pipe) == 0) {
        for (int i = 0; i < 2; i++) {
            int fl = fcntl(g_wake_pipe[i], F_GETFL, 0);
            if (fl >= 0) fcntl(g_wake_pipe[i], F_SETFL, fl | O_NONBLOCK);
        }
    } else {
        g_wake_pipe[0] = g_wake_pipe[1] = -1; // fall back to polling only
    }

    // load project context (CLAUDE.md / AGENTS.md) before the first turn
    load_context_files();

    // --load PATH: resume a saved session (JSON state file or md export)
    if (!load_path.empty()) {
        std::string err;
        if (do_load_session(load_path, err)) {
            std::lock_guard<std::mutex> l(g_msg_mtx);
            add_line("Loaded " + std::to_string(g_messages.size()) + " messages from " +
                     load_path + " - continue away.", 32);
        } else {
            add_line("--load: " + err, 31);
        }
    }

    // connect in the background so the UI is usable (and shows progress) right away
    add_line("Connecting to " + g_url + " ...", 90);
    start_connect(true);
    start_perf_thread();

    render();
    while (g_running) {
        struct pollfd pfds[2];
        pfds[0].fd = STDIN_FILENO;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        int nfds = 1;
        if (g_wake_pipe[0] >= 0) {
            pfds[1].fd = g_wake_pipe[0];
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }
        int pr = poll(pfds, (nfds_t)nfds, 30);

        bool dirty = false;
        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            char buf[4096];
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) {
                handle_keys(std::string(buf, buf + n));
                dirty = true;
            } else if (n == 0) {
                g_running = 0;
            }
        } else if (pr > 0 && (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL))) {
            g_running = 0; // terminal went away
        } else if (pr == 0 && !g_key_pending.empty()) {
            g_key_pending.clear(); // a lone ESC key press: nothing more is coming
        }
        if (pr > 0 && nfds == 2 && (pfds[1].revents & POLLIN)) {
            drain_wake_pipe(); // just clear the wake-up bytes
        }
        if (g_resized) {
            g_resized = 0;
            g_clear_screen = true;
            dirty = true;
        }
        Event e;
        while (pop_event(e)) {
            apply_event(e);
            dirty = true;
        }
        if (dirty) {
            // Frame pacing: render at most every kMinFrameMs. Tokens arrive
            // faster than a terminal can redraw; pacing keeps the output
            // smooth instead of flooding it with full redraws.
            long long since = now_ms() - g_last_render_ms;
            if (since < kMinFrameMs) {
                std::this_thread::sleep_for(std::chrono::milliseconds(kMinFrameMs - since));
            }
            render();
            g_last_render_ms = now_ms();
        }
    }

    // clean shutdown: all blocking network waits poll g_abort every ~200 ms
    L_INFO("session end: uptime=%llds turns=%d",
           g_session_start_ms ? (now_ms() - g_session_start_ms) / 1000 : -1,
           g_turn_count.load());
    g_abort = true;
    bool stuck = false;
    if (!join_or_detach(g_worker, g_busy, 3000)) stuck = true;
    if (!join_or_detach(g_aux, g_aux_busy, 3000)) stuck = true;
    if (!join_or_detach(g_perf_thread, g_perf_busy, 3000)) stuck = true;
    if (g_wake_pipe[0] >= 0) {
        close(g_wake_pipe[0]);
        close(g_wake_pipe[1]);
        g_wake_pipe[0] = g_wake_pipe[1] = -1;
    }
    {
        const char* seq = "\x1b[0m\x1b[?25h\x1b[?2004l\x1b[?1049l";
        fwrite(seq, 1, std::strlen(seq), stdout);
        fflush(stdout);
    }
    if (stuck) {
        // a detached thread may still touch globals: skip static destructors
        tg.restore();
        _exit(0);
    }
    return 0;
}
