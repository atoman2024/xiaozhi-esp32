"""ESP-IDF serial log parser, interactive `/` shortcuts, and ring buffer."""

from __future__ import annotations

import collections
import re
import threading
import time
from typing import Any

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

ANSI_ESCAPE_RE = re.compile(r"\x1b\[[0-9;?]*[ -/]*[@-~]")
ESP_LOG_RE = re.compile(r"^([EWIDV])\s+\((\d+)\)\s+([^:]{1,48}):\s*(.*)$")
ERROR_HINT_RE = re.compile(
    r"(Guru Meditation|Backtrace:|assert failed|ESP_ERROR_CHECK failed|abort\(\) was called"
    r"|BROWNOUT|LoadProhibited|StoreProhibited|InstrFetchProhibited|Task watchdog got triggered)",
    re.IGNORECASE,
)
BULK_RX_TYPES = frozenset({"bridge_tx_audio", "cam_chunk", "http_req_chunk"})
BULK_TX_TYPES = frozenset({"bridge_rx_audio", "agent_audio_chunk", "dev_image_chunk", "http_res_chunk"})
SERIAL_EOL_MAP = {"lf": "\n", "crlf": "\r\n", "cr": "\r", "none": ""}

SERIAL_SHORTCUT_HELP = [
    "快捷命令列表（以 / 开头；取消勾选「快捷 /」或直接输入文本/JSON 可原样透传串口）：",
    "  /ping                      发送心跳测试 (agent_ping)",
    "  /info                      查询设备状态与内存/温度 (dev_info)",
    "  /time                      同步本机时间到设备",
    "  /head status               查询云台舵机当前角度与限位",
    "  /head center | stop        云台回正 / 急停",
    "  /head <x> <y> [ms]         设置云台角度，例如 /head 110 94 400",
    "  /head <preset>             执行预设动作，例如 /head nod_head / shake_head / dj",
    "  /head auto on|off          开关自主张望",
    "  /head ylock on|off         开关 Y 轴俯仰锁",
    "  /emo <emotion>             切换表情，例如 /emo happy / thinking / surprised",
    "  /vol <0-100>               设置音量，例如 /vol 65",
    "  /wifi on|off               开启或关闭 Wi-Fi 射频",
    "  /sound <name>              播放设备提示音（success / exclamation 等）",
    "  /say <text>                触发唤醒/云端对话，例如 /say 小贝小贝",
    "  /hud clear                 清除副屏 HUD 卡片",
    "  /cam                       请求摄像头拍照",
    "  /reboot                    重启设备",
    "  /reconnect                 重连本机 USB 串口",
    "  /clear                     清空终端日志缓冲",
]


def parse_esp_log_line(raw: str) -> dict[str, Any]:
    """Strip ANSI escape codes and parse standard ESP-IDF log metadata."""
    clean = ANSI_ESCAPE_RE.sub("", raw).rstrip("\r\n")
    m = ESP_LOG_RE.match(clean)
    if m:
        return {
            "text": clean,
            "level": m.group(1),
            "mcu_ms": int(m.group(2)),
            "tag": m.group(3).strip(),
            "msg": m.group(4),
        }
    if ERROR_HINT_RE.search(clean):
        return {"text": clean, "level": "E", "mcu_ms": None, "tag": "", "msg": clean}
    return {"text": clean, "level": "", "mcu_ms": None, "tag": "", "msg": clean}


def resolve_serial_shortcut(command: str) -> dict[str, Any]:
    """Expand a `/` interactive shortcut into a local action or device JSON payload."""
    raw = command.strip()
    parts = raw.split()
    if not parts:
        return {"action": "error", "error": "空指令"}
    cmd = parts[0].lower()
    args = parts[1:]

    if cmd in ("/help", "/?"):
        return {"action": "help", "lines": SERIAL_SHORTCUT_HELP}
    if cmd == "/clear":
        return {"action": "clear"}
    if cmd == "/reconnect":
        return {"action": "reconnect"}
    if cmd == "/time":
        return {"action": "sync_time"}
    if cmd == "/ping":
        return {"action": "send_json", "payload": {"type": "agent_ping"}, "label": raw}
    if cmd == "/info":
        return {"action": "send_json", "payload": {"type": "dev_info"}, "label": raw}
    if cmd == "/reboot":
        return {"action": "send_json", "payload": {"type": "dev_reboot"}, "label": raw}
    if cmd == "/cam":
        return {"action": "send_json", "payload": {"type": "dev_cam_snap", "id": 999}, "label": raw}
    if cmd == "/hud":
        if args and args[0].lower() == "clear":
            return {"action": "send_json", "payload": {"type": "agent_clear"}, "label": raw}
        return {"action": "error", "error": "用法: /hud clear"}
    if cmd == "/vol":
        if len(args) != 1 or not args[0].lstrip("-").isdigit():
            return {"action": "error", "error": "用法: /vol <0-100>"}
        vol = max(0, min(100, int(args[0])))
        return {"action": "send_json", "payload": {"type": "dev_set_volume", "volume": vol}, "label": raw}
    if cmd == "/wifi":
        if len(args) != 1 or args[0].lower() not in ("on", "off", "1", "0"):
            return {"action": "error", "error": "用法: /wifi on|off"}
        enabled = args[0].lower() in ("on", "1")
        return {"action": "send_json", "payload": {"type": "dev_wifi_power", "enabled": enabled}, "label": raw}
    if cmd in ("/emo", "/emotion"):
        if not args:
            return {"action": "error", "error": f"用法: /emo <表情>（可选: {', '.join(EMOTIONS[:8])}…）"}
        return {
            "action": "send_json",
            "payload": {"type": "dev_emotion", "emotion": args[0], "clear_hud": True},
            "label": raw,
        }
    if cmd == "/sound":
        sound = args[0] if args else "success"
        return {"action": "send_json", "payload": {"type": "agent_sound", "sound": sound}, "label": raw}
    if cmd in ("/say", "/speak"):
        text = raw.split(None, 1)[1].strip() if len(parts) > 1 else ""
        if not text:
            return {"action": "error", "error": "用法: /say <文本>"}
        return {"action": "send_json", "payload": {"type": "agent_speak", "text": text}, "label": raw}
    if cmd == "/head":
        if not args:
            return {"action": "error", "error": "用法: /head status | center | stop | <x> <y> [ms] | <preset>"}
        sub = args[0].lower()
        if sub == "status":
            return {"action": "send_json", "payload": {"type": "dev_head", "cmd": "status"}, "label": raw}
        if sub == "stop":
            return {
                "action": "send_json",
                "payload": {"type": "dev_head", "cmd": "stop", "recenter": False},
                "label": raw,
            }
        if sub == "center":
            return {
                "action": "send_json",
                "payload": {"type": "dev_head", "cmd": "set_angle", "x": 90, "y": 94, "duration_ms": 450},
                "label": raw,
            }
        if sub in ("auto", "ylock"):
            if len(args) != 2 or args[1].lower() not in ("on", "off", "1", "0"):
                return {"action": "error", "error": f"用法: /head {sub} on|off"}
            enabled = args[1].lower() in ("on", "1")
            head_cmd = "set_auto" if sub == "auto" else "set_y_lock"
            return {
                "action": "send_json",
                "payload": {"type": "dev_head", "cmd": head_cmd, "enabled": enabled},
                "label": raw,
            }
        if len(args) >= 2 and args[0].lstrip("-").isdigit() and args[1].lstrip("-").isdigit():
            x = int(args[0])
            y = int(args[1])
            dur = int(args[2]) if len(args) >= 3 and args[2].isdigit() else 400
            return {
                "action": "send_json",
                "payload": {"type": "dev_head", "cmd": "set_angle", "x": x, "y": y, "duration_ms": dur},
                "label": raw,
            }
        return {
            "action": "send_json",
            "payload": {"type": "dev_head", "cmd": "play_action", "action": args[0]},
            "label": raw,
        }

    return {"action": "error", "error": f"未知快捷命令 {cmd}，输入 /help 查看可用命令"}


class SerialConsoleBuffer:
    """Thread-safe ring buffer for live USB serial firmware logs and command interaction."""

    def __init__(self, maxlen: int = 2500) -> None:
        self._lock = threading.Lock()
        self.entries: collections.deque[dict[str, Any]] = collections.deque(maxlen=maxlen)
        self._seq = 0
        self.rx_lines = 0
        self.tx_lines = 0
        self.rx_bytes = 0
        self.tx_bytes = 0
        self.rx_media_suppressed = 0
        self.tx_media_suppressed = 0
        self.error_count = 0
        self.warn_count = 0

    @staticmethod
    def _ts_ms() -> str:
        t = time.time()
        lt = time.localtime(t)
        return f"{time.strftime('%H:%M:%S', lt)}.{int((t % 1) * 1000):03d}"

    def _append_locked(self, entry: dict[str, Any]) -> dict[str, Any]:
        self._seq += 1
        entry["seq"] = self._seq
        entry["ts"] = self._ts_ms()
        self.entries.append(entry)
        return entry

    def add_rx_bytes(self, nbytes: int) -> None:
        if nbytes <= 0:
            return
        with self._lock:
            self.rx_bytes += nbytes

    def record_media_suppressed(self, direction: str, nbytes: int = 0) -> None:
        with self._lock:
            if direction == "tx":
                self.tx_media_suppressed += 1
                self.tx_bytes += max(0, nbytes)
            else:
                self.rx_media_suppressed += 1

    def record_log(self, raw_text: str) -> dict[str, Any] | None:
        parsed = parse_esp_log_line(raw_text)
        if not parsed["text"]:
            return None
        with self._lock:
            self.rx_lines += 1
            lvl = parsed["level"]
            if lvl == "E":
                self.error_count += 1
            elif lvl == "W":
                self.warn_count += 1
            return self._append_locked(
                {
                    "dir": "rx",
                    "kind": "log",
                    "level": lvl,
                    "tag": parsed["tag"],
                    "mcu_ms": parsed["mcu_ms"],
                    "msg": parsed["msg"],
                    "text": parsed["text"],
                    "meta": "",
                }
            )

    def record_proto(
        self,
        direction: str,
        raw_json: str,
        mtype: str = "",
        *,
        is_poll: bool = False,
        manual: bool = False,
        meta: str = "",
        nbytes: int = 0,
    ) -> dict[str, Any]:
        kind = "manual" if manual else ("poll" if is_poll else "proto")
        with self._lock:
            if direction == "tx":
                self.tx_lines += 1
                self.tx_bytes += max(0, nbytes)
            else:
                self.rx_lines += 1
            return self._append_locked(
                {
                    "dir": direction,
                    "kind": kind,
                    "level": "",
                    "tag": mtype,
                    "mcu_ms": None,
                    "msg": raw_json,
                    "text": raw_json,
                    "meta": meta,
                }
            )

    def record_manual_tx(self, text: str, nbytes: int, meta: str = "") -> dict[str, Any]:
        with self._lock:
            self.tx_lines += 1
            self.tx_bytes += max(0, nbytes)
            return self._append_locked(
                {
                    "dir": "tx",
                    "kind": "manual",
                    "level": "",
                    "tag": "RAW",
                    "mcu_ms": None,
                    "msg": text,
                    "text": text,
                    "meta": meta,
                }
            )

    def record_sys(self, text: str, level: str = "I") -> dict[str, Any]:
        with self._lock:
            return self._append_locked(
                {
                    "dir": "sys",
                    "kind": "sys",
                    "level": level,
                    "tag": "CONSOLE",
                    "mcu_ms": None,
                    "msg": text,
                    "text": text,
                    "meta": "",
                }
            )

    def snapshot(self, after_seq: int = 0, limit: int = 800) -> dict[str, Any]:
        limit = max(1, min(2500, int(limit)))
        with self._lock:
            oldest_seq = self.entries[0]["seq"] if self.entries else self._seq + 1
            truncated = after_seq > 0 and bool(self.entries) and oldest_seq > after_seq + 1
            if after_seq <= 0:
                selected = list(self.entries)[-limit:]
                if len(self.entries) > limit:
                    truncated = True
            else:
                selected = [e for e in self.entries if e["seq"] > after_seq]
                if len(selected) > limit:
                    selected = selected[-limit:]
                    truncated = True
            return {
                "last_seq": self._seq,
                "truncated": truncated,
                "stats": {
                    "rx_lines": self.rx_lines,
                    "tx_lines": self.tx_lines,
                    "rx_bytes": self.rx_bytes,
                    "tx_bytes": self.tx_bytes,
                    "rx_media_suppressed": self.rx_media_suppressed,
                    "tx_media_suppressed": self.tx_media_suppressed,
                    "error_count": self.error_count,
                    "warn_count": self.warn_count,
                    "buffered": len(self.entries),
                },
                "entries": selected,
            }

    def clear(self) -> None:
        with self._lock:
            self.entries.clear()
            self.error_count = 0
            self.warn_count = 0


