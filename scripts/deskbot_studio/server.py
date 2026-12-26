"""HTTP API and static asset server for DeskBot Studio."""

from __future__ import annotations

import argparse
import base64
import http.server
import json
import threading
import time
import urllib.parse
from pathlib import Path
from typing import Any

from . import host_utils as uam
from .hub import DeskbotHub

STATIC_DIR = Path(__file__).resolve().parent / "static"
STATIC_TYPES = {
    "/": ("index.html", "text/html; charset=utf-8"),
    "/index.html": ("index.html", "text/html; charset=utf-8"),
    "/static/app.css": ("app.css", "text/css; charset=utf-8"),
    "/static/app.js": ("app.js", "application/javascript; charset=utf-8"),
}

def make_handler(hub: DeskbotHub) -> type[http.server.BaseHTTPRequestHandler]:
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, _fmt: str, *_args: Any) -> None:
            return

        def _send_json(self, code: int, obj: Any) -> None:
            raw = json.dumps(obj, ensure_ascii=False).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def _read_json(self) -> dict[str, Any]:
            length = int(self.headers.get("Content-Length", "0") or 0)
            raw = self.rfile.read(length) if length > 0 else b"{}"
            try:
                val = json.loads(raw.decode("utf-8"))
                return val if isinstance(val, dict) else {}
            except json.JSONDecodeError:
                return {}

        def do_GET(self) -> None:  # noqa: N802
            parsed_url = urllib.parse.urlsplit(self.path)
            path = parsed_url.path
            if path in STATIC_TYPES:
                filename, content_type = STATIC_TYPES[path]
                raw = (STATIC_DIR / filename).read_bytes()
                self.send_response(200)
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)
            elif path == "/api/state":
                self._send_json(200, hub.snapshot_state())
            elif path == "/api/chat/stream":
                self._send_json(200, hub.voice_bridge.snapshot_stream())
            elif path == "/api/serial/logs":
                qs = urllib.parse.parse_qs(parsed_url.query)
                try:
                    after = int(qs.get("after", ["0"])[0])
                except ValueError:
                    after = 0
                try:
                    limit = int(qs.get("limit", ["800"])[0])
                except ValueError:
                    limit = 800
                snap = hub.serial_console.snapshot(after_seq=after, limit=limit)
                snap["ok"] = True
                snap["connected"] = hub.connected
                snap["port"] = hub._connected_port
                self._send_json(200, snap)
            elif path == "/api/device/info":
                self._send_json(200, hub.get_device_info())
            elif path == "/api/camera/latest.jpg":
                data = hub.last_camera_jpeg
                if not data:
                    self.send_response(404)
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header("Content-Type", "image/jpeg")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
            else:
                self._send_json(404, {"ok": False, "error": "not_found"})

        def do_POST(self) -> None:  # noqa: N802
            path = self.path.split("?", 1)[0]
            data = self._read_json()
            if path == "/api/device/volume":
                vol = max(0, min(100, int(data.get("volume", 70))))
                self._send_json(200, hub.send_cmd({"type": "dev_set_volume", "volume": vol}, wait_ack=True) or {"ok": False})
            elif path == "/api/device/wifi":
                ssid = str(data.get("ssid", "")).strip()
                password = str(data.get("password", ""))
                reconnect = bool(data.get("reconnect", True))
                ack = hub.send_cmd(
                    {"type": "dev_wifi_config", "ssid": ssid, "password": password, "reconnect": reconnect},
                    wait_ack=True,
                )
                hub.log(f"USB Wi-Fi 配置: SSID={ssid}")
                self._send_json(200, ack or {"ok": False})
            elif path == "/api/device/wifi_power":
                enabled = bool(data.get("enabled", False))
                ack = hub.send_cmd({"type": "dev_wifi_power", "enabled": enabled}, wait_ack=True)
                hub.log(f"USB 切换 Wi-Fi 射频: {'开启' if enabled else '关闭(省电)'}")
                self._send_json(200, ack or {"ok": False})
            elif path == "/api/device/sync_time":
                self._send_json(200, hub.sync_time(log_event=True))
            elif path == "/api/device/reboot":
                hub.log("触发设备重启")
                self._send_json(200, hub.send_cmd({"type": "dev_reboot"}, wait_ack=True) or {"ok": True})
            elif path == "/api/head":
                payload = {"type": "dev_head"}
                payload.update(data)
                self._send_json(200, hub.send_cmd(payload, wait_ack=True) or {"ok": False})
            elif path == "/api/emotion":
                emo = str(data.get("emotion", "neutral"))
                self._send_json(
                    200,
                    hub.send_cmd({"type": "dev_emotion", "emotion": emo, "clear_hud": True}, wait_ack=True)
                    or {"ok": False},
                )
            elif path == "/api/chat/clear":
                hub.voice_bridge.clear_stream()
                self._send_json(200, {"ok": True})
            elif path == "/api/chat/close":
                hub.voice_bridge.close_session(notify_device=True, reason="user_closed")
                self._send_json(200, {"ok": True})
            elif path == "/api/serial/send":
                text = str(data.get("text", ""))
                eol = str(data.get("eol", "lf")).lower()
                allow_shortcuts = bool(data.get("allow_shortcuts", True))
                self._send_json(
                    200,
                    hub.send_serial_input(text, eol=eol, allow_shortcuts=allow_shortcuts),
                )
            elif path == "/api/serial/clear":
                hub.serial_console.clear()
                self._send_json(200, {"ok": True})
            elif path == "/api/serial/reconnect":
                self._send_json(200, hub.reconnect_serial())
            elif path == "/api/speak":
                text = str(data.get("text", "")).strip()
                chime = bool(data.get("chime", True))
                via_cloud = bool(data.get("via_cloud", False))
                threading.Thread(
                    target=hub.speak, args=(text,), kwargs={"chime": chime, "via_cloud": via_cloud}, daemon=True
                ).start()
                self._send_json(200, {"ok": True})
            elif path == "/api/theater/play":
                name = str(data.get("name", ""))
                steps = data.get("steps")
                if name in uam.PLAYBOOKS:
                    steps = uam.PLAYBOOKS[name]["steps"]
                    hub.log(f"播放小剧场: {uam.PLAYBOOKS[name]['title']}")
                if not isinstance(steps, list):
                    self._send_json(400, {"ok": False, "error": "invalid_steps"})
                    return
                hub.run_theater(steps)
                self._send_json(200, {"ok": True})
            elif path == "/api/camera/snap":
                ok, res = hub.capture_camera()
                if ok and isinstance(res, bytes):
                    self._send_json(200, {"ok": True, "size": len(res)})
                else:
                    self._send_json(200, {"ok": False, "error": str(res)})
            elif path == "/api/image/push":
                b64 = str(data.get("jpeg_b64", ""))
                dur = int(data.get("duration_ms", 0) or 0)
                try:
                    jpeg = base64.b64decode(b64)
                except Exception:
                    self._send_json(400, {"ok": False, "error": "invalid_base64"})
                    return
                self._send_json(200, hub.push_jpeg(jpeg, duration_ms=dur))
            elif path == "/api/image/clear":
                hub.set_subscreen_mode("face")
                self._send_json(200, {"ok": True})
            elif path == "/api/subscreen":
                hub.set_subscreen_mode(str(data.get("mode", "face")))
                self._send_json(200, {"ok": True})
            elif path == "/api/focus_sign":
                angle = data.get("angle_x")
                msg = hub.set_focus_sign(str(data.get("text", "")), int(angle) if angle is not None else None)
                self._send_json(200, {"ok": True, "message": msg})
            elif path == "/api/pomodoro/start":
                msg = hub.start_pomodoro(int(data.get("work_min", 25)), int(data.get("break_min", 5)))
                self._send_json(200, {"ok": True, "message": msg})
            elif path == "/api/pomodoro/stop":
                msg = hub.stop_pomodoro()
                self._send_json(200, {"ok": True, "message": msg})
            elif path == "/api/prefs":
                with hub._state_lock:
                    if "codex_watch_enabled" in data:
                        hub.codex_watch_enabled = bool(data["codex_watch_enabled"])
                    if "codex_speak_on_done" in data:
                        hub.codex_speak_on_done = bool(data["codex_speak_on_done"])
                    if "care_enabled" in data:
                        hub.care_enabled = bool(data["care_enabled"])
                        hub._last_care_ts = time.time()
                    if "care_interval_min" in data:
                        hub.care_interval_min = max(5, min(240, int(data["care_interval_min"])))
                    if "calendar_alert_enabled" in data:
                        hub.calendar_alert_enabled = bool(data["calendar_alert_enabled"])
                self._send_json(200, {"ok": True})
            elif path == "/api/mcp/test":
                action = str(data.get("action", ""))
                arg = str(data.get("arg", ""))
                ok, res = hub.execute_pc_action(action, arg)
                hub.mcp_history.appendleft(
                    {
                        "time": time.strftime("%H:%M:%S"),
                        "action": action,
                        "arg": arg,
                        "ok": ok,
                        "result": res,
                    }
                )
                self._send_json(200, {"ok": ok, "result": res})
            else:
                self._send_json(404, {"ok": False, "error": "not_found"})

    return Handler


def main() -> None:
    parser = argparse.ArgumentParser(description="DeskBot lightweight local Web Console")
    parser.add_argument("--port", default=None, help="USB serial device (default: auto-detect)")
    parser.add_argument("--bind", default="127.0.0.1", help="HTTP bind address")
    parser.add_argument("--http-port", type=int, default=5088, help="HTTP port (default: 5088)")
    parser.add_argument("--voice", default="Tingting", help="macOS `say` voice")
    args = parser.parse_args()

    hub = DeskbotHub(port=args.port, voice=args.voice)
    hub.start()
    server = http.server.ThreadingHTTPServer((args.bind, args.http_port), make_handler(hub))
    print(f"DeskBot Web Console running at http://{args.bind}:{args.http_port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
        hub.stop()


