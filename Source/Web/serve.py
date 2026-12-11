#!/usr/bin/env python3
# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

"""Development server for the browser build of Dolphin.

Serves the directory this script is in, with the headers that make the page cross-origin isolated
(required for SharedArrayBuffer, which WebAssembly threads need).

Usage: python serve.py [port] [--library DIR]   (default port 8080; listens on 127.0.0.1 only)

--library DIR serves the files directly inside DIR at /library/NAME, so the page can copy a game
into its storage without a file picker.

Remote control, for driving a page opened with ?remote (see "Remote control" in main.js):
  POST /control            body {"op": ..., "args": {...}}  -> {"id": N}   (queues a command)
  GET  /control?after=N&since=T&channel=C   commands after N queued at or after T (Unix time; the page
                                  polls this with T = when it loaded, so a reloaded page doesn't
                                  replay commands meant for the previous one)
  POST /control/result?id=N                                               (the page reports back)
  GET  /control/result?id=N                                 -> the result, or 404 while pending
POST /control needs the header X-Dolphin-Control: 1, which other sites' pages can't send without
a CORS preflight this server never approves.
"""

import http.server
import json
import os
import re
import sys
import threading
import time
import urllib.parse


LIBRARY_DIR = None

control_lock = threading.Lock()
control_commands: list[dict] = []
control_results: dict[int, object] = {}


class Handler(http.server.SimpleHTTPRequestHandler):
    extensions_map = {
        **http.server.SimpleHTTPRequestHandler.extensions_map,
        ".wasm": "application/wasm",
        ".js": "text/javascript",
        ".data": "application/octet-stream",
    }

    def translate_path(self, path: str) -> str:
        url_path = urllib.parse.urlparse(path).path
        if LIBRARY_DIR and url_path.startswith("/library/"):
            # Only files directly inside the library directory, never anything above it.
            name = os.path.basename(urllib.parse.unquote(url_path[len("/library/"):]))
            return os.path.join(LIBRARY_DIR, name) if name and not name.startswith(".") else ""
        return super().translate_path(path)

    def send_json(self, value: object, status: int = 200) -> None:
        body = json.dumps(value).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def read_body(self, limit: int) -> bytes | None:
        length = int(self.headers.get("Content-Length", 0))
        if length <= 0 or length > limit:
            self.send_error(400)
            return None
        return self.rfile.read(length)

    def do_GET(self) -> None:
        url = urllib.parse.urlparse(self.path)
        query = urllib.parse.parse_qs(url.query)
        if url.path == "/control":
            after = int(query.get("after", ["-1"])[0])
            oldest = float(query.get("since", ["0"])[0])
            channel = query.get("channel", [""])[0]
            with control_lock:
                self.send_json([{k: v for k, v in c.items() if k not in ("time", "channel")}
                                for c in control_commands
                                if c["id"] > after and c["time"] >= oldest and c["channel"] == channel])
            return
        if url.path == "/control/result":
            command_id = int(query.get("id", ["-1"])[0])
            with control_lock:
                if command_id not in control_results:
                    self.send_json({"pending": True}, 404)
                    return
                self.send_json(control_results[command_id])
            return
        super().do_GET()

    def do_POST(self) -> None:
        url = urllib.parse.urlparse(self.path)
        if url.path == "/control":
            if self.headers.get("X-Dolphin-Control") != "1":
                self.send_error(403)
                return
            body = self.read_body(1024 * 1024)
            if body is None:
                return
            command = json.loads(body)
            with control_lock:
                command_id = len(control_commands)
                control_commands.append({"id": command_id, "op": command["op"],
                                         "args": command.get("args", {}), "time": time.time(),
                                         "channel": command.get("channel", "")})
            self.send_json({"id": command_id})
            return
        if url.path == "/control/result":
            command_id = int(urllib.parse.parse_qs(url.query).get("id", ["-1"])[0])
            body = self.read_body(1024 * 1024)
            if body is None:
                return
            with control_lock:
                control_results[command_id] = json.loads(body)
            self.send_json({})
            return
        self.save_capture()

    def save_capture(self) -> None:
        """POST /capture?name=NAME saves the body as captures/NAME (.png if NAME has no extension).

        Used by the page's dolphinScreenshot and dolphinSaveState helpers.
        """
        url = urllib.parse.urlparse(self.path)
        if url.path != "/capture":
            self.send_error(404)
            return
        name = urllib.parse.parse_qs(url.query).get("name", ["screenshot"])[0]
        name = re.sub(r"[^A-Za-z0-9_.-]", "_", name)[:80].lstrip(".") or "screenshot"
        length = int(self.headers.get("Content-Length", 0))
        if length <= 0 or length > 64 * 1024 * 1024:
            self.send_error(400)
            return
        data = self.rfile.read(length)
        os.makedirs("captures", exist_ok=True)
        if "." not in name:
            name += ".png"
        path = os.path.join("captures", name)
        with open(path, "wb") as f:
            f.write(data)
        self.send_json({"path": os.path.abspath(path)})

    def log_message(self, format: str, *args) -> None:
        # The page polls /control several times a second; keep that out of the log.
        if not self.path.startswith("/control?"):
            super().log_message(format, *args)

    def end_headers(self) -> None:
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Cache-Control", "no-store")
        super().end_headers()


def main() -> None:
    global LIBRARY_DIR
    args = sys.argv[1:]
    if "--library" in args:
        i = args.index("--library")
        LIBRARY_DIR = os.path.abspath(args[i + 1])
        del args[i : i + 2]
    port = int(args[0]) if args else 8080
    os.chdir(os.path.dirname(os.path.abspath(__file__)))
    server = http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(f"Serving Dolphin at http://localhost:{port}/", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
