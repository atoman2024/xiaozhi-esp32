"""Shared USB Serial/JTAG link, audio/image helpers, Codex parser, and host actions."""

from __future__ import annotations

import argparse
import base64
import ctypes
import datetime
import glob
import http.server
import json
import os
import re
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import termios
import time
import urllib.request
from pathlib import Path
from typing import Any

try:
    import serial  # type: ignore
except ImportError:
    serial = None


def find_usb_port() -> str | None:
    patterns = [
        "/dev/cu.usbmodem*",
        "/dev/ttyACM*",
        "/dev/ttyUSB*",
    ]
    for pattern in patterns:
        matches = sorted(glob.glob(pattern))
        if matches:
            return matches[0]
    return None


def auto_detect_port() -> str:
    port = find_usb_port()
    if port:
        return port
    raise SystemExit("No USB serial device found. Specify --port explicitly.")


FRAME_PREFIX = "@@DB1 "


class UsbJsonLink:
    """Line-oriented JSON transport over ESP32-S3 USB Serial/JTAG without resetting the MCU."""

    def __init__(self, port: str, baudrate: int = 115200) -> None:
        self.port = port
        self.baudrate = baudrate
        self._ser = None
        self._fd: int | None = None

    def __enter__(self) -> "UsbJsonLink":
        self.open()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def open(self) -> None:
        # On macOS/Linux, opening the TTY directly with HUPCL cleared and without
        # toggling DTR/RTS avoids triggering ESP32-S3 USB Serial/JTAG auto-reset.
        if os.name == "posix":
            fd = os.open(self.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
            attrs = termios.tcgetattr(fd)
            attrs[0] = 0  # iflag
            attrs[1] = 0  # oflag
            attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
            attrs[3] = 0  # lflag (raw)
            attrs[4] = termios.B115200
            attrs[5] = termios.B115200
            termios.tcsetattr(fd, termios.TCSANOW, attrs)
            self._fd = fd
            time.sleep(0.02)
            self._write(b"\n")
            return

        if serial is not None:
            ser = serial.Serial()
            ser.port = self.port
            ser.baudrate = self.baudrate
            ser.timeout = 0.25
            ser.write_timeout = 1.0
            ser.open()
            self._ser = ser
            return
        raise RuntimeError("pyserial is required on non-POSIX platforms")

    def close(self) -> None:
        if self._ser is not None:
            try:
                self._ser.close()
            finally:
                self._ser = None
        if self._fd is not None:
            try:
                os.close(self._fd)
            finally:
                self._fd = None

    def _write(self, data: bytes) -> None:
        if self._ser is not None:
            self._ser.write(data)
            self._ser.flush()
            return
        assert self._fd is not None
        view = memoryview(data)
        while view:
            _, writable, _ = select.select([], [self._fd], [], 1.0)
            if not writable:
                raise TimeoutError("USB serial write timed out")
            try:
                written = os.write(self._fd, view)
            except BlockingIOError:
                continue
            view = view[written:]

    def _read_some(self, timeout_s: float) -> bytes:
        if self._ser is not None:
            self._ser.timeout = timeout_s
            return self._ser.read(4096)
        assert self._fd is not None
        ready, _, _ = select.select([self._fd], [], [], timeout_s)
        if not ready:
            return b""
        try:
            return os.read(self._fd, 4096)
        except BlockingIOError:
            return b""

    def send(self, payload: dict[str, Any], wait_ack_s: float = 0.8) -> dict[str, Any] | None:
        return self.send_and_wait(payload, expect_type="agent_ack", timeout_s=wait_ack_s)

    def send_and_wait(
        self,
        payload: dict[str, Any],
        expect_type: str = "agent_ack",
        timeout_s: float = 0.8,
    ) -> dict[str, Any] | None:
        json_str = json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
        line = (FRAME_PREFIX + json_str + "\n").encode("utf-8")
        self._write(line)
        if timeout_s <= 0:
            return None
        needle = f'{{"type":"{expect_type}"'
        deadline = time.monotonic() + timeout_s
        buf = bytearray()
        while time.monotonic() < deadline:
            chunk = self._read_some(min(0.15, max(0.02, deadline - time.monotonic())))
            if not chunk:
                continue
            buf.extend(chunk)
            while b"\n" in buf:
                raw_line, _, rest = buf.partition(b"\n")
                buf = bytearray(rest)
                text = raw_line.decode("utf-8", errors="ignore").strip()
                p_idx = text.find(FRAME_PREFIX)
                if p_idx >= 0:
                    j_idx = text.find("{", p_idx + len(FRAME_PREFIX))
                    if j_idx >= 0:
                        try:
                            msg, _ = json.JSONDecoder().raw_decode(text, j_idx)
                            if isinstance(msg, dict) and msg.get("type") == expect_type:
                                return msg
                        except json.JSONDecodeError:
                            pass
                idx = text.find(needle)
                if idx >= 0:
                    try:
                        return json.loads(text[idx:])
                    except json.JSONDecodeError:
                        pass
        return None

    def push_jpeg_bytes(self, jpeg_bytes: bytes, duration_ms: int = 0) -> dict[str, Any] | None:
        if not jpeg_bytes or len(jpeg_bytes) > 65536:
            raise ValueError(f"JPEG size {len(jpeg_bytes)} must be within 1..65536 bytes")
        ack = self.send(
            {"type": "dev_image_begin", "size": len(jpeg_bytes), "duration_ms": duration_ms},
            wait_ack_s=1.0,
        )
        if ack is not None and not ack.get("ok"):
            return ack
        chunk_bytes = 540  # 720 chars base64
        for offset in range(0, len(jpeg_bytes), chunk_bytes):
            piece = jpeg_bytes[offset : offset + chunk_bytes]
            self.send(
                {
                    "type": "dev_image_chunk",
                    "data": base64.b64encode(piece).decode("ascii"),
                },
                wait_ack_s=0.0,
            )
            time.sleep(0.004)
        return self.send({"type": "dev_image_end"}, wait_ack_s=2.0)

    def capture_camera_jpeg(self, req_id: int = 1, timeout_s: float = 5.0) -> bytes:
        self.send({"type": "dev_cam_snap", "id": req_id}, wait_ack_s=0.0)
        deadline = time.monotonic() + timeout_s
        buf = bytearray()
        chunks: dict[int, bytes] = {}
        while time.monotonic() < deadline:
            raw = self._read_some(min(0.15, max(0.02, deadline - time.monotonic())))
            if not raw:
                continue
            buf.extend(raw)
            while b"\n" in buf:
                raw_line, _, rest = buf.partition(b"\n")
                buf = bytearray(rest)
                text = raw_line.decode("utf-8", errors="ignore").strip()
                for marker in ('{"type":"cam_chunk"', '{"type":"cam_end"', '{"type":"cam_begin"'):
                    idx = text.find(marker)
                    if idx < 0:
                        continue
                    try:
                        msg = json.loads(text[idx:])
                    except json.JSONDecodeError:
                        continue
                    if int(msg.get("id", 0) or 0) != req_id:
                        continue
                    mtype = msg.get("type")
                    if mtype == "cam_chunk":
                        seq = int(msg.get("seq", 0))
                        chunks[seq] = base64.b64decode(msg.get("data", ""))
                    elif mtype == "cam_end":
                        if not msg.get("ok"):
                            raise RuntimeError(msg.get("error", "capture_failed"))
                        return b"".join(chunks[k] for k in sorted(chunks))
        raise TimeoutError("Timed out waiting for camera JPEG over USB")


def convert_image_to_deskbot_jpeg(src_path: Path, quality: int = 75) -> bytes:
    """Resize any local image to fit 284x240 JPEG <= 64KB using macOS `sips`."""
    sips = shutil.which("sips")
    if not sips:
        raw = src_path.read_bytes()
        if len(raw) <= 65536 and raw[:2] == b"\xff\xd8":
            return raw
        raise RuntimeError("`sips` is required on macOS to resize non-JPEG images")
    with tempfile.NamedTemporaryFile(suffix=".jpg", delete=False) as tmp:
        out_path = Path(tmp.name)
    try:
        for q in (quality, 60, 45):
            subprocess.run(
                [
                    sips,
                    "-Z",
                    "284",
                    "--cropToHeightWidth",
                    "240",
                    "284",
                    "-s",
                    "format",
                    "jpeg",
                    "-s",
                    "formatOptions",
                    str(q),
                    str(src_path),
                    "--out",
                    str(out_path),
                ],
                check=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            data = out_path.read_bytes()
            if len(data) <= 65000:
                return data
        return out_path.read_bytes()
    finally:
        out_path.unlink(missing_ok=True)


PLAYBOOKS: dict[str, dict[str, Any]] = {
    "disco": {
        "title": "小歪蹦迪",
        "steps": [
            {"emotion": "happy", "sound": "popup"},
            {"head_action": "dj", "duration_ms": 2200},
            {"speak": "音乐响起来，跟小歪一起摇摆！", "chime": False},
            {"head_action": "center", "duration_ms": 500, "emotion": "neutral"},
        ],
    },
    "want_attention": {
        "title": "求关注",
        "steps": [
            {"emotion": "winking", "head_action": "look_left", "duration_ms": 500},
            {"wait_ms": 450},
            {"head_action": "look_right", "duration_ms": 500},
            {"speak": "主人，写代码辛苦啦，看看我嘛！", "chime": False},
            {"head_action": "center", "duration_ms": 500, "emotion": "happy"},
        ],
    },
    "patrol_lr": {
        "title": "左右巡查",
        "steps": [
            {"emotion": "thinking", "head_angle": [32, 94], "duration_ms": 850},
            {"wait_ms": 600},
            {"head_angle": [148, 94], "duration_ms": 1200},
            {"wait_ms": 600},
            {"emotion": "cool", "head_action": "center", "duration_ms": 600},
            {"speak": "工位周围一切正常，安全！", "chime": False},
        ],
    },
    "shy": {
        "title": "害羞",
        "steps": [
            {"emotion": "embarrassed", "head_action": "look_down", "duration_ms": 700},
            {"speak": "哎呀，别一直盯着我看啦，人家会害羞的", "chime": False},
            {"wait_ms": 300},
            {"head_action": "center", "duration_ms": 600, "emotion": "happy"},
        ],
    },
    "celebrate": {
        "title": "上线庆祝",
        "steps": [
            {"emotion": "laughing", "sound": "success"},
            {"head_action": "nod_head_fast", "duration_ms": 1200},
            {"speak": "太棒啦，任务顺利通过，辛苦了！", "chime": False},
            {"head_action": "center", "duration_ms": 500},
        ],
    },
    "meeting_alert": {
        "title": "开会提醒",
        "steps": [
            {"emotion": "surprised", "sound": "exclamation"},
            {"head_action": "look_up", "duration_ms": 500},
            {"speak": "提醒一下，马上就要开会了，记得准备哦", "chime": False},
            {"head_action": "center", "duration_ms": 500},
        ],
    },
}


def run_playbook(
    link: UsbJsonLink,
    steps: list[dict[str, Any]],
    *,
    voice: str = "Tingting",
    via_cloud: bool = False,
) -> None:
    for step in steps:
        if "emotion" in step and step["emotion"]:
            link.send({"type": "dev_emotion", "emotion": str(step["emotion"]), "clear_hud": True}, wait_ack_s=0.3)
        if "sound" in step and step["sound"]:
            link.send({"type": "agent_sound", "sound": str(step["sound"])}, wait_ack_s=0.3)
        if "head_action" in step and step["head_action"]:
            link.send(
                {
                    "type": "dev_head",
                    "cmd": "play_action",
                    "action": str(step["head_action"]),
                    "duration_ms": int(step.get("duration_ms", 0) or 0),
                },
                wait_ack_s=0.3,
            )
        elif "head_angle" in step and isinstance(step["head_angle"], list) and len(step["head_angle"]) == 2:
            link.send(
                {
                    "type": "dev_head",
                    "cmd": "set_angle",
                    "x": int(step["head_angle"][0]),
                    "y": int(step["head_angle"][1]),
                    "duration_ms": int(step.get("duration_ms", 500) or 500),
                },
                wait_ack_s=0.3,
            )
        if "speak" in step and step["speak"]:
            stream_spoken_reminder(
                link,
                str(step["speak"]),
                voice=voice,
                chime=bool(step.get("chime", False)),
                via_cloud=via_cloud,
            )
        if "wait_ms" in step:
            time.sleep(max(0.0, int(step["wait_ms"]) / 1000.0))


def build_status_payload(args: argparse.Namespace) -> dict[str, Any]:
    payload: dict[str, Any] = {
        "type": "agent_status",
        "agent": args.agent,
        "status": args.status,
        "ttl_ms": args.ttl_ms,
    }
    if args.task is not None:
        payload["task"] = args.task
    if args.progress is not None:
        payload["progress"] = max(0, min(100, args.progress))
    if args.tokens is not None:
        payload["tokens"] = args.tokens
    if args.tokens_in is not None:
        payload["tokens_in"] = args.tokens_in
    if args.tokens_out is not None:
        payload["tokens_out"] = args.tokens_out
    if args.tokens_limit is not None:
        payload["tokens_limit"] = args.tokens_limit
    if args.usage:
        payload["usage"] = args.usage
    if args.cost:
        payload["cost"] = args.cost
    if args.step:
        payload["step"] = args.step
    if args.elapsed:
        payload["elapsed"] = args.elapsed
    if args.detail:
        payload["detail"] = args.detail
    if args.notify:
        payload["notify"] = True
    return payload


def find_latest_codex_session(sessions_dir: Path) -> Path | None:
    if not sessions_dir.exists():
        return None
    candidates = list(sessions_dir.rglob("*.jsonl"))
    if not candidates:
        return None
    return max(candidates, key=lambda p: p.stat().st_mtime)


def parse_codex_session(path: Path) -> dict[str, Any]:
    tokens_in = 0
    tokens_out = 0
    tokens_total = 0
    cumulative_total = 0
    context_limit = 0
    last_task = "等待新指令..."
    status = "idle"
    tool_calls = 0
    last_event_ts = path.stat().st_mtime

    try:
        lines = path.read_text(encoding="utf-8", errors="ignore").splitlines()
    except OSError:
        lines = []

    for raw in lines[-400:]:
        if not raw.startswith("{"):
            continue
        try:
            ev = json.loads(raw)
        except json.JSONDecodeError:
            continue
        ev_type = ev.get("type", "")
        payload = ev.get("payload") if isinstance(ev.get("payload"), dict) else {}
        p_type = payload.get("type", "")

        if p_type == "token_count":
            info = payload.get("info") if isinstance(payload.get("info"), dict) else {}
            last_usage = info.get("last_token_usage")
            total_usage = info.get("total_token_usage")
            usage = last_usage if isinstance(last_usage, dict) else total_usage
            if isinstance(usage, dict):
                tokens_in = int(usage.get("input_tokens", tokens_in) or 0)
                tokens_out = int(usage.get("output_tokens", tokens_out) or 0)
                tokens_total = int(
                    usage.get("total_tokens", tokens_in + tokens_out) or (tokens_in + tokens_out)
                )
            if isinstance(total_usage, dict):
                cumulative_total = int(total_usage.get("total_tokens", cumulative_total) or 0)
            if info.get("model_context_window"):
                context_limit = int(info["model_context_window"])
        elif p_type == "user_message":
            msg = str(payload.get("message", "")).strip().replace("\n", " ")
            if msg:
                last_task = msg[:60]
            status = "running"
        elif p_type == "task_started":
            status = "running"
        elif p_type == "task_complete":
            status = "done"
        elif ev_type == "response_item" and payload.get("type") == "function_call":
            tool_calls += 1
            name = str(payload.get("name", ""))
            if name:
                last_task = f"执行工具: {name}"
            status = "running"

    age_s = time.time() - last_event_ts
    if status == "running" and age_s > 45:
        status = "idle"

    progress = -1
    if status == "done":
        progress = 100
    elif context_limit > 0 and tokens_total > 0:
        progress = max(1, min(100, int(tokens_total * 100 / context_limit)))

    result: dict[str, Any] = {
        "type": "agent_status",
        "agent": "Codex",
        "status": status,
        "task": last_task,
        "progress": progress,
        "tokens": tokens_total,
        "tokens_in": tokens_in,
        "tokens_out": tokens_out,
        "ttl_ms": 15000,
    }
    if context_limit > 0:
        result["tokens_limit"] = context_limit
    detail_parts = []
    if cumulative_total > 0:
        if cumulative_total >= 1_000_000:
            detail_parts.append(f"累计 {cumulative_total / 1_000_000:.1f}M")
        elif cumulative_total >= 1_000:
            detail_parts.append(f"累计 {cumulative_total / 1_000:.1f}K")
        else:
            detail_parts.append(f"累计 {cumulative_total}")
    if tool_calls > 0:
        detail_parts.append(f"工具 {tool_calls} 次")
    if detail_parts:
        result["detail"] = " · ".join(detail_parts)
    return result


def synthesize_ulaw_mac(text: str, voice: str = "Tingting", rate: int = 16000) -> bytes:
    """Synthesize speech into raw G.711 u-law bytes using macOS built-in `say`."""
    say_bin = shutil.which("say")
    if not say_bin:
        raise RuntimeError("`say` is only available on macOS")
    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tmp:
        wav_path = Path(tmp.name)
    try:
        cmd = [say_bin, "-o", str(wav_path), f"--data-format=ulaw@{rate}"]
        if voice:
            cmd.extend(["-v", voice])
        cmd.append(text)
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        raw = wav_path.read_bytes()
    finally:
        wav_path.unlink(missing_ok=True)

    if len(raw) < 12 or raw[:4] != b"RIFF" or raw[8:12] != b"WAVE":
        raise RuntimeError("Unexpected WAV output from `say`")
    pos = 12
    while pos + 8 <= len(raw):
        chunk_id = raw[pos : pos + 4]
        chunk_size = struct.unpack("<I", raw[pos + 4 : pos + 8])[0]
        pos += 8
        if chunk_id == b"data":
            return raw[pos : pos + chunk_size]
        pos += chunk_size + (chunk_size & 1)
    raise RuntimeError("No `data` chunk found in WAV output")


def stream_spoken_reminder(
    link: UsbJsonLink,
    text: str,
    *,
    voice: str = "Tingting",
    rate: int = 16000,
    chime: bool = True,
    via_cloud: bool = False,
) -> dict[str, Any] | None:
    if via_cloud:
        return link.send({"type": "agent_speak", "text": text}, wait_ack_s=1.0)

    if chime:
        link.send({"type": "agent_sound", "sound": "success"}, wait_ack_s=0.4)
        time.sleep(0.35)

    try:
        ulaw = synthesize_ulaw_mac(text, voice=voice, rate=rate)
    except Exception as exc:
        print(f"[speak] local TTS unavailable ({exc}), falling back to chime", file=sys.stderr)
        return link.send({"type": "agent_sound", "sound": "success"}, wait_ack_s=0.8)

    chunk_bytes = 480  # 30 ms @ 16 kHz -> 640 chars base64
    chunk_sec = chunk_bytes / float(rate)
    total_chunks = (len(ulaw) + chunk_bytes - 1) // chunk_bytes
    for idx in range(total_chunks):
        piece = ulaw[idx * chunk_bytes : (idx + 1) * chunk_bytes]
        payload = {
            "type": "agent_audio_chunk",
            "rate": rate,
            "data": base64.b64encode(piece).decode("ascii"),
        }
        link.send(payload, wait_ack_s=0.0)
        if idx >= 2:
            time.sleep(chunk_sec * 0.88)
    return link.send({"type": "agent_audio_end"}, wait_ack_s=1.0)



def handle_pc_lock_screen(_arg: str) -> tuple[bool, str]:
    """Lock macOS screen immediately using login.framework, falling back to pmset."""
    if sys.platform == "darwin":
        try:
            login_lib = ctypes.CDLL(
                "/System/Library/PrivateFrameworks/login.framework/Versions/Current/login"
            )
            login_lib.SACLockScreenImmediate()
            return True, "已锁定 Mac 屏幕"
        except Exception:
            pass
        try:
            subprocess.run(["pmset", "displaysleepnow"], check=True)
            return True, "已关闭并锁定 Mac 屏幕"
        except Exception as exc:
            return False, f"锁屏失败: {exc}"
    return False, f"当前系统 {sys.platform} 暂不支持锁屏动作"


def _run_osascript(script: str, timeout: float = 4.0) -> tuple[bool, str]:
    if sys.platform != "darwin":
        return False, "仅支持 macOS"
    try:
        proc = subprocess.run(
            ["osascript", "-e", script],
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        if proc.returncode != 0:
            return False, (proc.stderr or proc.stdout or "AppleScript 执行失败").strip()[:120]
        return True, proc.stdout.strip()
    except Exception as exc:
        return False, str(exc)[:120]


def handle_pc_media(cmd: str) -> tuple[bool, str]:
    # Try Music / Spotify / NetEase / QQMusic via AppleScript without Accessibility keystrokes.
    apple_cmds = {
        "play_pause": (
            'if application "Spotify" is running then\n'
            '  tell application "Spotify" to playpause\n'
            '  return "已切换 Spotify 播放状态"\n'
            'else if application "Music" is running then\n'
            '  tell application "Music" to playpause\n'
            '  return "已切换 Apple Music 播放状态"\n'
            'else\n'
            '  tell application "Music" to play\n'
            '  return "已开始播放音乐"\n'
            'end if'
        ),
        "next": (
            'if application "Spotify" is running then\n'
            '  tell application "Spotify" to next track\n'
            '  return "已切换到下一首"\n'
            'else\n'
            '  tell application "Music" to next track\n'
            '  return "已切换到下一首"\n'
            'end if'
        ),
        "prev": (
            'if application "Spotify" is running then\n'
            '  tell application "Spotify" to previous track\n'
            '  return "已切换到上一首"\n'
            'else\n'
            '  tell application "Music" to previous track\n'
            '  return "已切换到上一首"\n'
            'end if'
        ),
    }
    ok, out = _run_osascript(apple_cmds[cmd])
    return ok, (out or "媒体指令已执行")


def handle_pc_set_volume(arg: str) -> tuple[bool, str]:
    m = re.search(r"\d+", arg or "")
    if not m:
        return False, "请提供 0 到 100 的音量值"
    vol = max(0, min(100, int(m.group(0))))
    ok, out = _run_osascript(f"set volume output volume {vol}")
    return ok, (f"已将 Mac 音量设为 {vol}%" if ok else out)


def handle_pc_mute(muted: bool) -> tuple[bool, str]:
    flag = "true" if muted else "false"
    ok, out = _run_osascript(f"set volume output muted {flag}")
    return ok, (("已将 Mac 静音" if muted else "已取消 Mac 静音") if ok else out)


def handle_pc_codex_status(_arg: str) -> tuple[bool, str]:
    latest = find_latest_codex_session(Path.home() / ".codex" / "sessions")
    if latest is None:
        return True, "当前没有找到本机 Codex 会话记录"
    info = parse_codex_session(latest)
    st = info.get("status", "idle")
    task = info.get("task", "")
    tok = int(info.get("tokens", 0) or 0)
    lim = int(info.get("tokens_limit", 0) or 0)
    pct = f"，上下文占比 {int(tok * 100 / lim)}%" if lim > 0 and tok > 0 else ""
    detail = f"，{info['detail']}" if info.get("detail") else ""
    return True, f"Codex 当前状态为 {st}，任务是「{task}」{pct}{detail}"


def handle_pc_next_meeting(_arg: str) -> tuple[bool, str]:
    script = (
        'set nowDate to current date\n'
        'set endDate to nowDate + (12 * hours)\n'
        'set nextTitle to ""\n'
        'set nextStart to endDate\n'
        'tell application "Calendar"\n'
        '  repeat with c in calendars\n'
        '    try\n'
        '      set evs to (every event of c whose start date >= nowDate and start date <= endDate)\n'
        '      repeat with e in evs\n'
        '        if start date of e < nextStart then\n'
        '          set nextStart to start date of e\n'
        '          set nextTitle to summary of e\n'
        '        end if\n'
        '      end repeat\n'
        '    end try\n'
        '  end repeat\n'
        'end tell\n'
        'if nextTitle is "" then\n'
        '  return "未来 12 小时内没有日历会议"\n'
        'else\n'
        '  set minsLeft to round ((nextStart - nowDate) / 60)\n'
        '  return "下一场会议是「" & nextTitle & "」，大约 " & minsLeft & " 分钟后开始"\n'
        'end if'
    )
    return _run_osascript(script, timeout=6.0)


def handle_pc_quick_note(arg: str) -> tuple[bool, str]:
    text = (arg or "").strip()
    if not text:
        return False, "笔记内容不能为空"
    notes_path = Path.home() / "Desktop" / "DeskBot_Notes.md"
    ts = time.strftime("%Y-%m-%d %H:%M")
    with notes_path.open("a", encoding="utf-8") as fh:
        fh.write(f"- [{ts}] {text}\n")
    return True, f"已记入桌面笔记 DeskBot_Notes.md：{text[:40]}"


def handle_pc_dark_mode(arg: str) -> tuple[bool, str]:
    mode = (arg or "toggle").strip().lower()
    if mode in ("on", "dark", "true"):
        expr = "true"
    elif mode in ("off", "light", "false"):
        expr = "false"
    else:
        expr = "not dark mode"
    ok, out = _run_osascript(
        f'tell application "System Events" to tell appearance preferences to set dark mode to {expr}'
    )
    return ok, ("已切换 Mac 外观模式" if ok else out)


def handle_pc_run_shortcut(arg: str) -> tuple[bool, str]:
    name = (arg or "").strip()
    if not name or any(ch in name for ch in "\n\r;&|`$"):
        return False, "快捷指令名称不合法"
    shortcuts_bin = shutil.which("shortcuts")
    if not shortcuts_bin:
        return False, "当前系统未找到 shortcuts 命令"
    try:
        proc = subprocess.run([shortcuts_bin, "run", name], capture_output=True, text=True, timeout=10)
        if proc.returncode != 0:
            return False, (proc.stderr or "快捷指令运行失败").strip()[:120]
        return True, f"已运行快捷指令「{name}」"
    except Exception as exc:
        return False, str(exc)[:120]


PC_ACTIONS: dict[str, Any] = {
    "lock_screen": handle_pc_lock_screen,
    "media_play_pause": lambda _a: handle_pc_media("play_pause"),
    "media_next": lambda _a: handle_pc_media("next"),
    "media_prev": lambda _a: handle_pc_media("prev"),
    "set_volume": handle_pc_set_volume,
    "mute": lambda _a: handle_pc_mute(True),
    "unmute": lambda _a: handle_pc_mute(False),
    "codex_status": handle_pc_codex_status,
    "next_meeting": handle_pc_next_meeting,
    "quick_note": handle_pc_quick_note,
    "dark_mode": handle_pc_dark_mode,
    "run_shortcut": handle_pc_run_shortcut,
}


def build_time_sync_payload() -> dict[str, Any]:
    dt = datetime.datetime.now().astimezone()
    tz_off_min = int((dt.utcoffset() or datetime.timedelta()).total_seconds() // 60)
    return {
        "type": "dev_set_time",
        "timestamp_ms": int(time.time() * 1000),
        "timezone_offset": tz_off_min,
    }

