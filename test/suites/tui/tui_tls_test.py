#!/usr/bin/env python3
"""HTTPS end-to-end against a TLS server with a self-signed certificate.

Covers the statically linked libcurl path (http:// and https:// share it):
  - without a CA: the connection fails with a clear SSL error
  - LLAMA_TUI_CA_BUNDLE=<cert>: connects and a chat turn works over TLS
  - LLAMA_TUI_INSECURE=1: connects (curl -k semantics)
The certificate is generated at runtime (needs the `cryptography` package;
the suite skips when it is unavailable).
"""
import json
import os
import socket
import ssl
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, TuiApp

COLS, ROWS = 100, 30


def make_cert(dirpath: str):
    """Self-signed cert for 127.0.0.1; returns (cert_path, key_path)."""
    import datetime
    import ipaddress
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    from cryptography.x509.oid import NameOID

    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "localhost")])
    now = datetime.datetime.now(datetime.timezone.utc)
    cert = (x509.CertificateBuilder()
            .subject_name(name).issuer_name(name)
            .public_key(key.public_key())
            .serial_number(x509.random_serial_number())
            .not_valid_before(now)
            .not_valid_after(now + datetime.timedelta(days=1))
            .add_extension(x509.SubjectAlternativeName(
                [x509.DNSName("localhost"),
                 x509.IPAddress(ipaddress.IPv4Address("127.0.0.1"))]), False)
            .sign(key, hashes.SHA256()))
    cert_path = os.path.join(dirpath, "cert.pem")
    key_path = os.path.join(dirpath, "key.pem")
    with open(cert_path, "wb") as f:
        f.write(cert.public_bytes(serialization.Encoding.PEM))
    with open(key_path, "wb") as f:
        f.write(key.private_bytes(serialization.Encoding.PEM,
                                  serialization.PrivateFormat.TraditionalOpenSSL,
                                  serialization.NoEncryption()))
    return cert_path, key_path


class Handler(BaseHTTPRequestHandler):
    def _json(self, obj):
        body = json.dumps(obj).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/props":
            self._json({"model_path": "/m/tls-model.gguf", "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 2048}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "tls-model"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self.send_error(404)

    def do_POST(self):  # /v1/chat/completions, SSE over chunked TLS
        ln = int(self.headers.get("Content-Length", 0))
        self.rfile.read(ln)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()

        def chunk(s):
            self.wfile.write(("%x\r\n" % len(s)).encode() + s.encode() + b"\r\n")
            self.wfile.flush()

        chunk("data: " + json.dumps(
            {"choices": [{"delta": {"content": "TLS-ANSWER-OK"}}]}) + "\n\n")
        chunk("data: [DONE]\n\n")
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()

    def log_message(self, *a):
        pass


def main() -> int:
    checks = Checks()
    try:
        import cryptography  # noqa: F401
    except ImportError:
        print("SKIP: cryptography package not available")
        return 0

    tmp = tempfile.mkdtemp(prefix="llama-tui-tls-")
    cert, key = make_cert(tmp)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    url = f"https://127.0.0.1:{port}"

    # wait until the TLS server accepts connections
    for _ in range(100):
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                break
        except OSError:
            time.sleep(0.05)

    # 1. no CA configured: clear SSL error, app stays usable
    with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
        tui.pump(2.0)
        checks.expect_in("no CA: SSL certificate problem shown",
                         "SSL certificate problem", tui.text)
        checks.check("no CA: app still alive", tui.alive())

    # 2. CA bundle: connect + a full chat turn over TLS
    with TuiApp("llama-tui-dynamic", url=url,
                env={"LLAMA_TUI_CA_BUNDLE": cert}, cols=COLS, rows=ROWS) as tui:
        tui.pump(2.0)
        checks.expect_in("CA_BUNDLE: connected", "Connected:", tui.text)
        tui.send_line("go")
        tui.pump(2.5)
        checks.expect_in("CA_BUNDLE: chat answer over TLS",
                         "TLS-ANSWER-OK", tui.text)

    # 3. INSECURE: connect without any CA (curl -k semantics)
    with TuiApp("llama-tui-dynamic", url=url,
                env={"LLAMA_TUI_INSECURE": "1"}, cols=COLS, rows=ROWS) as tui:
        tui.pump(2.0)
        checks.expect_in("INSECURE: connected", "Connected:", tui.text)

    srv.shutdown()
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())