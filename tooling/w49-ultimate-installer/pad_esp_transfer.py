"""Host listeners for ESP downloads and backup uploads."""

import hashlib
import http.server
import os
import socket
import socketserver
import threading

LISTEN_HOST = "0.0.0.0"
CHUNK_SIZE = 4 << 20


class Stop(Exception):
    pass


class DownloadServer(socketserver.ThreadingTCPServer):
    daemon_threads = True


class Server:
    def __init__(self):
        self.files = {}

    def __enter__(self):
        files = self.files

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def do_GET(self):
                path = files.get(self.path.lstrip("/"))
                if path is None:
                    self.send_error(404)
                    return
                data = path if isinstance(path, bytes) else None
                size = len(data) if data is not None else path.stat().st_size
                self.send_response(200)
                self.send_header("Content-Length", str(size))
                self.send_header("Connection", "close")
                self.end_headers()
                if data is not None:
                    self.wfile.write(data)
                    return
                with path.open("rb") as handle:
                    while chunk := handle.read(CHUNK_SIZE):
                        self.wfile.write(chunk)

        self.httpd = DownloadServer((LISTEN_HOST, 0), Handler)
        self.port = self.httpd.server_address[1]
        try:
            threading.Thread(target=self.httpd.serve_forever, daemon=True).start()
        except BaseException:
            self.httpd.server_close()
            raise
        return self

    def __exit__(self, *exc):
        self.httpd.shutdown()
        self.httpd.server_close()

    def receive(self, dest, start_cmd, timeout=900):
        """Pass the bound backup port to start_cmd and return the hash and byte count."""
        error = None
        digest, size = hashlib.sha256(), 0
        with socket.socket() as listener:
            listener.bind((LISTEN_HOST, 0))
            listener.listen(1)
            listener.settimeout(timeout)
            port = listener.getsockname()[1]

            def send():
                nonlocal error
                try:
                    start_cmd(port)
                except Exception as exc:
                    error = exc

            sender = threading.Thread(target=send)
            sender.start()
            try:
                connection, _ = listener.accept()
                with connection, dest.open("wb") as handle:
                    connection.settimeout(120)
                    while chunk := connection.recv(CHUNK_SIZE):
                        handle.write(chunk)
                        digest.update(chunk)
                        size += len(chunk)
                    handle.flush()
                    os.fsync(handle.fileno())
            finally:
                listener.close()
                sender.join()
        if error is not None:
            raise Stop(f"send failed: {error}") from error
        return digest.hexdigest(), size
