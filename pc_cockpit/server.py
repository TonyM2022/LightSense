"""LightSense 本地 PC 智慧校园光健康驾驶舱 HTTP 服务 (纯 Python 标准库，零外部依赖)。"""

from __future__ import annotations

import argparse
import json
import mimetypes
import socket
import urllib.error
import urllib.request
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

from db import (
    clear_demo_data,
    ingest_csv_text,
    ingest_device_payload,
    init_db,
    query_overview,
    rename_room,
    seed_demo_data,
)

STATIC_DIR = Path(__file__).resolve().parent / "static"


def fetch_json(url: str, timeout: float = 4.0) -> dict:
    req = urllib.request.Request(url, headers={"Accept": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


class CockpitHandler(BaseHTTPRequestHandler):
    server_version = "LightSenseCockpit/1.0"

    def log_message(self, fmt: str, *args) -> None:
        print(f"[Cockpit] {self.address_string()} - {fmt % args}")

    def _send_json(self, data: dict, status: int = 200) -> None:
        raw = json.dumps(data, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(raw)

    def _read_body(self) -> bytes:
        length = int(self.headers.get("Content-Length") or 0)
        if length <= 0 or length > 10 * 1024 * 1024:
            return b""
        return self.rfile.read(length)

    def do_GET(self) -> None:
        parsed = urlparse(self.path)
        path = parsed.path

        if path == "/api/overview":
            qs = parse_qs(parsed.query)
            dataset = (qs.get("dataset") or ["all"])[0]
            if dataset not in ("all", "real", "demo"):
                dataset = "all"
            self._send_json(query_overview(dataset=dataset))
            return

        if path == "/api/health":
            self._send_json({"ok": True, "service": "LightSense PC Cockpit"})
            return

        # 静态文件服务 (离线 HTML/JS/CSS)
        rel = "index.html" if path in ("/", "") else path.lstrip("/")
        target = (STATIC_DIR / rel).resolve()
        if not str(target).startswith(str(STATIC_DIR.resolve())) or not target.is_file():
            self.send_error(HTTPStatus.NOT_FOUND, "Not Found")
            return

        mime, _ = mimetypes.guess_type(str(target))
        content = target.read_bytes()
        self.send_response(200)
        self.send_header("Content-Type", f"{mime or 'application/octet-stream'}; charset=utf-8")
        self.send_header("Content-Length", str(len(content)))
        self.end_headers()
        self.wfile.write(content)

    def do_POST(self) -> None:
        parsed = urlparse(self.path)
        path = parsed.path
        body = self._read_body()

        try:
            if path == "/api/sync":
                payload = json.loads(body.decode("utf-8") or "{}")
                host = str(payload.get("host") or "192.168.4.1").strip()
                host = host.replace("http://", "").replace("https://", "").rstrip("/")
                if not host:
                    self._send_json({"ok": False, "err": "设备地址不能为空"}, 400)
                    return
                insp = fetch_json(f"http://{host}/api/inspect", timeout=4.0)
                cls = fetch_json(f"http://{host}/api/classroom", timeout=5.0)
                res = ingest_device_payload(insp, cls)
                self._send_json({"ok": True, "host": host, **res})
                return

            if path == "/api/import/csv":
                text = body.decode("utf-8-sig", errors="replace")
                if not text.strip():
                    self._send_json({"ok": False, "err": "CSV 内容为空"}, 400)
                    return
                res = ingest_csv_text(text)
                self._send_json({"ok": True, **res})
                return

            if path == "/api/room/rename":
                payload = json.loads(body.decode("utf-8") or "{}")
                res = rename_room(str(payload.get("old_room") or ""), str(payload.get("new_room") or ""))
                self._send_json({"ok": True, **res})
                return

            if path == "/api/demo/seed":
                res = seed_demo_data()
                self._send_json({"ok": True, **res})
                return

            if path == "/api/demo/clear":
                res = clear_demo_data()
                self._send_json({"ok": True, **res})
                return

            self._send_json({"ok": False, "err": "Unknown API"}, 404)
        except (urllib.error.URLError, socket.timeout, TimeoutError) as exc:
            self._send_json({"ok": False, "err": f"连接设备失败，请确认已连入 LightSense 热点或同一局域网 ({exc})"}, 502)
        except Exception as exc:
            self._send_json({"ok": False, "err": str(exc)}, 400)


def main() -> None:
    parser = argparse.ArgumentParser(description="LightSense 本地 PC 智慧校园光健康驾驶舱")
    parser.add_argument("--host", default="127.0.0.1", help="监听地址 (默认 127.0.0.1)")
    parser.add_argument("--port", type=int, default=8000, help="监听端口 (默认 8000)")
    parser.add_argument("--seed-demo", action="store_true", help="启动时写入教学楼演示数据")
    args = parser.parse_args()

    init_db()
    if args.seed_demo:
        res = seed_demo_data()
        print(f"[Cockpit] Demo dataset seeded: {res}")

    srv = ThreadingHTTPServer((args.host, args.port), CockpitHandler)
    print(f"[Cockpit] LightSense 智慧校园光健康驾驶舱已启动: http://{args.host}:{args.port}")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\n[Cockpit] 已停止服务。")
    finally:
        srv.server_close()


if __name__ == "__main__":
    main()
