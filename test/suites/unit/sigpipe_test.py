#!/usr/bin/env python3
"""Unit tests for builtin_tools::run_in_container (T03: SIGPIPE survival).

Compiles test/unit/sigpipe_test.cpp against src/ and runs it; the binary
prints its own check summary and exits non-zero on any failure.
"""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", ".."))


def main() -> int:
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "sigpipe_test")
        proc = subprocess.run(
            ["g++", "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
             "-I" + os.path.join(ROOT, "src"),
             "-o", exe, os.path.join(ROOT, "test", "unit", "sigpipe_test.cpp")],
            capture_output=True, text=True)
        if proc.returncode != 0:
            print(proc.stdout + proc.stderr)
            print("sigpipe_test: build FAILED")
            return 1
        run = subprocess.run([exe], capture_output=True, text=True)
        print(run.stdout, end="")
        if run.stderr:
            print(run.stderr, end="", file=sys.stderr)
        return run.returncode


if __name__ == "__main__":
    sys.exit(main())