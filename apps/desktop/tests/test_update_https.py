"""Optional Linux end-to-end test with a private TLS CA, in a network-isolated container.

Run as root with --network none and --add-host github.com:127.0.0.1
--add-host release-assets.githubusercontent.com:127.0.0.1, then pass the
nbtv_test_update executable as the sole argument. Both names must be loopback.
"""
import hashlib
import http.server
import os
from pathlib import Path
import platform
import shutil
import socket
import ssl
import subprocess
import sys
import tarfile
import tempfile
import threading

driver = Path(sys.argv[1]).resolve()
for host in ("github.com", "release-assets.githubusercontent.com"):
    addresses = {r[4][0] for r in socket.getaddrinfo(host, 443)}
    if addresses != {"127.0.0.1"}:
        raise SystemExit(f"Local-only test requires {host} to resolve exclusively to 127.0.0.1")

with tempfile.TemporaryDirectory(prefix="nbtv-tls-") as tmp:
    base = Path(tmp)
    arch = "arm64" if platform.machine() == "aarch64" else "x86_64"
    name = "NBeeTv-9.8.7-linux-" + arch
    payload = base / name
    (payload / "models").mkdir(parents=True)
    (payload / "models/future.bin").write_bytes(b"model")
    for path in ("LICENSE", "README.md", "THIRD-PARTY-LICENSES.txt", "nbtv-rx", "nbtv-tx", "nbtv-sim",
                 "nbtv-chan", "nbtv-learned", "nbtv-voice", "nbtv-duplex"):
        (payload / path).write_bytes(b"fixture")
    shutil.copy2(driver, payload / "nbtv-gui")
    filename = name + ".tar.gz"
    archive = base / filename
    with tarfile.open(archive, "w:gz") as tar:
        tar.add(payload, arcname=name)
    manifest = (hashlib.sha256(archive.read_bytes()).hexdigest() + "  " + filename + "\n").encode()
    requests = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def reply(self, code, body=b"", location=None):
            self.send_response(code)
            self.send_header("Content-Length", str(len(body)))
            if location:
                self.send_header("Location", location)
            self.end_headers()
            self.wfile.write(body)

        def do_HEAD(self):
            requests.append(("HEAD", self.path))
            if self.path == "/pepefrog1234/NBeeTv/releases/latest":
                self.reply(302, location="https://github.com/pepefrog1234/NBeeTv/releases/tag/v9.8.7")
            else:
                self.reply(404)

        def do_GET(self):
            requests.append(("GET", self.path))
            prefix = "/pepefrog1234/NBeeTv/releases/download/v9.8.7/"
            if self.path.startswith(prefix):
                self.reply(302, location="https://release-assets.githubusercontent.com/fixture/" + self.path[len(prefix):])
            elif self.path == "/fixture/SHA256SUMS.txt":
                self.reply(200, manifest)
            elif self.path == "/fixture/" + filename:
                self.reply(200, archive.read_bytes())
            else:
                self.reply(404)

    key, cert = base / "test.key", base / "test.crt"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1", "-subj", "/CN=github.com",
                    "-addext", "subjectAltName=DNS:github.com,DNS:release-assets.githubusercontent.com",
                    "-keyout", key, "-out", cert], check=True, stderr=subprocess.DEVNULL)
    with http.server.ThreadingHTTPServer(("127.0.0.1", 443), Handler) as server:
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, key)
        server.socket = tls.wrap_socket(server.socket, server_side=True)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        environment = {**os.environ, "XDG_DATA_HOME": str(base / "prefs"), "SSL_CERT_FILE": str(cert),
                       "CURL_CA_BUNDLE": str(cert), "NO_PROXY": "*", "no_proxy": "*"}
        subprocess.run([driver, "check-consent", "9.8.7"], env=environment, check=True, timeout=40)
        server.shutdown()
    assert [method for method, _ in requests] == ["HEAD", "HEAD", "GET", "GET", "GET", "GET"], requests
    print("PASS private HTTPS: decline, single consent, two verified redirects, download, SHA-256 and delayed restart")
