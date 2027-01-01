// Unit test for T03: run_in_container must survive the child dying before
// its stdin was read (EPIPE / SIGPIPE). The harness forks the real code
// path; a SIGPIPE would kill it with signal 13 (exit 141).
#include "builtin_tools.hpp"

#include <cstdio>
#include <cstdlib>

namespace mcp {
// The only mcp.cpp symbol builtin_tools.hpp needs here.
std::string docker_container() { return "sandbox"; }
}

static int failures = 0;

static void check(bool ok, const char* name) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) failures++;
}

int main() {
    // What main() does for the real app: SIGPIPE must not kill the process.
    signal(SIGPIPE, SIG_IGN);

    // A fake docker on PATH (run_in_container execs `docker exec -i ...`).
    const char* setup =
        "mkdir -p /tmp/llama-tui-sigpipe-bin && "
        "printf '#!/bin/sh\\nshift; shift; [ \"$1\" = \"-i\" ] && shift; "
        "shift\\nexec \"$@\"\\n' > /tmp/llama-tui-sigpipe-bin/docker && "
        "chmod +x /tmp/llama-tui-sigpipe-bin/docker";
    if (system(setup) != 0) { printf("FAIL setup\n"); return 1; }
    setenv("PATH", "/tmp/llama-tui-sigpipe-bin", 1);

    // Child exits immediately without reading stdin; 100 KB stdin data
    // exceeds the pipe buffer, so the write gets EPIPE.
    builtin_tools::CapResult r = builtin_tools::run_in_container(
        {"/bin/sh", "-c", "exit 1"}, std::string(100000, 'a'), 5);
    check(r.status == 1, "exit status 1 reported (no SIGPIPE death)");
    check(r.err.empty(), "no transport error");

    // Same via a command that fails on its own with a message (dir-guard style).
    r = builtin_tools::run_in_container(
        {"/bin/sh", "-c",
         "d=$(dirname -- /nonexistent/x); "
         "[ -d \"$d\" ] || { echo 'error: dir does not exist' >&2; exit 1; }"},
        std::string(100000, 'b'), 5);
    check(r.status == 1, "second call also survives");
    check(r.out.find("does not exist") != std::string::npos,
          "stderr captured");

    return failures ? 1 : 0;
}