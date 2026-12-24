"""several-caches-server.py <directory>: serve binary caches, one per sub-directory, each on a port of its own.

`<name>.port` is written once a cache can be used, `<name>.log` lists the requests for path infos and how they
ended. A file `delay` in a cache contains the number of seconds to wait before each of these answers."""

import os
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

root = sys.argv[1]


def serve(name: str) -> None:
    cache = os.path.join(root, name)

    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args: object) -> None:
            pass

        def do_GET(self) -> None:
            path = self.path.lstrip("/")
            if path.endswith(".narinfo") and os.path.exists(f"{cache}/delay"):
                with open(f"{cache}/delay") as f:
                    time.sleep(float(f.read()))
            try:
                with open(f"{cache}/{path}", "rb") as f:
                    status, body = 200, f.read()
            except FileNotFoundError:
                status, body = 404, b""
            if path.endswith(".narinfo"):
                with open(f"{root}/{name}.log", "a") as f:
                    f.write(f"{path} {status}\n")
            self.send_response(status)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever).start()
    with open(f"{root}/{name}.port.tmp", "w") as f:
        f.write(str(server.server_port))
    os.rename(f"{root}/{name}.port.tmp", f"{root}/{name}.port")


for name in os.listdir(root):
    serve(name)
