#!/usr/bin/env python3
"""Zero-dependency local HTTP server for the cc98 Compiler Playground."""

import argparse
import json
import os
import subprocess
import tempfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
PLAYGROUND_DIR = Path(__file__).resolve().parent
TRANSLATOR = ROOT_DIR / "translator"


class PlaygroundHandler(BaseHTTPRequestHandler):
    def _send_json(self, code: int, payload: dict):
        data = json.dumps(payload).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if self.path in ("/", "/index.html"):
            html = (PLAYGROUND_DIR / "index.html").read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(html)))
            self.end_headers()
            self.wfile.write(html)
        else:
            self.send_error(404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        try:
            req = json.loads(body.decode("utf-8"))
        except Exception as exc:
            self._send_json(400, {"error": f"Invalid JSON: {exc}"})
            return

        code = req.get("code", "")
        opt = str(req.get("optLevel", 2))
        target = req.get("target", "x86_64")
        if opt not in ("0", "1", "2", "3"):
            opt = "0"
        if target not in ("x86_64", "rv64"):
            target = "x86_64"

        if not TRANSLATOR.exists():
            self._send_json(500, {"error": "translator binary not built; run `make all` first."})
            return

        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "input.c"
            src.write_text(code, encoding="utf-8")

            if self.path == "/api/compile":
                proc = subprocess.run(
                    [str(TRANSLATOR), f"-O{opt}", f"--target={target}", "--emit-json", str(src)],
                    capture_output=True,
                    text=True,
                    timeout=5,
                )
                if proc.returncode != 0:
                    self._send_json(200, {"ok": False, "error": proc.stderr or proc.stdout or "Compilation failed"})
                    return
                try:
                    result = json.loads(proc.stdout)
                except Exception as exc:
                    self._send_json(500, {"ok": False, "error": f"JSON parse error: {exc}"})
                    return
                result["ok"] = True
                self._send_json(200, result)
                return

            if self.path == "/api/run":
                asm_path = Path(td) / "out.s"
                bin_path = Path(td) / "out"
                c_proc = subprocess.run(
                    [str(TRANSLATOR), f"-O{opt}", "--target=x86_64", "-o", str(asm_path), str(src)],
                    capture_output=True,
                    text=True,
                    timeout=5,
                )
                if c_proc.returncode != 0:
                    self._send_json(200, {"ok": False, "error": c_proc.stderr or "Compilation failed"})
                    return
                g_proc = subprocess.run(
                    ["gcc", str(asm_path), "-o", str(bin_path)],
                    capture_output=True,
                    text=True,
                    timeout=5,
                )
                if g_proc.returncode != 0:
                    self._send_json(200, {"ok": False, "error": g_proc.stderr or "gcc link failed"})
                    return
                try:
                    r_proc = subprocess.run([str(bin_path)], capture_output=True, text=True, timeout=3)
                    self._send_json(200, {
                        "ok": True,
                        "exitCode": r_proc.returncode,
                        "stdout": r_proc.stdout,
                        "stderr": r_proc.stderr,
                    })
                except subprocess.TimeoutExpired:
                    self._send_json(200, {"ok": False, "error": "Execution timed out (3s limit)"})
                return

        self.send_error(404)

    def log_message(self, fmt, *args):
        print(f"[playground] {self.address_string()} - {fmt % args}")


def main():
    parser = argparse.ArgumentParser(description="cc98 Compiler Playground server")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8098)
    args = parser.parse_args()

    server = ThreadingHTTPServer((args.host, args.port), PlaygroundHandler)
    print(f"cc98 Playground running at http://{args.host}:{args.port}")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down.")


if __name__ == "__main__":
    main()
