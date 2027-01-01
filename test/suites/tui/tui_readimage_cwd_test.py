#!/usr/bin/env python3
"""T25: read_image is answered on the HOST - its path must stay inside the
working directory.

Before the fix the model could point read_image at any file (/etc/shadow,
~/.ssh/id_rsa, ...) and the bytes went into the model context as a data URL.
After the fix the path is resolved against the CWD (realpath, so symlink
escapes are caught too) and anything outside is refused.
"""
import os
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30

PNG = bytes.fromhex(
    "89504e470d0a1a0a0000000d49484452000000010000000108060000001f15c4"
    "890000000d49444154789c626001000000ffff03000006000557bfabd4"
    "0000000049454e44ae426082")


def phase(tmp, read_path, checks, label):
    with Server("img_server.py", env={"IMG_READ_PATH": read_path}) as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                    cwd=tmp) as tui:
            tui.pump(1.0)
            tui.send_line("read it")
            tui.pump(2.5)
            return tui.text


def main() -> int:
    checks = Checks()
    tmp = tempfile.mkdtemp(prefix="llama-tui-ri-")
    with open(os.path.join(tmp, "a.png"), "wb") as f:
        f.write(PNG)

    # absolute path outside the CWD
    text = phase(tmp, "/etc/hostname", checks, "abs")
    checks.expect_in("absolute path outside refused",
                     "outside the working directory", text)

    # relative escape
    text = phase(tmp, "../etc/hostname", checks, "rel")
    checks.expect_in("relative escape refused",
                     "outside the working directory", text)

    # symlink inside the CWD pointing outside: realpath catches the escape
    link = os.path.join(tmp, "leak.png")
    os.symlink("/etc/hostname", link)
    text = phase(tmp, "leak.png", checks, "symlink")
    checks.expect_in("symlink escape refused", "outside the working directory", text)

    # plain relative path inside the CWD still works
    text = phase(tmp, "a.png", checks, "inside")
    checks.expect_in("path inside the CWD works", "that is a.png", text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())