#!/usr/bin/env python3
"""Test for the image feature.

User side:   /img opens a directory browser (".." + subdirs + image files of
             the CWD, UP/DOWN move, ENTER opens/attaches, BACKSPACE/LEFT up),
             /img <dir> starts the browser there, /img <path> attaches
             directly, /img clear drops the pending images; attached images
             ride along with the next message as image_url parts.
LLM side:    the client injects the read_image tool into every tool list
             and answers it locally with a multimodal tool result
             (text + image_url parts).
"""
import os
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30

# real photos from test/data, copied into the test CWD:
#   slash.jpeg  415x739 JPEG  -> sent as-is (image/jpeg)
#   linus.webp  2240x1419 WebP -> transcoded to png, resized by ImageMagick
#                                 to 2000x1267 ('>2000px' rule)
DATA = os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..", "data"))

# a 1x1 red pixel png and a fake jpeg
PNG = bytes.fromhex(
    "89504e470d0a1a0a0000000d49484452000000010000000108060000001f15c4"
    "890000000d49444154789c626001000000ffff03000006000557bfabd4"
    "0000000049454e44ae426082")
JPG = b"\xff\xd8\xff\xe0" + b"x" * 64 + b"\xff\xd9"


def main() -> int:
    checks = Checks()
    tmp = tempfile.mkdtemp(prefix="llama-tui-img-")
    with open(os.path.join(tmp, "a.png"), "wb") as f:
        f.write(PNG)
    with open(os.path.join(tmp, "b.jpg"), "wb") as f:
        f.write(JPG)
    with open(os.path.join(tmp, "notes.txt"), "w") as f:
        f.write("not an image")
    os.makedirs(os.path.join(tmp, "sub"))
    with open(os.path.join(tmp, "sub", "deep.png"), "wb") as f:
        f.write(PNG)
    # the two real images from test/data
    shutil.copy(os.path.join(DATA, "slash.jpeg"), os.path.join(tmp, "slash.jpeg"))
    shutil.copy(os.path.join(DATA, "linus.webp"), os.path.join(tmp, "linus.webp"))

    with Server("img_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS, cwd=tmp) as tui:
            tui.pump(1.0)

            # --- read_image is injected into the tool list
            tui.send_line("/tools")
            tui.pump(1.0)
            checks.expect_in("read_image listed as built-in", "read_image", tui.text)
            checks.expect_in("built-in count includes read_image + skills tools",
                             "built-in (5 tools)", tui.text)

            # --- /img opens the selector over the CWD images only
            tui.send_line("/img")
            tui.pump(0.6)
            checks.expect_in("selector header", "Select an image", tui.text)
            checks.expect_in("selector lists a.png", "a.png", tui.text)
            checks.expect_in("selector lists b.jpg", "b.jpg", tui.text)
            checks.expect_not_in("selector skips non-images", "notes.txt", tui.text)

            # --- move down to b.jpg (sub/ is listed first) and attach it
            tui.send(b"\x1b[B")  # -> a.png
            tui.send(b"\x1b[B")  # -> b.jpg
            tui.pump(0.3)
            tui.send(b"\r")
            tui.pump(0.6)
            checks.expect_in("ENTER attaches the selected image",
                             "Attached b.jpg", tui.text)

            # --- the next message carries the image (+ marker on screen)
            tui.send_line("look at this")
            tui.pump(1.5)
            checks.expect_in("user message shows the attachment",
                             "You: look at this (+1 image)", tui.text)
            checks.expect_in("model saw the image", "saw image/jpeg image", tui.text)

            # --- /img <path> attaches directly, /img clear drops it
            tui.send_line("/img a.png")
            tui.pump(0.6)
            checks.expect_in("direct path attaches", "Attached a.png", tui.text)
            tui.send_line("/img clear")
            tui.pump(0.6)
            checks.expect_in("/img clear drops pending images",
                             "Pending images dropped", tui.text)

            # --- a real jpeg (415x739, under the caps): rides along as-is
            tui.send_line("/img slash.jpeg")
            tui.pump(0.6)
            checks.expect_in("real jpeg attaches", "Attached slash.jpeg", tui.text)
            tui.send_line("look at the jpeg")
            tui.pump(1.5)
            checks.expect_in("real jpeg sent unconverted",
                             "saw image/jpeg image", tui.text)
            tui.send_line("/img clear")
            tui.pump(0.4)

            # --- the LLM side: read_image tool call, answered client-side
            tui.send_line("what is this file")
            tui.pump(2.0)
            checks.expect_in("tool call announced", "read_image", tui.text)
            checks.expect_in("image loaded by the tool", "Loaded a.png", tui.text)
            checks.expect_in("multimodal tool result", "(+1 image)", tui.text)
            checks.expect_in("model confirms the image", "that is a.png", tui.text)

            # --- selector: ESC cancels
            tui.send_line("/img")
            tui.pump(0.6)
            tui.send(b"\x1b")
            tui.pump(0.6)
            checks.expect_in("ESC cancels the selector",
                             "Image selection cancelled", tui.text)

            # --- directory browser: descend into sub/, attach deep.png
            tui.send_line("/img")
            tui.pump(0.6)
            checks.expect_in("browser shows subdirectories", "sub/", tui.text)
            tui.send(b"\r")  # ENTER on sub/ (dirs are listed first)
            tui.pump(0.4)
            checks.expect_in("ENTER descends into the directory",
                             "Select an image in sub", tui.text)
            checks.expect_in("'..' entry shown in subdir", "  > ..", tui.text)
            tui.send(b"\x1b[B")  # DOWN past ".." to deep.png
            tui.pump(0.3)
            tui.send(b"\r")  # ENTER on deep.png
            tui.pump(0.6)
            checks.expect_in("image from subdir attaches",
                             "Attached sub/deep.png", tui.text)

            # --- BACKSPACE goes back up to the CWD
            tui.send_line("/img sub")
            tui.pump(0.4)
            checks.expect_in("/img <dir> opens the browser there",
                             "Select an image in sub", tui.text)
            tui.send(b"\x7f")  # BACKSPACE -> parent
            tui.pump(0.4)
            checks.expect_in("BACKSPACE goes up",
                             "Select an image in .", tui.text)
            tui.send(b"\x1b")
            tui.pump(0.3)

            # --- in a long session the selector must render at the TAIL of
            # the buffer (regression: it used to render at g_lines[0], hidden
            # above the viewport while still swallowing keys = "frozen" app)
            for i in range(40):
                tui.send_line(f"filler message {i}")
                tui.pump(0.3)
            tui.send_line("/img")
            tui.pump(1.0)
            checks.expect_in("selector visible in a long session",
                             "Select an image", tui.text)
            tui.send(b"\x1b")
            tui.pump(0.4)

            # --- webp: llama-server's stb_image cannot decode it; the client
            # converts to png (ImageMagick/dwebp/ffmpeg) before sending.
            # The real linus.webp (2240x1419) is resized by the converter's
            # '2000x2000>' rule to 2000x1267 on the way.
            # magick first: on IMv7 distros (Alpine) 'convert' is a shim that prints a
            # deprecation warning on every call.
            conv = shutil.which("magick") or shutil.which("convert")
            if conv:
                tui.send_line("/img clear")
                tui.send_line("/img linus.webp")
                tui.pump(1.5)
                checks.expect_in("real webp attaches", "Attached linus.webp", tui.text)
                tui.send_line("look at the webp")
                tui.pump(2.0)
                checks.expect_in("real webp converted to png for the server",
                                 "saw image/png(2000x1267) image", tui.text)

                subprocess.run([conv, "-size", "4x4", "xc:red",
                                os.path.join(tmp, "c.webp")],
                               check=True, capture_output=True)
                tui.send_line("/img clear")
                tui.send_line("/img c.webp")
                tui.pump(0.6)
                checks.expect_in("webp attaches", "Attached c.webp", tui.text)
                tui.send_line("look at the webp")
                tui.pump(1.5)
                checks.expect_in("webp converted to png for the server",
                                 "saw image/png(4x4) image", tui.text)
                os.unlink(os.path.join(tmp, "c.webp"))

                # --- big images are downscaled to the 4 MP cap (2000x2000)
                subprocess.run([conv, "-size", "3000x3000", "xc:navy",
                                os.path.join(tmp, "big.webp")],
                               check=True, capture_output=True)
                tui.send_line("/img clear")
                tui.send_line("/img big.webp")
                tui.pump(1.0)
                checks.expect_in("big webp attaches", "Attached big.webp", tui.text)
                tui.send_line("look at the big one")
                tui.pump(1.5)
                checks.expect_in("big image downscaled to <=2000px",
                                 "saw image/png(2000x2000) image", tui.text)
                os.unlink(os.path.join(tmp, "big.webp"))

        # --- the >=8 MB multimodal regression: three ~2.6 MB pngs (1055x1491,
        # under the 4 MP cap, sent untranscoded) push the chat request past
        # 8 MB. libcurl 8.24.0's COPYPOSTFIELDS sent an EMPTY chunked body
        # there; the mock answers the llama-server style 400 for an empty body.
        bigs = []
        for i in (1, 2, 3):
            p = os.path.join(tmp, "big%d.png" % i)
            subprocess.run([conv, "-size", "1055x1491", "plasma:fractal",
                            "+noise", "Random", "-attenuate", "0.1", "-depth", "8",
                            p], check=True)
            bigs.append(p)
        total = sum(os.path.getsize(p) for p in bigs)
        checks.check("test images exceed 8 MB raw (base64 ~1.33x)", total > 6 * 1024 * 1024)
        with Server("bigimg_server.py") as url_big:
            # IMAGE_KB=0: these images are deliberately ~6 MB encoded
            with TuiApp("llama-tui-dynamic", url=url_big, cols=COLS, rows=ROWS,
                        cwd=tmp, env={"LLAMA_TUI_IMAGE_KB": "0"}) as tui:
                tui.pump(1.0)
                tui.send_line("read big1.png, big2.png and big3.png with read_image")
                tui.pump(4.0)
                checks.expect_in("three big images loaded", "Loaded big3.png", tui.text)
                checks.expect_in("big multimodal request answered",
                                 "all seen", tui.text)
                checks.check("no 400 on the >8 MB request",
                             "rejected" not in tui.text)
                import re as _re
                m = _re.search(r"request was (\d+) bytes", tui.text)
                checks.check("request body arrived intact (>8 MB)",
                             bool(m) and int(m.group(1)) > 8 * 1024 * 1024)
        for p in bigs:
            os.unlink(p)

    # --- IMAGE_KB applies to read_image: slash.jpeg (~150 KB encoded)
    # exceeds a 64 KB cap and is rejected. IMG_READ_PATH must be in the
    # mock's environment, so it gets its own server instance.
    with Server("img_server.py", env={"IMG_READ_PATH": "slash.jpeg"}) as url_cap:
        with TuiApp("llama-tui-dynamic", url=url_cap, cols=COLS, rows=ROWS,
                    cwd=tmp, env={"LLAMA_TUI_IMAGE_KB": "64"}) as tui_cap:
            tui_cap.pump(1.0)
            tui_cap.send_line("what is this file")
            tui_cap.pump(2.5)
    checks.expect_in("read_image KB cap rejects big image",
                     "image too large", tui_cap.text)
    checks.expect_in("read_image KB cap names IMAGE_KB", "IMAGE_KB", tui_cap.text)

    # --- at most 8 images ride along with one message
    smalls = []
    for i in range(9):
        p = os.path.join(tmp, "p%d.png" % i)
        with open(p, "wb") as f:
            f.write(PNG)
        smalls.append(p)
    with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS, cwd=tmp) as tui_lim:
        tui_lim.pump(1.0)
        for i in range(9):
            tui_lim.send_line("/img p%d.png" % i)
            tui_lim.pump(0.4)
    checks.expect_in("image limit per message", "Image limit: 8", tui_lim.text)
    for p in smalls:
        os.unlink(p)

    # cleanup
    for name in ("a.png", "b.jpg", "notes.txt", "slash.jpeg", "linus.webp",
                 os.path.join("sub", "deep.png")):
        try:
            os.unlink(os.path.join(tmp, name))
        except OSError:
            pass
    try:
        os.rmdir(os.path.join(tmp, "sub"))
        os.rmdir(tmp)
    except OSError:
        pass
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())
