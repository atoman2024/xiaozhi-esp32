"""Thread-safe USB serial owner, cloud voice bridge coordinator, and scheduler."""

from __future__ import annotations

import base64
import collections
import datetime
import json
import os
import re
import socket
import ssl
import subprocess
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any

from . import host_utils as uam
from .cloud_bridge import CloudVoiceBridge
from .serial_console import (
    BULK_RX_TYPES,
    BULK_TX_TYPES,
    SERIAL_EOL_MAP,
    SERIAL_SHORTCUT_HELP,
    SerialConsoleBuffer,
    resolve_serial_shortcut,
)

HEAD_PRESETS = [
    "center",
    "nod_head",
    "nod_head_fast",
    "nod_head_slow",
    "shake_head",
    "shake_head_fast",
    "shake_head_slow",
    "look_left",
    "look_right",
    "look_up",
    "look_down",
    "look_upper_left",
    "look_upper_right",
    "look_lower_left",
    "look_lower_right",
    "clockwise",
    "counterclockwise",
    "dj",
    "go_play",
]

EMOTIONS = [
    "neutral",
    "happy",
    "laughing",
    "funny",
    "loving",
    "winking",
    "cool",
    "thinking",
    "confused",
    "surprised",
    "shocked",
    "embarrassed",
    "sad",
    "crying",
    "angry",
    "sleepy",
    "relaxed",
]


def read_mac_stats() -> dict[str, Any]:
    """Collect lightweight Mac CPU load, RAM usage %, and battery % using built-in tools."""
    cpu_count = os.cpu_count() or 1
    load1 = os.getloadavg()[0] if hasattr(os, "getloadavg") else 0.0
    cpu_pct = max(1, min(100, int(load1 * 100.0 / cpu_count)))

    mem_pct = 0
    mem_text = "--"
    try:
        total_bytes = int(subprocess.check_output(["sysctl", "-n", "hw.memsize"], text=True).strip())
        vm = subprocess.check_output(["vm_stat"], text=True)
        page_match = re.search(r"page size of (\d+) bytes", vm)
        page_size = int(page_match.group(1)) if page_match else 16384
        counts: dict[str, int] = {}
        for line in vm.splitlines():
            m = re.match(r"^([^:]+):\s+(\d+)\.", line)
            if m:
                counts[m.group(1).strip()] = int(m.group(2))
        used_pages = (
            counts.get("Pages active", 0)
            + counts.get("Pages wired down", 0)
            + counts.get("Pages occupied by compressor", 0)
        )
        used_bytes = used_pages * page_size
        mem_pct = max(0, min(100, int(used_bytes * 100 / total_bytes)))
        mem_text = f"{used_bytes / (1024**3):.1f}/{total_bytes / (1024**3):.0f}G"
    except Exception:
        pass

    batt_text = ""
    try:
        batt = subprocess.check_output(["pmset", "-g", "batt"], text=True)
        m = re.search(r"(\d+)%", batt)
        if m:
            charging = "charging" in batt.lower() and "discharging" not in batt.lower()
            batt_text = f"电量 {m.group(1)}%" + ("⚡" if charging else "")
    except Exception:
        pass

    return {
        "cpu_pct": cpu_pct,
        "load1": round(load1, 2),
        "mem_pct": mem_pct,
        "mem_text": mem_text,
        "batt_text": batt_text,
    }



class DeskbotHub:
    """Single thread-safe owner of the USB Serial/JTAG link + background features."""

    def __init__(self, port: str | None = None, voice: str = "Tingting") -> None:
        self.explicit_port = port
        self.voice = voice
        self.via_cloud = False

        self._stop = threading.Event()
        self._tx_lock = threading.Lock()
        self._link: uam.UsbJsonLink | None = None
        self._connected_port: str | None = None

        # Pending synchronous request waiters
        self._wait_lock = threading.Lock()
        self._info_event = threading.Event()
        self._info_data: dict[str, Any] | None = None

        self._ack_event = threading.Event()
        self._ack_data: dict[str, Any] | None = None

        self._cam_lock = threading.Lock()
        self._cam_seq_id = 1
        self._cam_event = threading.Event()
        self._cam_req_id = 0
        self._cam_chunks: dict[int, bytes] = {}
        self._cam_error: str | None = None
        self.last_camera_jpeg: bytes = b""
        self.last_camera_ts: float = 0.0

        self._http_lock = threading.Lock()
        self._http_reqs: dict[int, dict[str, Any]] = {}
        self._http_opener = urllib.request.urlopen

        # Subscreen, Pomodoro, Care, Calendar, Codex state
        self._state_lock = threading.Lock()
        self.subscreen_mode: str = "face"  # face | codex | mac_stats | pomodoro | focus_sign | custom_image
        self.focus_sign_text: str = "专注写码中 · 勿扰"
        self.focus_sign_angle: int | None = None

        self.pomodoro_active: bool = False
        self.pomodoro_phase: str = "work"  # work | break
        self.pomodoro_work_min: int = 25
        self.pomodoro_break_min: int = 5
        self.pomodoro_end_ts: float = 0.0
        self.pomodoro_total_sec: int = 25 * 60

        self.codex_watch_enabled: bool = True
        self.codex_speak_on_done: bool = True
        self.care_enabled: bool = False
        self.care_interval_min: int = 45
        self._last_care_ts: float = time.time()
        self.calendar_alert_enabled: bool = False
        self._last_cal_check_ts: float = 0.0
        self._alerted_meetings: set[str] = set()

        self._last_codex_status: str | None = None
        self._last_codex_payload: dict[str, Any] | None = None
        self._last_codex_sent: float = 0.0
        self._last_mac_sent: float = 0.0
        self._last_pomo_sent: float = 0.0
        self._last_time_sync_ts: float = 0.0
        self._consecutive_timeouts: int = 0

        self.mcp_history: collections.deque[dict[str, Any]] = collections.deque(maxlen=40)
        self.event_log: collections.deque[str] = collections.deque(maxlen=80)
        self.voice_bridge = CloudVoiceBridge(self)
        self.serial_console = SerialConsoleBuffer(maxlen=2500)
        self._manual_info_until: float = 0.0
        self._reconnect_fast = threading.Event()

        self._reader_thread = threading.Thread(target=self._reader_loop, daemon=True)
        self._sched_thread = threading.Thread(target=self._scheduler_loop, daemon=True)

    def start(self) -> None:
        self._reader_thread.start()
        self._sched_thread.start()

    def stop(self) -> None:
        self._stop.set()
        self.voice_bridge.close_session(notify_device=False)
        with self._tx_lock:
            if self._link is not None:
                try:
                    self._link.close()
                except Exception:
                    pass
                self._link = None

    def log(self, msg: str) -> None:
        line = f"[{time.strftime('%H:%M:%S')}] {msg}"
        self.event_log.appendleft(line)
        print(line, flush=True)

    @property
    def connected(self) -> bool:
        return self._link is not None and self._connected_port is not None

    def _write_json(
        self,
        payload: dict[str, Any],
        *,
        is_poll: bool = False,
        manual: bool = False,
        meta: str = "",
    ) -> bool:
        json_str = json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
        raw = (uam.FRAME_PREFIX + json_str + "\n").encode("utf-8")
        with self._tx_lock:
            if self._link is None:
                return False
            try:
                self._link._write(raw)
            except Exception as exc:
                self.log(f"USB write failed: {exc}")
                return False
        mtype = str(payload.get("type", ""))
        if mtype in BULK_TX_TYPES:
            self.serial_console.record_media_suppressed("tx", len(raw))
        else:
            self.serial_console.record_proto(
                "tx", json_str, mtype, is_poll=is_poll, manual=manual, meta=meta, nbytes=len(raw)
            )
        return True

    def send_serial_input(
        self, text: str, *, eol: str = "lf", allow_shortcuts: bool = True
    ) -> dict[str, Any]:
        stripped = text.strip()
        if allow_shortcuts and stripped.startswith("/"):
            resolved = resolve_serial_shortcut(stripped)
            action = resolved["action"]
            if action == "help":
                for line in resolved["lines"]:
                    self.serial_console.record_sys(line, level="I")
                return {"ok": True, "local": True, "action": "help"}
            if action == "clear":
                self.serial_console.clear()
                return {"ok": True, "local": True, "action": "clear"}
            if action == "reconnect":
                return self.reconnect_serial()
            if action == "sync_time":
                res = self.sync_time(log_event=True)
                return {"ok": bool(res.get("ok")), "sent": "/time", "detail": res}
            if action == "error":
                self.serial_console.record_sys(resolved["error"], level="W")
                return {"ok": False, "error": resolved["error"]}
            payload = resolved["payload"]
            if payload.get("type") == "dev_info":
                self._manual_info_until = time.monotonic() + 2.5
            if not self._write_json(payload, manual=True, meta=resolved["label"]):
                return {"ok": False, "error": "USB 未连接或写入失败"}
            return {
                "ok": True,
                "sent": json.dumps(payload, ensure_ascii=False, separators=(",", ":")),
                "shortcut": resolved["label"],
            }

        eol_key = eol if eol in SERIAL_EOL_MAP else "lf"
        raw = (text + SERIAL_EOL_MAP[eol_key]).encode("utf-8")
        if stripped.startswith("{"):
            try:
                obj = json.loads(stripped)
                if isinstance(obj, dict) and obj.get("type") == "dev_info":
                    self._manual_info_until = time.monotonic() + 2.5
            except json.JSONDecodeError:
                pass
        with self._tx_lock:
            if self._link is None:
                return {"ok": False, "error": "USB 未连接"}
            try:
                self._link._write(raw)
            except Exception as exc:
                self.log(f"USB write failed: {exc}")
                return {"ok": False, "error": str(exc)}
        entry = self.serial_console.record_manual_tx(text, len(raw), meta=f"EOL:{eol_key.upper()}")
        return {"ok": True, "sent": text, "bytes": len(raw), "seq": entry["seq"]}

    def reconnect_serial(self) -> dict[str, Any]:
        self._reconnect_fast.set()
        self.serial_console.record_sys("手动触发 USB 串口重连…", level="W")
        with self._tx_lock:
            if self._link is not None:
                try:
                    self._link.close()
                except Exception:
                    pass
        return {"ok": True}

    def send_cmd(self, payload: dict[str, Any], wait_ack: bool = False, timeout_s: float = 1.2) -> dict[str, Any] | None:
        if wait_ack:
            self._ack_event.clear()
            self._ack_data = None
        if not self._write_json(payload):
            return None
        if not wait_ack:
            return {"ok": True}
        if self._ack_event.wait(timeout_s):
            return self._ack_data
        return None

    def get_device_info(self, timeout_s: float = 1.5) -> dict[str, Any]:
        if not self.connected:
            return {"ok": False, "connected": False, "error": "USB 未连接"}
        self._info_event.clear()
        self._info_data = None
        if not self._write_json({"type": "dev_info"}, is_poll=True):
            return {"ok": False, "connected": False, "error": "USB 写入失败"}
        if self._info_event.wait(timeout_s) and self._info_data is not None:
            self._consecutive_timeouts = 0
            data = dict(self._info_data)
            data["connected"] = True
            data["port"] = self._connected_port
            return data
        self._consecutive_timeouts += 1
        if self._consecutive_timeouts >= 2:
            self._consecutive_timeouts = 0
            self.log("检测到 USB 链路连续无响应，自动重连串口...")
            with self._tx_lock:
                if self._link is not None:
                    try:
                        self._link.close()
                    except Exception:
                        pass
        return {"ok": False, "connected": True, "port": self._connected_port, "error": "设备响应超时"}

    def sync_time(self, *, log_event: bool = True) -> dict[str, Any]:
        dt = datetime.datetime.now().astimezone()
        tz_off_min = int((dt.utcoffset() or datetime.timedelta()).total_seconds() // 60)
        ts_ms = int(time.time() * 1000)
        ack = self.send_cmd(
            {"type": "dev_set_time", "timestamp_ms": ts_ms, "timezone_offset": tz_off_min},
            wait_ack=True,
        )
        self._last_time_sync_ts = time.time()
        local_str = dt.strftime("%Y-%m-%d %H:%M:%S")
        if log_event:
            self.log(f"已同步电脑时间到小歪: {local_str} (UTC{tz_off_min // 60:+d})")
        return {"ok": bool(ack and ack.get("ok")), "time": local_str, "timezone_offset": tz_off_min}

    def speak(self, text: str, *, chime: bool = True, via_cloud: bool | None = None) -> bool:
        use_cloud = self.via_cloud if via_cloud is None else via_cloud
        if use_cloud:
            return bool(self.send_cmd({"type": "agent_speak", "text": text}, wait_ack=False))
        if chime:
            self._write_json({"type": "agent_sound", "sound": "success"})
            time.sleep(0.35)
        try:
            ulaw = uam.synthesize_ulaw_mac(text, voice=self.voice, rate=16000)
        except Exception as exc:
            self.log(f"本地 TTS 失败({exc})，回退提示音")
            self._write_json({"type": "agent_sound", "sound": "success"})
            return False
        chunk_bytes = 480
        chunk_sec = chunk_bytes / 16000.0
        total = (len(ulaw) + chunk_bytes - 1) // chunk_bytes
        for idx in range(total):
            piece = ulaw[idx * chunk_bytes : (idx + 1) * chunk_bytes]
            if not self._write_json(
                {
                    "type": "agent_audio_chunk",
                    "rate": 16000,
                    "data": base64.b64encode(piece).decode("ascii"),
                }
            ):
                return False
            if idx >= 2:
                time.sleep(chunk_sec * 0.88)
        self._write_json({"type": "agent_audio_end"})
        return True

    def push_jpeg(self, jpeg_bytes: bytes, duration_ms: int = 0) -> dict[str, Any]:
        if not self.connected:
            return {"ok": False, "error": "USB 未连接"}
        if not jpeg_bytes or len(jpeg_bytes) > 65536:
            return {"ok": False, "error": f"JPEG 大小超限 ({len(jpeg_bytes)} bytes, 最大 64KB)"}
        ack = self.send_cmd(
            {"type": "dev_image_begin", "size": len(jpeg_bytes), "duration_ms": duration_ms},
            wait_ack=True,
            timeout_s=1.2,
        )
        if ack is not None and not ack.get("ok"):
            return ack
        chunk_bytes = 540
        for offset in range(0, len(jpeg_bytes), chunk_bytes):
            piece = jpeg_bytes[offset : offset + chunk_bytes]
            if not self._write_json(
                {"type": "dev_image_chunk", "data": base64.b64encode(piece).decode("ascii")}
            ):
                return {"ok": False, "error": "USB 发送图片块失败"}
            time.sleep(0.004)
        end_ack = self.send_cmd({"type": "dev_image_end"}, wait_ack=True, timeout_s=2.5)
        if end_ack and end_ack.get("ok"):
            with self._state_lock:
                if duration_ms == 0:
                    self.subscreen_mode = "custom_image"
            return {"ok": True, "size": len(jpeg_bytes)}
        return end_ack or {"ok": False, "error": "图片解码确认超时"}

    def capture_camera(self, timeout_s: float = 5.0) -> tuple[bool, bytes | str]:
        if not self.connected:
            return False, "USB 未连接"
        with self._cam_lock:
            req_id = self._cam_seq_id
            self._cam_seq_id += 1
            self._cam_req_id = req_id
            self._cam_chunks = {}
            self._cam_error = None
            self._cam_event.clear()
            if not self._write_json({"type": "dev_cam_snap", "id": req_id}):
                return False, "USB 发送拍照指令失败"
            if not self._cam_event.wait(timeout_s):
                self._cam_req_id = 0
                return False, "摄像头拍照回传超时"
            self._cam_req_id = 0
            if self._cam_error:
                return False, self._cam_error
            jpeg = b"".join(self._cam_chunks[k] for k in sorted(self._cam_chunks))
            if len(jpeg) < 100:
                return False, "回传 JPEG 数据为空"
            self.last_camera_jpeg = jpeg
            self.last_camera_ts = time.time()
            return True, jpeg

    def run_theater(self, steps: list[dict[str, Any]]) -> None:
        def _worker() -> None:
            for step in steps:
                if self._stop.is_set():
                    return
                if step.get("emotion"):
                    self._write_json(
                        {"type": "dev_emotion", "emotion": str(step["emotion"]), "clear_hud": True}
                    )
                if step.get("sound"):
                    self._write_json({"type": "agent_sound", "sound": str(step["sound"])})
                if step.get("head_action"):
                    self._write_json(
                        {
                            "type": "dev_head",
                            "cmd": "play_action",
                            "action": str(step["head_action"]),
                            "duration_ms": int(step.get("duration_ms", 0) or 0),
                        }
                    )
                elif isinstance(step.get("head_angle"), list) and len(step["head_angle"]) == 2:
                    self._write_json(
                        {
                            "type": "dev_head",
                            "cmd": "set_angle",
                            "x": int(step["head_angle"][0]),
                            "y": int(step["head_angle"][1]),
                            "duration_ms": int(step.get("duration_ms", 500) or 500),
                        }
                    )
                if step.get("speak"):
                    self.speak(str(step["speak"]), chime=bool(step.get("chime", False)))
                if step.get("wait_ms"):
                    time.sleep(max(0.0, int(step["wait_ms"]) / 1000.0))

        threading.Thread(target=_worker, daemon=True).start()

    def start_pomodoro(self, work_min: int = 25, break_min: int = 5) -> str:
        work_min = max(1, min(120, work_min))
        break_min = max(1, min(60, break_min))
        with self._state_lock:
            self.pomodoro_work_min = work_min
            self.pomodoro_break_min = break_min
            self.pomodoro_phase = "work"
            self.pomodoro_total_sec = work_min * 60
            self.pomodoro_end_ts = time.time() + self.pomodoro_total_sec
            self.pomodoro_active = True
            self.subscreen_mode = "pomodoro"
            self._last_pomo_sent = 0.0
        self.log(f"番茄钟已启动：专注 {work_min} 分钟 / 休息 {break_min} 分钟")
        return f"已启动 {work_min} 分钟专注番茄钟"

    def stop_pomodoro(self) -> str:
        with self._state_lock:
            self.pomodoro_active = False
            if self.subscreen_mode == "pomodoro":
                self.subscreen_mode = "face"
        self._write_json({"type": "agent_clear"})
        self.log("番茄钟已停止")
        return "已停止番茄钟"

    def set_focus_sign(self, text: str, angle_x: int | None = None) -> str:
        cleaned = (text or "").strip()
        if cleaned.lower() in ("off", "clear", "关闭", "退出"):
            with self._state_lock:
                self.subscreen_mode = "face"
            self._write_json({"type": "agent_clear"})
            self._write_json({"type": "dev_head", "cmd": "set_angle", "x": 90, "y": 94, "duration_ms": 500})
            return "已关闭工位勿扰牌并回正"
        label = cleaned or "专注写码中 · 勿扰"
        with self._state_lock:
            self.focus_sign_text = label
            self.focus_sign_angle = angle_x
            self.subscreen_mode = "focus_sign"
        self._write_json(
            {
                "type": "agent_status",
                "agent": "工位状态",
                "status": "waiting",
                "task": label,
                "progress": 100,
                "usage": "请勿打扰 · 留言稍后回复",
                "detail": time.strftime("自 %H:%M 起开启"),
                "ttl_ms": 0,
            }
        )
        if angle_x is not None:
            self._write_json(
                {
                    "type": "dev_head",
                    "cmd": "set_angle",
                    "x": max(15, min(165, int(angle_x))),
                    "y": 94,
                    "duration_ms": 600,
                }
            )
        return f"已开启工位状态牌：{label}"

    def set_subscreen_mode(self, mode: str) -> None:
        with self._state_lock:
            self.subscreen_mode = mode
            self._last_codex_sent = 0.0
            self._last_mac_sent = 0.0
            self._last_pomo_sent = 0.0
        if mode == "face":
            self._write_json({"type": "agent_clear"})
            self._write_json({"type": "dev_image_clear"})
        elif mode == "focus_sign":
            self.set_focus_sign(self.focus_sign_text, self.focus_sign_angle)

    def execute_pc_action(self, action: str, arg: str = "") -> tuple[bool, str]:
        if action == "pomodoro_start":
            m = re.search(r"\d+", arg or "")
            mins = int(m.group(0)) if m else 25
            return True, self.start_pomodoro(mins, self.pomodoro_break_min)
        if action == "pomodoro_stop":
            return True, self.stop_pomodoro()
        if action == "focus_sign":
            return True, self.set_focus_sign(arg)
        handler = uam.PC_ACTIONS.get(action)
        if handler is None:
            return False, f"不支持的电脑动作: {action}"
        return handler(arg)

    def _handle_incoming_line(self, text: str) -> None:
        prefix_idx = text.find(uam.FRAME_PREFIX)
        if prefix_idx >= 0:
            json_idx = text.find("{", prefix_idx + len(uam.FRAME_PREFIX))
            if json_idx >= 0 and not text[prefix_idx + len(uam.FRAME_PREFIX) : json_idx].strip():
                if self._dispatch_json_slice(text, prefix_idx, json_idx):
                    return
        for marker in (
            '{"type":"bridge_tx_audio"',
            '{"type":"bridge_tx_json"',
            '{"type":"bridge_probe"',
            '{"type":"bridge_open"',
            '{"type":"bridge_close"',
            '{"type":"dev_time_req"',
            '{"type":"mcp_req"',
            '{"type":"http_req_begin"',
            '{"type":"http_req_chunk"',
            '{"type":"http_req_end"',
            '{"type":"http_req_cancel"',
            '{"type":"dev_info_res"',
            '{"type":"dev_head_res"',
            '{"type":"cam_chunk"',
            '{"type":"cam_end"',
            '{"type":"agent_ack"',
        ):
            idx = text.find(marker)
            if idx < 0:
                continue
            self._dispatch_json_slice(text, idx, idx)
            return
        self.serial_console.record_log(text)

    def _dispatch_json_slice(self, text: str, log_split_idx: int, json_idx: int) -> bool:
        try:
            msg, end_idx = json.JSONDecoder().raw_decode(text, json_idx)
        except json.JSONDecodeError:
            self.serial_console.record_log(text)
            return True
        if not isinstance(msg, dict):
            return False
        before = text[:log_split_idx].strip()
        if before:
            self.serial_console.record_log(before)
        mtype = msg.get("type")
        if mtype == "bridge_tx_audio":
            self.voice_bridge.send_audio_b64(str(msg.get("d", "")))
        elif mtype == "bridge_tx_json":
            self.voice_bridge.send_json(msg.get("p"))
        elif mtype == "bridge_probe":
            self._write_json({"type": "bridge_hello"})
        elif mtype == "bridge_open":
            self.voice_bridge.open_session(msg)
        elif mtype == "bridge_close":
            self.voice_bridge.close_session(notify_device=False, reason="device_closed")
        elif mtype == "dev_time_req":
            threading.Thread(target=self.sync_time, kwargs={"log_event": True}, daemon=True).start()
        elif mtype == "mcp_req":
            threading.Thread(target=self._handle_mcp_req, args=(msg,), daemon=True).start()
        elif mtype == "http_req_begin":
            self._handle_http_req_begin(msg)
        elif mtype == "http_req_chunk":
            self._handle_http_req_chunk(msg)
        elif mtype == "http_req_end":
            self._handle_http_req_end(msg)
        elif mtype == "http_req_cancel":
            self._handle_http_req_cancel(msg)
        elif mtype == "dev_info_res":
            self._info_data = msg
            self._info_event.set()
        elif mtype == "agent_ack":
            self._ack_data = msg
            self._ack_event.set()
        elif mtype == "cam_chunk":
            if int(msg.get("id", 0) or 0) == self._cam_req_id:
                self._cam_chunks[int(msg.get("seq", 0))] = base64.b64decode(msg.get("data", ""))
        elif mtype == "cam_end":
            if int(msg.get("id", 0) or 0) == self._cam_req_id:
                if not msg.get("ok"):
                    self._cam_error = str(msg.get("error", "capture_failed"))
                self._cam_event.set()
        json_slice = text[json_idx:end_idx]
        if mtype in BULK_RX_TYPES:
            self.serial_console.record_media_suppressed("rx")
        else:
            is_poll = mtype == "dev_info_res" and time.monotonic() > self._manual_info_until
            self.serial_console.record_proto("rx", json_slice, str(mtype or ""), is_poll=is_poll)
        after = text[end_idx:].strip()
        if after:
            self.serial_console.record_log(after)
        return True

    def _handle_mcp_req(self, req: dict[str, Any]) -> None:
        req_id = int(req.get("id", 0) or 0)
        action = str(req.get("action", "")).strip()
        arg = str(req.get("arg", "")).strip()
        self.log(f"语音反控 Mac: action={action} arg={arg!r}")
        ok, result = self.execute_pc_action(action, arg)
        self._write_json({"type": "mcp_res", "id": req_id, "ok": ok, "result": result})
        self.mcp_history.appendleft(
            {
                "time": time.strftime("%H:%M:%S"),
                "action": action,
                "arg": arg,
                "ok": ok,
                "result": result,
            }
        )
        if ok and action == "lock_screen":
            self._write_json(
                {
                    "type": "agent_status",
                    "agent": "Mac",
                    "status": "idle",
                    "task": "电脑已锁屏 · 主人暂离",
                    "progress": 100,
                    "ttl_ms": 15000,
                }
            )

    def _handle_http_req_begin(self, msg: dict[str, Any]) -> None:
        req_id = int(msg.get("id", 0) or 0)
        if req_id <= 0:
            return
        now = time.monotonic()
        headers_in = msg.get("headers")
        headers = (
            {str(k): str(v) for k, v in headers_in.items() if isinstance(k, str)}
            if isinstance(headers_in, dict)
            else {}
        )
        with self._http_lock:
            stale = [k for k, v in self._http_reqs.items() if now - float(v["started"]) > 60.0]
            for k in stale:
                self._http_reqs.pop(k, None)
            self._http_reqs[req_id] = {
                "method": str(msg.get("method", "GET")).upper(),
                "url": str(msg.get("url", "")).strip(),
                "headers": headers,
                "timeout_ms": int(msg.get("timeout_ms", 10000) or 10000),
                "body": bytearray(),
                "started": now,
                "oversized": False,
            }

    def _handle_http_req_chunk(self, msg: dict[str, Any]) -> None:
        req_id = int(msg.get("id", 0) or 0)
        b64 = msg.get("d")
        if req_id <= 0 or not isinstance(b64, str) or not b64:
            return
        try:
            raw = base64.b64decode(b64)
        except Exception:
            return
        with self._http_lock:
            req = self._http_reqs.get(req_id)
            if req is None:
                return
            if len(req["body"]) + len(raw) > 512 * 1024:
                req["oversized"] = True
                return
            req["body"].extend(raw)

    def _handle_http_req_cancel(self, msg: dict[str, Any]) -> None:
        req_id = int(msg.get("id", 0) or 0)
        with self._http_lock:
            self._http_reqs.pop(req_id, None)

    def _handle_http_req_end(self, msg: dict[str, Any]) -> None:
        req_id = int(msg.get("id", 0) or 0)
        with self._http_lock:
            req = self._http_reqs.pop(req_id, None)
        if req is None:
            return
        threading.Thread(target=self._execute_http_proxy, args=(req_id, req), daemon=True).start()

    def _execute_http_proxy(self, req_id: int, req: dict[str, Any]) -> None:
        method = str(req.get("method", "GET"))
        url = str(req.get("url", ""))
        body_bytes = bytes(req.get("body", b""))
        timeout_s = max(1.5, min(30.0, int(req.get("timeout_ms", 10000)) / 1000.0))
        parsed = urllib.parse.urlparse(url)
        short_target = f"{parsed.netloc}{parsed.path}" or url

        if req.get("oversized"):
            self._write_json({"type": "http_res_begin", "id": req_id, "ok": False, "error": "body_too_large"})
            self._write_json({"type": "http_res_end", "id": req_id, "ok": False, "error": "body_too_large"})
            return
        if parsed.scheme not in ("http", "https") or not parsed.netloc:
            self._write_json({"type": "http_res_begin", "id": req_id, "ok": False, "error": "invalid_url"})
            self._write_json({"type": "http_res_end", "id": req_id, "ok": False, "error": "invalid_url"})
            return

        headers: dict[str, str] = {}
        has_ua = False
        for k, v in (req.get("headers") or {}).items():
            kl = k.lower()
            if kl in ("host", "content-length"):
                continue
            if kl == "user-agent":
                has_ua = True
            headers[k] = v
        if not has_ua:
            headers["User-Agent"] = "deskbot-v2/2.6.0"

        data_arg = body_bytes if (body_bytes or method in ("POST", "PUT", "PATCH")) else None
        request = urllib.request.Request(url, data=data_arg, headers=headers, method=method)
        t0 = time.monotonic()
        status = 0
        resp_headers: dict[str, str] = {}
        resp_body = b""
        err_code = ""
        err_detail = ""

        try:
            with self._http_opener(request, timeout=timeout_s) as resp:
                status = int(getattr(resp, "status", 200))
                raw_hdrs = getattr(resp, "headers", None)
                if raw_hdrs is not None:
                    ct = raw_hdrs.get("Content-Type")
                    if ct:
                        resp_headers["content-type"] = str(ct)
                resp_body = resp.read(65536)
        except urllib.error.HTTPError as exc:
            status = int(exc.code)
            if exc.headers is not None:
                ct = exc.headers.get("Content-Type")
                if ct:
                    resp_headers["content-type"] = str(ct)
            try:
                resp_body = exc.read(65536)
            except Exception:
                resp_body = b""
        except urllib.error.URLError as exc:
            reason = exc.reason
            if isinstance(reason, socket.gaierror):
                err_code = "dns_failed"
            elif isinstance(reason, ssl.SSLError):
                err_code = "tls_failed"
            elif isinstance(reason, (TimeoutError, socket.timeout)):
                err_code = "timeout"
            else:
                err_code = "connect_failed"
            err_detail = str(reason)[:160]
        except (TimeoutError, socket.timeout) as exc:
            err_code = "timeout"
            err_detail = str(exc)[:160]
        except ssl.SSLError as exc:
            err_code = "tls_failed"
            err_detail = str(exc)[:160]
        except Exception as exc:
            err_code = "http_failed"
            err_detail = str(exc)[:160]

        elapsed_ms = int((time.monotonic() - t0) * 1000)
        if err_code:
            self.log(f"USB HTTP 代理失败: {method} {short_target} ({err_code}: {err_detail})")
            self.voice_bridge._record_proto(
                "err",
                "http",
                "http_proxy",
                f"{method} {short_target} → {err_code} ({elapsed_ms}ms)",
                {"method": method, "url": url, "error": err_code, "detail": err_detail},
                len(body_bytes),
            )
            self._write_json(
                {"type": "http_res_begin", "id": req_id, "ok": False, "error": err_code, "detail": err_detail}
            )
            self._write_json({"type": "http_res_end", "id": req_id, "ok": False, "error": err_code})
            return

        self.log(
            f"USB HTTP 代理: {method} {short_target} -> {status} "
            f"({len(body_bytes) / 1024:.1f} KB -> {len(resp_body)} B, {elapsed_ms}ms)"
        )
        self.voice_bridge._record_proto(
            "sys",
            "http",
            "http_proxy",
            f"{method} {short_target} → HTTP {status} ({len(body_bytes)/1024:.1f}KB→{len(resp_body)}B · {elapsed_ms}ms)",
            {"method": method, "url": url, "status": status, "tx_bytes": len(body_bytes), "rx_bytes": len(resp_body)},
            len(body_bytes) + len(resp_body),
        )
        if not self._write_json(
            {
                "type": "http_res_begin",
                "id": req_id,
                "ok": True,
                "status": status,
                "headers": resp_headers,
                "size": len(resp_body),
            }
        ):
            return
        chunk_bytes = 540
        for offset in range(0, len(resp_body), chunk_bytes):
            piece = resp_body[offset : offset + chunk_bytes]
            if not self._write_json(
                {"type": "http_res_chunk", "id": req_id, "d": base64.b64encode(piece).decode("ascii")}
            ):
                return
            if offset + chunk_bytes < len(resp_body):
                time.sleep(0.002)
        self._write_json({"type": "http_res_end", "id": req_id, "ok": True})

    def _reader_loop(self) -> None:
        while not self._stop.is_set():
            port = self.explicit_port or uam.find_usb_port()
            if not port:
                time.sleep(1.0)
                continue
            link = uam.UsbJsonLink(port)
            try:
                link.open()
                with self._tx_lock:
                    self._link = link
                    self._connected_port = port
                self.log(f"已连接小歪 USB: {port}")
                self.serial_console.record_sys(f"已连接 USB 串口: {port}", level="I")
                # Reset any orphaned bridge session if the console restarted mid-conversation.
                self._write_json({"type": "bridge_hello"})
                self._write_json({"type": "bridge_closed", "reason": "host_ready"})
                threading.Thread(target=self.sync_time, kwargs={"log_event": True}, daemon=True).start()
                buf = bytearray()
                while not self._stop.is_set():
                    chunk = link._read_some(0.15)
                    if not chunk:
                        continue
                    self.serial_console.add_rx_bytes(len(chunk))
                    buf.extend(chunk)
                    while b"\n" in buf:
                        raw_line, _, rest = buf.partition(b"\n")
                        buf = bytearray(rest)
                        text = raw_line.decode("utf-8", errors="replace").rstrip("\r")
                        if text.strip():
                            self._handle_incoming_line(text)
                    if len(buf) > 65536:
                        text = buf.decode("utf-8", errors="replace").rstrip("\r")
                        buf.clear()
                        if text.strip():
                            self._handle_incoming_line(text)
            except OSError as exc:
                if not self._stop.is_set():
                    self.log(f"USB 连接断开 ({exc})，等待重连...")
                    self.serial_console.record_sys(f"USB 串口断开 ({exc})，等待重连…", level="W")
            finally:
                try:
                    self.voice_bridge.close_session(notify_device=False, reason="usb_disconnected")
                except Exception:
                    pass
                with self._tx_lock:
                    if self._link is link:
                        self._link = None
                        self._connected_port = None
                try:
                    link.close()
                except Exception:
                    pass
                if self._reconnect_fast.is_set():
                    self._reconnect_fast.clear()
                    self._stop.wait(0.25)
                else:
                    self._stop.wait(1.5)

    def _scheduler_loop(self) -> None:
        sessions_dir = Path.home() / ".codex" / "sessions"
        while not self._stop.is_set():
            time.sleep(1.0)
            if not self.connected:
                continue
            now = time.time()
            if now - self._last_time_sync_ts >= 1800:
                self.sync_time(log_event=False)
            with self._state_lock:
                mode = self.subscreen_mode
                pomo_active = self.pomodoro_active
                pomo_phase = self.pomodoro_phase
                pomo_end = self.pomodoro_end_ts
                pomo_total = self.pomodoro_total_sec
                work_min = self.pomodoro_work_min
                break_min = self.pomodoro_break_min
                codex_watch = self.codex_watch_enabled
                codex_speak = self.codex_speak_on_done
                care_on = self.care_enabled
                care_int = self.care_interval_min
                cal_on = self.calendar_alert_enabled

            # 1. Pomodoro tick & phase completion
            if pomo_active:
                rem = int(pomo_end - now)
                if rem <= 0:
                    if pomo_phase == "work":
                        with self._state_lock:
                            self.pomodoro_phase = "break"
                            self.pomodoro_total_sec = break_min * 60
                            self.pomodoro_end_ts = now + self.pomodoro_total_sec
                        self.log("番茄钟专注阶段完成，进入休息")
                        self._write_json(
                            {
                                "type": "agent_status",
                                "agent": "番茄钟",
                                "status": "done",
                                "task": f"专注完成！休息 {break_min} 分钟",
                                "progress": 100,
                                "usage": "站起来喝口水、活动下颈椎吧",
                                "ttl_ms": 15000,
                                "notify": True,
                            }
                        )
                        threading.Thread(
                            target=self.speak,
                            args=(f"番茄钟专注结束啦，起来喝口水休息 {break_min} 分钟吧",),
                            daemon=True,
                        ).start()
                    else:
                        with self._state_lock:
                            self.pomodoro_active = False
                            if self.subscreen_mode == "pomodoro":
                                self.subscreen_mode = "face"
                        self.log("番茄钟休息结束")
                        threading.Thread(
                            target=self.speak,
                            args=("休息结束啦，准备好开始下一轮专注了吗？",),
                            daemon=True,
                        ).start()
                elif mode == "pomodoro" and (now - self._last_pomo_sent) >= 1.0:
                    self._last_pomo_sent = now
                    elapsed = max(0, pomo_total - rem)
                    pct = max(0, min(100, int(elapsed * 100 / max(1, pomo_total))))
                    mm, ss = divmod(rem, 60)
                    self._write_json(
                        {
                            "type": "agent_status",
                            "agent": "番茄钟",
                            "status": "running" if pomo_phase == "work" else "done",
                            "task": f"{'专注倒计时' if pomo_phase == 'work' else '休息倒计时'}  {mm:02d}:{ss:02d}",
                            "progress": pct,
                            "usage": f"专注 {work_min}m · 休息 {break_min}m",
                            "detail": "保持节奏，屏蔽干扰",
                            "ttl_ms": 10000,
                        }
                    )

            # 2. Mac telemetry subscreen
            if mode == "mac_stats" and (now - self._last_mac_sent) >= 3.0:
                self._last_mac_sent = now
                st = read_mac_stats()
                self._write_json(
                    {
                        "type": "agent_status",
                        "agent": "Mac 副屏",
                        "status": "running",
                        "task": f"CPU {st['cpu_pct']}%  ·  内存 {st['mem_text']}",
                        "progress": st["cpu_pct"],
                        "tokens": st["mem_pct"],
                        "tokens_limit": 100,
                        "usage": f"内存占用 {st['mem_pct']}% ({st['mem_text']})",
                        "detail": f"负载 {st['load1']}  {st['batt_text']}  {time.strftime('%H:%M')}",
                        "ttl_ms": 12000,
                    }
                )

            # 3. Codex live monitor (HUD when mode=='codex', voice alert always when codex_watch)
            if codex_watch and (now - self._last_codex_sent) >= 2.0:
                latest = uam.find_latest_codex_session(sessions_dir)
                if latest is not None:
                    payload = uam.parse_codex_session(latest)
                    just_done = self._last_codex_status == "running" and payload["status"] == "done"
                    self._last_codex_status = payload["status"]
                    if mode == "codex" and (
                        payload != self._last_codex_payload or (now - self._last_codex_sent) >= 5.0
                    ):
                        if just_done:
                            payload["notify"] = True
                        self._write_json(payload)
                        self._last_codex_payload = payload
                        self._last_codex_sent = now
                    if just_done and codex_speak and not self.voice_bridge.active:
                        self.log("检测到 Codex 任务完成，触发语音提醒")
                        threading.Thread(
                            target=self.speak,
                            args=("Codex 任务已完成，可以回来验收了",),
                            daemon=True,
                        ).start()

            # 4. Proactive Care reminders (drink water / stretch neck)
            if care_on and (now - self._last_care_ts) >= care_int * 60:
                self._last_care_ts = now
                self.log("触发主动陪伴关怀提醒")
                self.run_theater(
                    [
                        {"emotion": "happy", "head_action": "nod_head"},
                        {
                            "speak": "已经忙了一阵啦，喝口水活动一下颈椎吧",
                            "chime": True,
                        },
                    ]
                )

            # 5. Calendar next-meeting 5-minute alert
            if cal_on and (now - self._last_cal_check_ts) >= 120:
                self._last_cal_check_ts = now
                ok, txt = uam.handle_pc_next_meeting("")
                if ok and "大约" in txt:
                    m = re.search(r"大约\s*(\d+)\s*分钟", txt)
                    if m and 0 <= int(m.group(1)) <= 5 and txt not in self._alerted_meetings:
                        self._alerted_meetings.add(txt)
                        self.log(f"触发日历开会提醒: {txt}")
                        self.run_theater(
                            [
                                {"emotion": "surprised", "sound": "exclamation"},
                                {"head_action": "look_up", "duration_ms": 500},
                                {"speak": txt, "chime": False},
                                {"head_action": "center", "duration_ms": 500},
                            ]
                        )

    def snapshot_state(self) -> dict[str, Any]:
        with self._state_lock:
            pomo_rem = max(0, int(self.pomodoro_end_ts - time.time())) if self.pomodoro_active else 0
            return {
                "connected": self.connected,
                "bridge_active": self.voice_bridge.active,
                "port": self._connected_port,
                "subscreen_mode": self.subscreen_mode,
                "focus_sign_text": self.focus_sign_text,
                "pomodoro": {
                    "active": self.pomodoro_active,
                    "phase": self.pomodoro_phase,
                    "remaining_sec": pomo_rem,
                    "work_min": self.pomodoro_work_min,
                    "break_min": self.pomodoro_break_min,
                },
                "codex_watch_enabled": self.codex_watch_enabled,
                "codex_speak_on_done": self.codex_speak_on_done,
                "care_enabled": self.care_enabled,
                "care_interval_min": self.care_interval_min,
                "calendar_alert_enabled": self.calendar_alert_enabled,
                "playbooks": {k: v["title"] for k, v in uam.PLAYBOOKS.items()},
                "head_presets": HEAD_PRESETS,
                "emotions": EMOTIONS,
                "pc_actions": sorted(list(uam.PC_ACTIONS.keys()) + ["pomodoro_start", "pomodoro_stop", "focus_sign"]),
                "mcp_history": list(self.mcp_history),
                "logs": list(self.event_log)[:25],
            }


