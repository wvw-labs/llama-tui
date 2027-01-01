// Minimal HTTP client on top of statically linked libcurl (http:// and
// https:// alike; libcurl handles TLS, chunked transfer and content-encoding).
// Supports: normal request/response and SSE streaming.
//
// The optional `aborted` callback is checked in libcurl's write and progress
// callbacks, so a caller can cancel promptly - also while no data arrives
// (e.g. during prompt processing).
#pragma once

#include <string>
#include <vector>
#include <functional>

struct HttpHeader {
    std::string name;
    std::string value;
};
using HttpHeaderList = std::vector<HttpHeader>;

struct HttpResult {
    long status = 0;
    std::string body;
    std::string error;
    // Response headers (name as sent, value trimmed). Empty on connection
    // errors; used e.g. by the MCP client to pick up Mcp-Session-Id.
    HttpHeaderList headers;
    bool ok() const { return error.empty() && status >= 200 && status < 300; }
    // Value of a response header (case-insensitive), "" when absent.
    std::string header(const std::string& name) const {
        for (const auto& h : headers) {
            if (h.name.size() == name.size()) {
                bool eq = true;
                for (size_t i = 0; i < name.size(); i++) {
                    char a = h.name[i], b = name[i];
                    if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
                    if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
                    if (a != b) { eq = false; break; }
                }
                if (eq) return h.value;
            }
        }
        return {};
    }
};

using HttpAbortFn = std::function<bool()>;

// Sensible cap for the small JSON responses the status endpoints (/props,
// /slots, /metrics, /tools, ...) return. Pass it as http_request's
// max_body_bytes so a hostile or buggy server cannot make us buffer hundreds
// of MB (which the JSON parser would then amplify by >100x).
inline constexpr size_t kHttpJsonBodyCap = 4u * 1024 * 1024; // 4 MB

// URL with credentials masked for logging: userinfo password -> ***
// ("http://user:pw@host" -> "http://user:***@host") and query parameters
// whose name looks secret-like (token/key/secret/pass/auth/apikey) -> ***.
std::string mask_url(const std::string& url);

// Overrides for the internal timeouts (from the environment at startup, and
// changeable at runtime via the /set command). Values <= 0 are ignored.
// Defaults: connect 30 s, SSE stream deadline 1800 s (30 min).
void http_set_connect_timeout(long sec);
void http_set_sse_deadline(long sec);
long http_connect_timeout();
long http_sse_deadline();

// TLS overrides for the statically linked libcurl (LLAMA_TUI_CA_BUNDLE /
// LLAMA_TUI_INSECURE, changeable at runtime via /set). CA_BUNDLE points at a
// PEM bundle (or a single self-signed cert); INSECURE skips verification
// entirely (curl -k semantics) - for self-signed servers.
void http_set_ca_bundle(const std::string& path);
void http_set_insecure(bool on);
std::string http_ca_bundle();
bool http_insecure();

// Synchronous request. timeout_sec applies to connect and to every wait for
// data (idle timeout). If `aborted` returns true the request is cancelled
// (error = "aborted").
//
// max_body_bytes caps how much of the response body is read; a larger body
// fails with "Response too large". 0 (the default) means the library-wide
// maximum (256 MB). Callers that only expect small JSON (status endpoints)
// should pass a small cap so a hostile or buggy server cannot make us buffer
// hundreds of MB.
HttpResult http_request(const std::string& url, const std::string& method,
                        const std::string& body,
                        const HttpHeaderList& extra_headers = {},
                        long timeout_sec = 60,
                        const HttpAbortFn& aborted = nullptr,
                        size_t max_body_bytes = 0);

// SSE streaming. method "POST" (default) sends `body`; "GET" opens the
// stream with a plain GET (used e.g. by the MCP SSE transport). on_event is
// called for every "data:" payload.
// aborted() is polled regularly; if it returns true, streaming stops.
// There is one overall deadline (30 min) covering waiting for the response
// headers (the server may delay them while processing a long prompt) and the
// stream itself.
// Returns true when the stream ended properly: "[DONE]", the terminating
// chunk of a chunked response, or an orderly close of a close-delimited
// response. Returns false on error/abort (err set; status is set if headers
// were received) - including a connection that drops before the end of a
// chunked stream, or a response that contained no SSE data at all.
// saw_done (optional) receives whether the stream ended with "[DONE]" -
// the parser consumes that marker itself, so on_event never sees it.
bool http_sse(const std::string& url, const std::string& body,
              const HttpHeaderList& extra_headers,
              const HttpAbortFn& aborted,
              const std::function<void(const std::string&)>& on_event,
              std::string& err, long& status, const std::string& method = "POST",
              bool* saw_done = nullptr);
