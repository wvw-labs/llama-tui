// Minimal HTTP client on top of libcurl (statically linked into both
// binaries). Every request - http:// and https:// alike - goes through
// libcurl: no sockets of our own, no forked curl binary, no runtime
// dependency. libcurl handles TLS, chunked transfer and content-encoding
// (gzip/br/zstd) transparently.
#include "http.hpp"
#include "log.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

// Configurable timeouts (set via http_set_* below, e.g. from environment
// variables in main() or the /set command). Atomic because /set may update
// them while requests are in flight.
static std::atomic<long> g_connect_timeout_sec{30};
static std::atomic<long> g_sse_deadline_sec{1800};

void http_set_connect_timeout(long sec) { if (sec > 0) g_connect_timeout_sec = sec; }
void http_set_sse_deadline(long sec) { if (sec > 0) g_sse_deadline_sec = sec; }
long http_connect_timeout() { return g_connect_timeout_sec; }
long http_sse_deadline() { return g_sse_deadline_sec; }

// TLS overrides (LLAMA_TUI_CA_BUNDLE / LLAMA_TUI_INSECURE, /set at runtime).
static std::mutex g_ca_mtx;
static std::string g_ca_bundle;
static std::atomic<bool> g_insecure{false};
void http_set_ca_bundle(const std::string& path) {
    std::lock_guard<std::mutex> l(g_ca_mtx);
    g_ca_bundle = path;
}
void http_set_insecure(bool on) { g_insecure = on; }
std::string http_ca_bundle() {
    std::lock_guard<std::mutex> l(g_ca_mtx);
    return g_ca_bundle;
}
bool http_insecure() { return g_insecure; }

std::string mask_url(const std::string& url) {
    std::string out = url;
    // userinfo: scheme://user:pass@host -> scheme://user:***@host
    size_t sep = out.find("://");
    if (sep != std::string::npos) {
        size_t q = out.find_first_of("?#", sep + 3);
        size_t at = out.find('@', sep + 3);
        if (at != std::string::npos && (q == std::string::npos || at < q)) {
            size_t colon = out.find(':', sep + 3);
            std::string user = (colon != std::string::npos && colon < at)
                                   ? out.substr(sep + 3, colon - sep - 3)
                                   : std::string();
            out = out.substr(0, sep + 3) + user + ":***" + out.substr(at);
        }
    }
    // query parameters with secret-like names
    size_t q = out.find('?');
    if (q != std::string::npos) {
        std::string rest = out.substr(q + 1);
        std::string frag;
        size_t h = rest.find('#');
        if (h != std::string::npos) { frag = rest.substr(h); rest = rest.substr(0, h); }
        std::string masked;
        size_t pos = 0;
        while (pos <= rest.size()) {
            size_t amp = rest.find('&', pos);
            std::string part = rest.substr(pos, amp == std::string::npos
                                                   ? std::string::npos : amp - pos);
            size_t eq = part.find('=');
            std::string name = eq == std::string::npos ? part : part.substr(0, eq);
            std::string lower;
            for (char c : name) lower += (char)std::tolower((unsigned char)c);
            bool secret = lower.find("token") != std::string::npos ||
                          lower.find("key") != std::string::npos ||
                          lower.find("secret") != std::string::npos ||
                          lower.find("pass") != std::string::npos ||
                          lower.find("auth") != std::string::npos;
            if (!masked.empty()) masked += '&';
            masked += secret && eq != std::string::npos ? name + "=***" : part;
            if (amp == std::string::npos) break;
            pos = amp + 1;
        }
        out = out.substr(0, q + 1) + masked + frag;
    }
    return out;
}

namespace {

    constexpr size_t kMaxBodyBytes    = 256u * 1024 * 1024;
    constexpr size_t kMaxSseLine      = 16u * 1024 * 1024;

    // curl_global_init is not thread-safe; both entry points may be called
    // from different threads, so initialise exactly once.
    void curl_init_once() {
        static std::once_flag once;
        std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    }

    // CA bundle for TLS verification. The statically linked libcurl has a
    // distribution-specific compiled-in default; probe the common locations
    // so the binary verifies against the system store on any distro.
    // Env overrides (in this order): SSL_CERT_FILE, CURL_CA_BUNDLE.
    const char* find_ca_bundle() {
        // T20: the /set CA_BUNDLE override is read on EVERY request - it used
        // to be folded into the one-time static initializer, so a bundle set
        // after the first request never applied. Only the automatic probe is
        // cached.
        {
            std::lock_guard<std::mutex> l(g_ca_mtx);
            if (!g_ca_bundle.empty()) return g_ca_bundle.c_str();
        }
        static std::string bundle = [] {
            for (const char* e : {"SSL_CERT_FILE", "CURL_CA_BUNDLE"}) {
                const char* v = std::getenv(e);
                if (v && *v) return std::string(v);
            }
            static const char* candidates[] = {
                "/etc/ssl/certs/ca-certificates.crt", // Debian/Ubuntu/Alpine/Arch
                "/etc/pki/tls/certs/ca-bundle.crt",   // RHEL/Fedora/CentOS
                "/etc/ssl/ca-bundle.pem",             // openSUSE
                "/etc/pki/tls/cacert.pem",            // older RHEL
                "/etc/ssl/cert.pem",                  // Slackware and friends
                "/etc/certs/ca-certificates.crt",
            };
            for (const char* p : candidates) {
                FILE* f = std::fopen(p, "r");
                if (f) { std::fclose(f); return std::string(p); }
            }
            return std::string(); // none found: let OpenSSL do its thing
        }();
        return bundle.empty() ? nullptr : bundle.c_str();
    }

    bool has_crlf(const std::string& s) {
        return s.find_first_of("\r\n") != std::string::npos;
    }

    // Validate a URL: supported scheme, no control characters (header
    // injection), non-empty host, numeric port. libcurl accepts much more
    // (ftp://, weird host:port combos); we reject what it would mangle.
    bool valid_url(const std::string& url) {
        for (unsigned char c : url) {
            if (c <= 0x20 || c == 0x7f) return false;
        }
        std::string rest;
        if (url.compare(0, 8, "https://") == 0) rest = url.substr(8);
        else if (url.compare(0, 7, "http://") == 0) rest = url.substr(7);
        else return false;
        size_t end = rest.find_first_of("/?#");
        std::string hostport = rest.substr(0, end);
        // userinfo (http://user:pass@host) is allowed; libcurl sends it as a
        // Basic auth header. Logging masks it (mask_url).
        size_t at = hostport.rfind('@');
        if (at != std::string::npos) hostport = hostport.substr(at + 1);
        if (hostport.empty()) return false;
        std::string host, port = "80";
        if (hostport[0] == '[') { // IPv6 literal: [::1]:8080
            size_t rb = hostport.find(']');
            if (rb == std::string::npos) return false;
            host = hostport.substr(1, rb - 1);
            std::string after = hostport.substr(rb + 1);
            if (!after.empty()) {
                if (after[0] != ':') return false;
                port = after.substr(1);
            }
        } else {
            size_t colon = hostport.find(':');
            if (colon == std::string::npos) host = hostport;
            else { host = hostport.substr(0, colon); port = hostport.substr(colon + 1); }
        }
        if (host.empty()) return false;
        if (port.empty() || port.size() > 5) return false;
        for (char c : port) {
            if (!std::isdigit((unsigned char)c)) return false;
        }
        long p = std::strtol(port.c_str(), nullptr, 10);
        return p >= 1 && p <= 65535;
    }

    // ---------------------------------------------------------------- write callback
    struct WriteCtx {
        std::string* body = nullptr;   // http_request: accumulated body
        size_t cap = 0;
        bool overflow = false;
        const HttpAbortFn* aborted = nullptr;
        HttpHeaderList* headers = nullptr; // http_request: response headers
        std::string hdr_line;              // header callback: partial line

        // SSE mode: incoming bytes are fed through the line parser.
        const std::function<void(const std::string&)>* on_event = nullptr;
        std::string err_body;          // SSE mode: body snippet for error responses
        std::string dec;               // bytes not yet handed to on_event
        size_t scanned = 0;            // scan resume point in dec
        bool done = false;             // "[DONE]" seen
        bool got_data = false;         // at least one "data:" line seen
        bool line_overflow = false;
    };

    // Hands complete "data:" lines of ctx.dec to the event callback. With
    // final_flush an unterminated last line is processed as well.
    void parse_sse_lines(WriteCtx& c, bool final_flush) {
        if (final_flush && !c.dec.empty() && c.dec.back() != '\n') c.dec += '\n';
        size_t start = 0;
        while (!c.done) {
            size_t e = c.dec.find('\n', c.scanned);
            if (e == std::string::npos) {
                c.scanned = c.dec.size(); // nothing left to scan
                break;
            }
            if (e - start > kMaxSseLine) {
                c.line_overflow = true;
                break;
            }
            std::string line = c.dec.substr(start, e - start);
            start = e + 1;
            c.scanned = start;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.compare(0, 5, "data:") != 0) continue;
            c.got_data = true;
            std::string payload = line.substr(5);
            if (!payload.empty() && payload[0] == ' ') payload.erase(0, 1);
            if (payload == "[DONE]") {
                c.done = true;
                break;
            }
            L_TRACE("sse data: %s", !log_::wire() && payload.size() > 200
                        ? payload.substr(0, 200).c_str() : payload.c_str());
            (*c.on_event)(payload);
        }
        c.dec.erase(0, start);
        c.scanned = (c.scanned >= start) ? c.scanned - start : 0;
    }

    // True when the caller supplied an abort callback AND it signals.
    // (The callback itself may be an empty std::function - calling it then
    // throws std::bad_function_call, so check emptiness first.)
    bool abort_signalled(const HttpAbortFn* p) {
        return p && static_cast<bool>(*p) && (*p)();
    }

    size_t write_cb(char* data, size_t sz, size_t n, void* ud) {
        WriteCtx& c = *(WriteCtx*)ud;
        size_t total = sz * n;
        if (c.on_event) {
            if (c.err_body.size() < 64 * 1024) c.err_body.append(data, total);
            c.dec.append(data, total);
            if (c.dec.size() > kMaxSseLine) {
                c.line_overflow = true;
                return 0; // abort the transfer
            }
            parse_sse_lines(c, false);
            return total;
        }
        c.body->append(data, total);
        if (c.body->size() > c.cap) {
            c.overflow = true;
            return 0; // abort the transfer
        }
        if (abort_signalled(c.aborted)) return 0;
        return total;
    }

    // Progress callback: lets an abort take effect even while no data
    // arrives (e.g. during prompt processing).
    int xfer_cb(void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        WriteCtx& c = *(WriteCtx*)ud;
        return abort_signalled(c.aborted) ? 1 : 0;
    }

    // Header callback: collects the response headers (status line included,
    // so the first empty-line separator and anything before it is skipped).
    size_t header_cb(char* data, size_t sz, size_t n, void* ud) {
        WriteCtx& c = *(WriteCtx*)ud;
        size_t total = sz * n;
        if (!c.headers || c.headers->size() >= 128) return total;
        c.hdr_line.append(data, total);
        size_t e = c.hdr_line.find('\n');
        if (e == std::string::npos) return total; // incomplete line, wait
        std::string l = c.hdr_line.substr(0, e);
        c.hdr_line.erase(0, e + 1);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (l.empty()) { c.hdr_line.clear(); return total; } // end of header block
        size_t colon = l.find(':');
        if (colon == std::string::npos) return total;
        HttpHeader h;
        h.name = l.substr(0, colon);
        h.value = l.substr(colon + 1);
        size_t b = h.value.find_first_not_of(" \t");
        h.value = (b == std::string::npos) ? std::string()
                                           : h.value.substr(b);
        c.headers->push_back(std::move(h));
        return total;
    }

    // RAII helpers
    struct EasyHandle {
        CURL* h;
        explicit EasyHandle(CURL* x) : h(x) {}
        ~EasyHandle() { if (h) curl_easy_cleanup(h); }
    };
    struct SlistGuard {
        curl_slist* l = nullptr;
        ~SlistGuard() { curl_slist_free_all(l); }
    };

    // Builds the header list: caller headers (CRLF-checked) plus defaults.
    void setup_headers(SlistGuard& sg, const HttpHeaderList& extra, const char* accept,
                       bool force_json) {
        std::vector<std::string> owned;
        owned.push_back(std::string("Accept: ") + accept);
        owned.push_back("User-Agent: llama-tui/1.0");
        // Suppress curl's automatic "Expect: 100-continue" for request bodies
        // over 1 MB: it costs a 1 s stall and confuses servers/proxies that
        // answer without "100 Continue". An empty-valued header removes
        // curl's default.
        owned.push_back("Expect:");
        if (force_json) owned.push_back("Content-Type: application/json");
        for (const auto& e : extra) {
            if (e.name.empty() || has_crlf(e.name) || has_crlf(e.value)) continue; // no header injection
            owned.push_back(e.name + ": " + e.value);
        }
        for (const auto& s : owned) sg.l = curl_slist_append(sg.l, s.c_str());
    }

} // namespace

HttpResult http_request(const std::string& url, const std::string& method,
                        const std::string& body,
                        const HttpHeaderList& extra_headers,
                        long timeout_sec,
                        const HttpAbortFn& aborted,
                        size_t max_body_bytes) {
    curl_init_once();
    HttpResult res;
    if (!valid_url(url)) {
        res.error = "Invalid URL (only http:// and https:// are supported): " + url;
        return res;
    }
    if (max_body_bytes == 0) max_body_bytes = kMaxBodyBytes;

    CURL* raw = curl_easy_init();
    if (!raw) {
        res.error = "curl_easy_init failed";
        return res;
    }
    EasyHandle eh(raw);

    WriteCtx ctx;
    ctx.body = &res.body;
    ctx.cap = max_body_bytes;
    ctx.aborted = &aborted;
    ctx.headers = &res.headers;

    SlistGuard sg;
    setup_headers(sg, extra_headers, "*/*", !body.empty());

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(raw, CURLOPT_URL, url.c_str());
    curl_easy_setopt(raw, CURLOPT_HTTPHEADER, sg.l);
    curl_easy_setopt(raw, CURLOPT_CUSTOMREQUEST, method.c_str());
    // T19: the connect timeout is its own setting (CONNECT_TIMEOUT, default
    // 30 s) - it used to be the request timeout, and CONNECT_TIMEOUT was
    // ignored entirely. LOW_SPEED_TIME stays the idle deadline of the call.
    curl_easy_setopt(raw, CURLOPT_CONNECTTIMEOUT, http_connect_timeout());
    // idle approximation: fail when the transfer stays below 1 byte/s
    curl_easy_setopt(raw, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(raw, CURLOPT_LOW_SPEED_TIME, timeout_sec);
    curl_easy_setopt(raw, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(raw, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    curl_easy_setopt(raw, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(raw, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(raw, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(raw, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(raw, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(raw, CURLOPT_ACCEPT_ENCODING, ""); // auto-decode gzip/br/zstd
    curl_easy_setopt(raw, CURLOPT_ERRORBUFFER, errbuf);
    if (const char* ca = find_ca_bundle()) curl_easy_setopt(raw, CURLOPT_CAINFO, ca);
    if (g_insecure) {
        curl_easy_setopt(raw, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(raw, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    // POSTFIELDS + explicit size, NOT COPYPOSTFIELDS: libcurl 8.24.0 switches
    // COPYPOSTFIELDS to chunked encoding for bodies >= 8 MB and then sends an
    // EMPTY body (observed: 7 MB -> Content-Length, 8 MB+ -> "Transfer-Encoding:
    // chunked" with zero chunks). llama-server parses that as "" and answers
    // 400 "parse_error.101 ... attempting to parse an empty input" - which hit
    // every multimodal request whose base64 images pushed the body past 8 MB.
    // POSTFIELDS uses the pointer directly (valid for the synchronous perform)
    // and the explicit size forces Content-Length at any body size.
    if (!body.empty()) {
        curl_easy_setopt(raw, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(raw, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body.size());
    }

    long long t0 = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
    CURLcode rc = curl_easy_perform(raw);
    long status = 0;
    curl_easy_getinfo(raw, CURLINFO_RESPONSE_CODE, &status);
    res.status = status;
    L_DEBUG("http %s %s -> %ld (%lld ms, %zu B)", method.c_str(), mask_url(url).c_str(),
            status, std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count() - t0,
            res.body.size());
    if (log_::wire() && !res.body.empty()) {
        L_TRACE("http body [%s]: %s", method.c_str(),
                res.body.size() > 4000 ? res.body.substr(0, 4000).c_str()
                                       : res.body.c_str());
    }

    if (rc == CURLE_OK) {
        // done
    } else if (rc == CURLE_WRITE_ERROR && ctx.overflow) {
        res.error = "Response too large";
    } else if (rc == CURLE_WRITE_ERROR || rc == CURLE_ABORTED_BY_CALLBACK) {
        res.error = "aborted";
    } else if (rc == CURLE_OPERATION_TIMEDOUT) {
        L_WARN("http timeout: %s %s after %lds", method.c_str(), url.c_str(),
               g_connect_timeout_sec.load());
        res.error = "Timeout";
    } else {
        res.error = errbuf[0] ? errbuf : curl_easy_strerror(rc);
    }
    return res;
}

bool http_sse(const std::string& url, const std::string& body,
              const HttpHeaderList& extra_headers,
              const HttpAbortFn& aborted,
              const std::function<void(const std::string&)>& on_event,
              std::string& err, long& status, const std::string& method,
              bool* saw_done) {
    curl_init_once();
    status = 0;
    err.clear();
    if (!valid_url(url)) {
        err = "Invalid URL (only http:// and https:// are supported): " + url;
        return false;
    }

    CURL* raw = curl_easy_init();
    if (!raw) {
        err = "curl_easy_init failed";
        return false;
    }
    EasyHandle eh(raw);

    WriteCtx ctx;
    ctx.aborted = &aborted;
    ctx.on_event = &on_event;

    SlistGuard sg;
    setup_headers(sg, extra_headers, "text/event-stream", true);

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(raw, CURLOPT_URL, url.c_str());
    curl_easy_setopt(raw, CURLOPT_HTTPHEADER, sg.l);
    if (method == "GET") {
        curl_easy_setopt(raw, CURLOPT_HTTPGET, 1L);
    } else {
        curl_easy_setopt(raw, CURLOPT_POST, 1L);
        // POSTFIELDS + explicit size instead of COPYPOSTFIELDS: see the comment in
        // http_request - COPYPOSTFIELDS sends an empty chunked body for >= 8 MB.
        curl_easy_setopt(raw, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(raw, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body.size());
    }
    curl_easy_setopt(raw, CURLOPT_CONNECTTIMEOUT, g_connect_timeout_sec.load());
    // No idle/low-speed kill here, unlike the webui's fetch(): llama-server
    // sends nothing while it processes the prompt (no SSE comments), so a
    // long prefill or a model load would trip an idle timer and abort a
    // perfectly healthy stream. The one overall deadline below covers truly
    // dead connections instead.
    curl_easy_setopt(raw, CURLOPT_TIMEOUT, g_sse_deadline_sec.load());
    curl_easy_setopt(raw, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(raw, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    curl_easy_setopt(raw, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(raw, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(raw, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(raw, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(raw, CURLOPT_ERRORBUFFER, errbuf);
    if (const char* ca = find_ca_bundle()) curl_easy_setopt(raw, CURLOPT_CAINFO, ca);
    if (g_insecure) {
        curl_easy_setopt(raw, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(raw, CURLOPT_SSL_VERIFYHOST, 0L);
    }

    CURLcode rc = curl_easy_perform(raw);
    long st = 0;
    curl_easy_getinfo(raw, CURLINFO_RESPONSE_CODE, &st);
    status = st;

    if (ctx.line_overflow) {
        err = "SSE line too large";
        return false;
    }

    // T10: transfer errors FIRST. The old order checked the HTTP status
    // before the curl result: with no response at all (server holds the
    // connection, connect refused) st == 0 and the user got a bare
    // "HTTP 0" - the timeout/abort/connect messages were unreachable.
    if (rc != CURLE_OK) {
        if (rc == CURLE_OPERATION_TIMEDOUT) {
            L_WARN("sse timeout: %s after %lds (status %ld)", url.c_str(),
                   g_sse_deadline_sec.load(), st);
            err = st == 0
                ? "Stream timeout: no response within " + std::to_string(g_sse_deadline_sec.load()) +
                      " s (server may still be processing; raise SSE_TIMEOUT)"
                : "Stream timeout after " + std::to_string(g_sse_deadline_sec.load()) +
                      " s (raise SSE_TIMEOUT for longer generations)";
        }
        else if (rc == CURLE_WRITE_ERROR || rc == CURLE_ABORTED_BY_CALLBACK) err = "aborted";
        else err = errbuf[0] ? errbuf : curl_easy_strerror(rc);
        return false;
    }
    if (st < 200 || st >= 300) {
        // error response: report status plus a snippet of the body
        const std::string& b = ctx.err_body;
        err = "HTTP " + std::to_string(st) + (b.empty() ? "" : ": " + b.substr(0, 2000));
        return false;
    }

    // process the unterminated tail (servers that close without [DONE])
    parse_sse_lines(ctx, true);

    if (saw_done) *saw_done = ctx.done;
    if (ctx.done || ctx.got_data) return true;
    err = "Empty response (no SSE data)";
    return false;
}