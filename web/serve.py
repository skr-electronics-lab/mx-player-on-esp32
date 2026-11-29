#!/usr/bin/env python3
"""Local server for the MX Player on ESP32 web converter.

Two reasons this exists instead of file://:
  - Web Serial needs a secure context (localhost counts)
  - ffmpeg.wasm's threaded core needs SharedArrayBuffer, which needs
    cross-origin isolation (COOP + COEP)
"""

import http.server
import os
import socket
import socketserver
import threading
import webbrowser

PORT = 8100
ROOT = os.path.dirname(os.path.abspath(__file__))


class Handler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {
        **http.server.SimpleHTTPRequestHandler.extensions_map,
        ".wasm": "application/wasm",
        ".js": "text/javascript",
        ".css": "text/css",
        ".avi": "video/x-msvideo",
        ".bin": "application/octet-stream",
        ".webp": "image/webp",
    }

    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=ROOT, **kwargs)

    def do_GET(self):
        if self.path == "/favicon.ico":
            self.send_response(204)
            self.end_headers()
            return
        super().do_GET()

    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def log_message(self, fmt, *args):
        pass


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def handle_error(self, request, client_address):
        pass


def free_port(start):
    for port in range(start, start + 20):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            try:
                s.bind(("127.0.0.1", port))
                return port
            except OSError:
                continue
    raise SystemExit("no free port near %d" % start)


def main():
    os.chdir(ROOT)
    port = free_port(PORT)
    url = "http://127.0.0.1:%d/" % port

    if not os.path.exists(os.path.join(ROOT, "vendor", "core", "ffmpeg-core.wasm")):
        print("warning: converter engine missing in vendor/core")

    if not os.environ.get("RD_NO_BROWSER"):
        threading.Timer(0.6, lambda: webbrowser.open(url)).start()
    print("MX Player on ESP32: %s" % url)
    print("Ctrl+C to stop")

    with Server(("127.0.0.1", port), Handler) as httpd:
        try:
            httpd.serve_forever()
        except KeyboardInterrupt:
            print("\nstopped")


if __name__ == "__main__":
    main()
