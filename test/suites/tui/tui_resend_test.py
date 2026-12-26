#!/usr/bin/env python3
"""Regression test: resending a message with an image attachment must not
stack the identical user message twice in the history.

The resend dedup compares the message text; image messages carry a multimodal
content ARRAY, which the old string-only comparison missed - after a failed/
interrupted turn the same message sat in the history twice and the model
complained "the user keeps resending the same message".

Flow: attach a.png via /img, send "ping SLOW" (the mock answers slowly after
a read_image round), Ctrl+C during the answer -> interrupted turn with the
user message intact. Resend "ping SLOW": the dedup must recognise the array
message and replace the turn, so the mock sees the message only once."""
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


def main() -> int:
    checks = Checks()
    tmp = tempfile.mkdtemp(prefix="llama-tui-resend-")
    with open(os.path.join(tmp, "a.png"), "wb") as f:
        f.write(PNG)

    with Server("resend_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS, cwd=tmp) as tui:
            tui.pump(1.0)
            checks.expect_in("connected", "Connected", tui.text)

            # turn 1: image attached -> multimodal user message; abort during
            # the (slow) answer -> interrupted turn, user message intact
            tui.send_line("/img a.png")
            tui.pump(0.6)
            checks.expect_in("image attached", "Attached a.png", tui.text)
            tui.send_line("ping SLOW")
            tui.pump(2.0)  # tool round + a few words of the slow answer
            tui.send(b"\x03")  # Ctrl+C
            tui.pump(1.0)
            checks.expect_in("turn aborted", "Generation aborted", tui.text)

            # turn 2: resend the same text - the dedup must replace turn 1
            tui.send_line("ping SLOW")
            tui.pump(7.0)  # tool round + slow answer (~4 s)
            checks.expect_in("resend answered", "once, single user message",
                             tui.text)
            checks.check("no stacked duplicate in the history",
                         "DUPLICATE" not in tui.text)

    os.unlink(os.path.join(tmp, "a.png"))
    os.rmdir(tmp)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())