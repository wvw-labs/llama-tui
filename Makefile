CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
# -Wl,-z,noexecstack at link time (not -Wa,--noexecstack): the Alpine static
# libs record that assembler option in their LTO objects; passing it via -Wa
# makes lto-wrapper warn "Extra option to '-Xassembler'". The linker flag is
# the canonical way and keeps lto-wrapper quiet.
LDFLAGS ?= -pthread
# No -Wa,--noexecstack at compile time: gcc passes it to lto-wrapper as an
# extra '-Xassembler' option when LTO objects are linked, which triggers
# "Extra option to '-Xassembler'". The link-time flag above is sufficient.

# Build hardening (always on, on top of whatever CXXFLAGS/LDFLAGS the user
# passes):
#   -fstack-protector-strong  stack canaries against buffer overflows
#   -D_FORTIFY_SOURCE=2       checked libc string/buffer functions (needs -O2,
#                             which CXXFLAGS already sets)
#   -Wl,-z,relro,-z,now       full RELRO: GOT read-only + bind-now, so the
#                             loader cannot be tricked into late relocations
HARDENING_CXX := -fstack-protector-strong -D_FORTIFY_SOURCE=2
HARDENING_LD  := -Wl,-z,relro,-z,now

# Version string baked into the binaries at build time: the tag when building
# on/near a tag, else the short hash (+ "-dirty" for uncommitted changes).
# Falls back to "unknown" outside a git checkout (e.g. tarball builds).
VERSION := $(shell git describe --tags --always --dirty 2>/dev/null || echo unknown)

# Shared libraries (identical for both binaries - no code duplication).
LIB_SRC := src/http.cpp
LIB_HDR := src/http.hpp src/json.hpp src/log.hpp

# Static libcurl (+ OpenSSL, zlib, zstd, c-ares, idn2, psl, nghttp2, brotli)
# for the HTTP layer - http:// and https:// alike, no runtime dependency and
# no forked curl binary. `make deps` populates .deps/lib/ once (see
# scripts/fetch-deps.sh). --start-group resolves the mutual dependencies.
CURL_LIBS := -Wl,--start-group $(wildcard .deps/lib/*.a) -Wl,--end-group
CURL_INC  := -I.deps/x/usr/include

# llama-tui: chat client (mcp.cpp: the mcp.json MCP client)
TUI_SRC := src/main.cpp src/mcp.cpp
# Headers the TUI binary depends on (make would otherwise not rebuild on
# header-only changes).
TUI_HDR := src/builtin_tools.hpp src/mcp.hpp src/skills.hpp src/sanitize.hpp
# llama-stats: read-only dashboard (uses the shared http/json libs)
STATS_SRC := src/stats_main.cpp src/prom.cpp src/stats.cpp src/render.cpp src/tui.cpp
STATS_HDR := src/prom.hpp src/stats.hpp src/render.hpp src/tui.hpp

# Statically linked: the binary has no runtime dependencies and therefore runs
# on any Linux distribution (not just Alpine/musl).
#
# Note: build against musl (Alpine). musl has no NSS modules, so getaddrinfo()
# works in a static binary - a known problem of statically linked glibc
# binaries does not apply here. With glibc the link prints a getaddrinfo
# warning and name resolution needs the matching glibc at runtime (numeric IPs
# and /etc/hosts-only setups usually still work); on glibc older than 2.34
# std::thread in a static binary may additionally need
#   -Wl,--whole-archive -lpthread -Wl,--no-whole-archive
# (pass it via LDFLAGS). Use `make dynamic` for glibc systems.
#
# -static-pie: statically linked AND position-independent, so the kernel can
# still apply ASLR to the binary (a plain -static -no-pie ELF is loaded at a
# fixed address). musl and modern glibc/binutils support it. If your toolchain
# lacks static-PIE support, fall back to the classic (non-ASLR) static ELF:
#   make STATIC_FLAGS="-static -no-pie"
STATIC_FLAGS := -static-pie

all: llama-tui llama-stats

llama-tui: $(TUI_SRC) $(TUI_HDR) $(LIB_SRC) $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $(CURL_INC) $(HARDENING_CXX) $(STATIC_FLAGS) $(LDFLAGS) $(HARDENING_LD) -o $@ $(TUI_SRC) $(LIB_SRC) $(CURL_LIBS)

# Standalone static binary for the dashboard; shares http/json with llama-tui.
llama-stats: $(STATS_SRC) $(LIB_SRC) $(LIB_HDR) $(STATS_HDR)
	$(CXX) $(CXXFLAGS) -DVERSION='"$(VERSION)"' $(CURL_INC) $(HARDENING_CXX) $(STATIC_FLAGS) $(LDFLAGS) $(HARDENING_LD) -o $@ $(STATS_SRC) $(LIB_SRC) $(CURL_LIBS)

# Release build: static + stripped (smaller)
release: all
	strip llama-tui llama-stats

# Dynamically linked builds (development/debugging, or glibc systems).
# Each has its own output name so it never shadows the static binary in make's
# up-to-date check.
llama-tui-dynamic: $(TUI_SRC) $(TUI_HDR) $(LIB_SRC) $(LIB_HDR)
	$(CXX) $(CXXFLAGS) $(CURL_INC) $(HARDENING_CXX) $(LDFLAGS) $(HARDENING_LD) -o $@ $(TUI_SRC) $(LIB_SRC) $(CURL_LIBS)

llama-stats-dynamic: $(STATS_SRC) $(LIB_SRC) $(LIB_HDR) $(STATS_HDR)
	$(CXX) $(CXXFLAGS) -DVERSION='"$(VERSION)"' $(CURL_INC) $(HARDENING_CXX) $(LDFLAGS) $(HARDENING_LD) -o $@ $(STATS_SRC) $(LIB_SRC) $(CURL_LIBS)

dynamic: llama-tui-dynamic llama-stats-dynamic

# ThreadSanitizer build (T17): catches data races in the UI/worker/aux
# threads. Dynamically linked (TSan + static-pie is fragile), -O1 for
# readable stack traces.
llama-tui-tsan: $(TUI_SRC) $(TUI_HDR) $(LIB_SRC) $(LIB_HDR)
	$(CXX) $(CXXFLAGS) -O1 -g -fsanitize=thread $(CURL_INC) $(LDFLAGS) -o $@ $(TUI_SRC) $(LIB_SRC) $(CURL_LIBS)

tsan: llama-tui-tsan

# Fetch the static libraries the HTTP layer links against (once), then scrub
# the '-Xassembler --noexecstack' recorded in their fat-LTO objects so
# lto-wrapper stays quiet at link time.
deps:
	sh scripts/fetch-deps.sh
	sh scripts/scrub-lto-assembler-flags.sh

clean:
	rm -f llama-tui llama-tui-dynamic llama-stats llama-stats-dynamic

# Run the whole test suite (builds first, then every suite; see
# test/run_tests.py). Each suite is self-contained - it starts the mock
# servers it needs on free ports.
test:
	python3 test/run_tests.py

# Regenerate the README screenshots (docs/screenshots/*.png). Needs the
# dynamic build and Pillow (pip install pillow). Uses the mock servers;
# screenshots-live does the same against a real llama-server instead
# (LLAMA_LIVE_URL, default http://llama:8080).
screenshots: llama-tui-dynamic
	python3 test/tools/capture_screenshots.py

screenshots-live: llama-tui-dynamic
	python3 test/tools/capture_screenshots.py --live

.PHONY: all release dynamic deps clean test screenshots screenshots-live