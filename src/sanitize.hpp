// Sanitiser for untrusted text (server strings, model output, tool results).
// Shared by llama-stats (render.cpp) and llama-tui (main.cpp) so both strip
// terminal control sequences identically - a hostile or buggy server must not
// be able to drive the terminal (set clipboard, change title, clear screen,
// recolour, ...) through any string it hands us.
#pragma once

#include <string>
#include <cstdint>
#include <cwchar>
#include <cctype>
#include "json.hpp" // mj::utf8_decode

// Rough width table, only used when wcwidth() has no answer (e.g. glibc in
// the "C" locale returns -1 for every non-ASCII character).
inline int fallback_width(uint32_t cp) {
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x200B && cp <= 0x200F) ||
        (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0x20D0 && cp <= 0x20FF)) return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1F64F) ||
        (cp >= 0x1F900 && cp <= 0x1F9FF) || (cp >= 0x20000 && cp <= 0x3FFFD)) return 2;
    return 1;
}

// Display width in terminal cells of one code point (emoji/CJK = 2,
// combining marks = 0, control characters = 0). Shared so llama-tui and
// llama-stats count cells identically.
inline int char_cells(uint32_t cp) {
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if (cp < 0x7F) return 1;
    int w = wcwidth((wchar_t)cp);
    return w >= 0 ? w : fallback_width(cp);
}

// Neutralise llama-server media markers in untrusted text. A vision server
// randomises its marker per start ("<__media_XXXX__>", legacy literal
// "<__media__>") and publishes it via /props (llama.cpp issues #27249,
// #21955, #25285): a marker in message text without a matching image makes
// mtmd tokenization fail with a permanent HTTP 400 "Failed to tokenize
// prompt", wedging the whole session. An agent that curls /props as a tool
// call puts the marker straight into the history - so scrub markers from
// tool results and outgoing message text before they reach the server.
// Markers are replaced by the literal "[media-marker]".
inline std::string scrub_media_markers(const std::string& s) {
    if (s.find("<__media") == std::string::npos) return s;
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        // "<__media" + (random part | empty) + "__>": the randomized form is
        // "<__media_" + random + "__>", the legacy literal "<__media__>" is
        // "<__media" + "__>" - one underscore short, so match the 8-char
        // stem and validate the middle instead.
        if (s.compare(i, 8, "<__media") == 0) {
            size_t j = s.find("__>", i + 8);
            if (j != std::string::npos && j - i <= 128) {
                bool ok = true;
                for (size_t k = i + 8; k < j; k++) {
                    char c = s[k];
                    if (!std::isalnum((unsigned char)c) && c != '_') {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    out += "[media-marker]";
                    i = j + 3;
                    continue;
                }
            }
        }
        out += s[i++];
    }
    return out;
}

// Make untrusted text safe to print: no terminal control sequences, no
// layout-breaking control characters. Keeps '\n'; tabs become four spaces;
// invalid UTF-8 becomes U+FFFD. C0/C1 controls (including ESC and CR), DEL,
// bidi overrides and the unicode isolate controls are dropped.
inline std::string sanitize_text(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        uint32_t cp;
        size_t len;
        bool ok = mj::utf8_decode(s, i, cp, len);
        if (!ok) {
            out += "\xEF\xBF\xBD"; // replacement character
        } else if (cp == '\n') {
            out += '\n';
        } else if (cp == '\t') {
            out += "    ";
        } else if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp < 0xA0) ||
                   (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069)) {
            // ESC, CR, other C0/C1 controls and bidi/isolate overrides: dropped
        } else {
            out.append(s, i, len);
        }
        i += len;
    }
    return out;
}