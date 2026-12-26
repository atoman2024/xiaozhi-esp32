"""Zero-dependency TLS WebSocket client and XiaoZhi cloud voice bridge."""

from __future__ import annotations

import base64
import collections
import hashlib
import json
import os
import socket
import ssl
import struct
import threading
import time
import urllib.parse
import urllib.request
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:
    from .hub import DeskbotHub

class SimpleTlsWebSocket:
    """Zero-dependency RFC 6455 WebSocket client over stdlib socket + ssl."""

    def __init__(self, url: str, headers: dict[str, str], timeout_s: float = 10.0) -> None:
        self.url = url
        self.headers = headers
        self.timeout_s = timeout_s
        self._sock: socket.socket | None = None
        self._buf = bytearray()
        self._send_lock = threading.Lock()
        self._closed = False

    def connect(self) -> None:
        parsed = urllib.parse.urlparse(self.url)
        use_tls = parsed.scheme == "wss"
        host = parsed.hostname or ""
        port = parsed.port or (443 if use_tls else 80)
        path = parsed.path or "/"
        if parsed.query:
            path = f"{path}?{parsed.query}"

        raw_sock = socket.create_connection((host, port), timeout=self.timeout_s)
        raw_sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        if use_tls:
            ctx = ssl.create_default_context()
            sock: socket.socket = ctx.wrap_socket(raw_sock, server_hostname=host)
        else:
            sock = raw_sock
        self._sock = sock

        ws_key = base64.b64encode(os.urandom(16)).decode("ascii")
        host_hdr = host if port in (80, 443) else f"{host}:{port}"
        lines = [
            f"GET {path} HTTP/1.1",
            f"Host: {host_hdr}",
            "Upgrade: websocket",
            "Connection: Upgrade",
            f"Sec-WebSocket-Key: {ws_key}",
            "Sec-WebSocket-Version: 13",
        ]
        for k, v in self.headers.items():
            if v:
                lines.append(f"{k}: {v}")
        req = ("\r\n".join(lines) + "\r\n\r\n").encode("utf-8")
        sock.sendall(req)

        while b"\r\n\r\n" not in self._buf:
            chunk = sock.recv(4096)
            if not chunk:
                raise ConnectionError("WebSocket handshake EOF")
            self._buf.extend(chunk)
            if len(self._buf) > 65536:
                raise ConnectionError("WebSocket handshake header too large")

        hdr_end = self._buf.index(b"\r\n\r\n")
        hdr_text = self._buf[:hdr_end].decode("utf-8", errors="replace")
        del self._buf[: hdr_end + 4]
        status_line = hdr_text.splitlines()[0] if hdr_text else ""
        if " 101 " not in status_line:
            raise ConnectionError(f"WebSocket upgrade rejected: {status_line}")

        expected_accept = base64.b64encode(
            hashlib.sha1((ws_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode("ascii")).digest()
        ).decode("ascii")
        if expected_accept not in hdr_text:
            raise ConnectionError("WebSocket Sec-WebSocket-Accept mismatch")

        sock.settimeout(30.0)

    def _read_exact(self, n: int) -> bytes:
        assert self._sock is not None
        while len(self._buf) < n:
            chunk = self._sock.recv(max(4096, n - len(self._buf)))
            if not chunk:
                raise EOFError("WebSocket closed")
            self._buf.extend(chunk)
        out = bytes(self._buf[:n])
        del self._buf[:n]
        return out

    def _send_frame(self, opcode: int, payload: bytes) -> None:
        if self._closed or self._sock is None:
            return
        length = len(payload)
        mask = os.urandom(4)
        header = bytearray([0x80 | (opcode & 0x0F)])
        if length < 126:
            header.append(0x80 | length)
        elif length < 65536:
            header.append(0x80 | 126)
            header.extend(struct.pack("!H", length))
        else:
            header.append(0x80 | 127)
            header.extend(struct.pack("!Q", length))
        header.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        with self._send_lock:
            if not self._closed and self._sock is not None:
                self._sock.sendall(bytes(header) + masked)

    def send_text(self, text: str) -> None:
        self._send_frame(0x1, text.encode("utf-8"))

    def send_binary(self, data: bytes) -> None:
        self._send_frame(0x2, data)

    def recv_message(self) -> tuple[int, bytes] | None:
        fragments: list[bytes] = []
        msg_opcode = 0
        while not self._closed:
            hdr = self._read_exact(2)
            fin = (hdr[0] & 0x80) != 0
            opcode = hdr[0] & 0x0F
            masked = (hdr[1] & 0x80) != 0
            length = hdr[1] & 0x7F
            if length == 126:
                length = struct.unpack("!H", self._read_exact(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", self._read_exact(8))[0]
            mask = self._read_exact(4) if masked else b""
            payload = self._read_exact(length) if length else b""
            if masked:
                payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))

            if opcode == 0x8:  # Close
                return None
            if opcode == 0x9:  # Ping -> Pong
                self._send_frame(0xA, payload)
                continue
            if opcode == 0xA:  # Pong
                continue

            if opcode != 0x0:
                msg_opcode = opcode
                fragments = [payload]
            else:
                fragments.append(payload)
            if fin:
                return (msg_opcode, b"".join(fragments))
        return None

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        sock = self._sock
        self._sock = None
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except Exception:
                pass
            try:
                sock.close()
            except Exception:
                pass


class CloudVoiceBridge:
    """Forwards DeskBot USB voice/protocol sessions to XiaoZhi cloud WebSocket
    while capturing real-time conversation history and protocol-level wire frames."""

    def __init__(self, hub: DeskbotHub) -> None:
        self.hub = hub
        self._lock = threading.Lock()
        self._ws: SimpleTlsWebSocket | None = None
        self._gen = 0
        self._active = False
        self._ota_cache: dict[str, tuple[float, str, str]] = {}

        self._tlock = threading.Lock()
        self._seq = 0
        self.chat_messages: collections.deque[dict[str, Any]] = collections.deque(maxlen=200)
        self.proto_frames: collections.deque[dict[str, Any]] = collections.deque(maxlen=350)
        self._ws_url: str = ""
        self._session_id: str = ""
        self._last_emotion: str = ""
        self._current_turn_msg: dict[str, Any] | None = None
        self._tx_audio_frames = 0
        self._tx_audio_bytes = 0
        self._rx_audio_frames = 0
        self._rx_audio_bytes = 0
        self._connected_since: float = 0.0

    @property
    def active(self) -> bool:
        return self._active

    @staticmethod
    def _ts_ms() -> str:
        t = time.time()
        lt = time.localtime(t)
        return f"{time.strftime('%H:%M:%S', lt)}.{int((t % 1) * 1000):03d}"

    def _next_seq(self) -> int:
        self._seq += 1
        return self._seq

    def _record_chat(self, role: str, text: str, emotion: str = "", meta: str = "") -> None:
        if not text:
            return
        with self._tlock:
            if role != "assistant" and self._current_turn_msg is not None:
                self._current_turn_msg["streaming"] = False
                self._current_turn_msg["rev"] = self._next_seq()
                self._current_turn_msg = None
            seq = self._next_seq()
            self.chat_messages.append(
                {
                    "seq": seq,
                    "rev": seq,
                    "ts": time.strftime("%H:%M:%S"),
                    "role": role,
                    "text": text,
                    "emotion": emotion,
                    "meta": meta,
                    "streaming": False,
                }
            )

    def _append_assistant_chunk(self, text: str, emotion: str = "") -> None:
        chunk = text.strip()
        if not chunk:
            return
        with self._tlock:
            if self._current_turn_msg is None:
                seq = self._next_seq()
                msg = {
                    "seq": seq,
                    "rev": seq,
                    "ts": time.strftime("%H:%M:%S"),
                    "role": "assistant",
                    "text": chunk,
                    "emotion": emotion,
                    "meta": "云端回复 TTS",
                    "streaming": True,
                }
                self.chat_messages.append(msg)
                self._current_turn_msg = msg
                return
            prev = str(self._current_turn_msg.get("text", ""))
            sep = " " if (prev and prev[-1].isascii() and prev[-1].isalnum() and chunk[0].isascii() and chunk[0].isalnum()) else ""
            self._current_turn_msg["text"] = prev + sep + chunk
            if emotion:
                self._current_turn_msg["emotion"] = emotion
            self._current_turn_msg["streaming"] = True
            self._current_turn_msg["rev"] = self._next_seq()

    def _finish_assistant_turn(self) -> None:
        with self._tlock:
            if self._current_turn_msg is not None:
                self._current_turn_msg["streaming"] = False
                self._current_turn_msg["rev"] = self._next_seq()
                self._current_turn_msg = None

    def _record_proto(
        self,
        direction: str,
        channel: str,
        ptype: str,
        summary: str,
        payload: Any = None,
        size: int = 0,
    ) -> None:
        with self._tlock:
            self.proto_frames.append(
                {
                    "seq": self._next_seq(),
                    "ts": self._ts_ms(),
                    "dir": direction,
                    "channel": channel,
                    "ptype": ptype,
                    "summary": summary,
                    "size": size,
                    "payload": payload,
                }
            )

    def _record_opus(self, direction: str, nbytes: int) -> None:
        now = time.time()
        with self._tlock:
            if direction == "tx":
                self._tx_audio_frames += 1
                self._tx_audio_bytes += nbytes
            else:
                self._rx_audio_frames += 1
                self._rx_audio_bytes += nbytes

            # Coalesce full-duplex TX/RX Opus bursts across up to the latest 2 trailing Opus rows
            # so simultaneous AEC mic+speaker frames stay readable without burying JSON signals.
            for idx in range(len(self.proto_frames) - 1, max(-1, len(self.proto_frames) - 3), -1):
                last = self.proto_frames[idx]
                if last.get("ptype") != "opus":
                    break
                if (
                    last.get("dir") == direction
                    and now - float(last.get("_epoch", 0)) < 1.8
                ):
                    frames = int(last.get("_frames", 1)) + 1
                    total_b = int(last.get("size", 0)) + nbytes
                    last["_frames"] = frames
                    last["_epoch"] = now
                    last["size"] = total_b
                    last["ts"] = self._ts_ms()
                    arrow = "设备→云端" if direction == "tx" else "云端→设备"
                    last["summary"] = f"Opus 语音流 ({arrow}) · {frames} 帧 · {frames * 0.06:.2f}s"
                    last["payload"] = {
                        "direction": arrow,
                        "codec": "opus",
                        "frame_duration_ms": 60,
                        "frames_in_burst": frames,
                        "burst_bytes": total_b,
                        "session_tx_frames": self._tx_audio_frames,
                        "session_rx_frames": self._rx_audio_frames,
                    }
                    return

            arrow = "设备→云端" if direction == "tx" else "云端→设备"
            self.proto_frames.append(
                {
                    "seq": self._next_seq(),
                    "ts": self._ts_ms(),
                    "dir": direction,
                    "channel": "opus",
                    "ptype": "opus",
                    "summary": f"Opus 语音流 ({arrow}) · 1 帧 · 0.06s",
                    "size": nbytes,
                    "_frames": 1,
                    "_epoch": now,
                    "payload": {
                        "direction": arrow,
                        "codec": "opus",
                        "frame_duration_ms": 60,
                        "frames_in_burst": 1,
                        "burst_bytes": nbytes,
                    },
                }
            )

    @staticmethod
    def _summarize_json(direction: str, obj: dict[str, Any]) -> tuple[str, str]:
        mtype = str(obj.get("type", "json"))
        if mtype == "hello":
            ap = obj.get("audio_params") or {}
            sid = obj.get("session_id", "")
            sr = ap.get("sample_rate", "")
            fd = ap.get("frame_duration", "")
            extra = f"session={sid}" if sid else f"ver={obj.get('version', 1)}"
            return "hello", f"握手 {extra} · opus {sr}Hz/{fd}ms"
        if mtype == "listen":
            st = obj.get("state", "")
            mode = obj.get("mode", "")
            txt = obj.get("text", "")
            return "listen", f"state={st}" + (f" mode={mode}" if mode else "") + (f" text={txt}" if txt else "")
        if mtype == "stt":
            return "stt", f"识别: {obj.get('text', '')}"
        if mtype == "llm":
            emo = obj.get("emotion", "")
            txt = obj.get("text", "")
            return "llm", f"情绪={emo}" + (f" {txt}" if txt else "")
        if mtype == "tts":
            st = obj.get("state", "")
            txt = obj.get("text", "")
            return "tts", f"state={st}" + (f" · {txt}" if txt else "")
        if mtype == "abort":
            return "abort", f"打断播报 reason={obj.get('reason', '')}"
        if mtype == "mcp":
            pl = obj.get("payload") or {}
            if isinstance(pl, dict):
                method = pl.get("method")
                if method == "tools/call":
                    params = pl.get("params") or {}
                    return "mcp", f"调用工具 {params.get('name', '?')}({json.dumps(params.get('arguments', {}), ensure_ascii=False)[:60]})"
                if method:
                    return "mcp", f"JSON-RPC {method} (id={pl.get('id', '')})"
                if "result" in pl:
                    return "mcp", f"工具返回 ok (id={pl.get('id', '')})"
                if "error" in pl:
                    return "mcp", f"工具错误 (id={pl.get('id', '')}): {pl.get('error')}"
            return "mcp", "MCP 消息"
        return mtype, json.dumps(obj, ensure_ascii=False)[:90]

    def snapshot_stream(self) -> dict[str, Any]:
        with self._tlock:
            frames = [
                {k: v for k, v in f.items() if not k.startswith("_")}
                for f in self.proto_frames
            ]
            return {
                "stats": {
                    "active": self._active,
                    "ws_url": self._ws_url,
                    "session_id": self._session_id,
                    "tx_audio_frames": self._tx_audio_frames,
                    "tx_audio_bytes": self._tx_audio_bytes,
                    "rx_audio_frames": self._rx_audio_frames,
                    "rx_audio_bytes": self._rx_audio_bytes,
                    "last_seq": self._seq,
                },
                "chat_messages": list(self.chat_messages),
                "proto_frames": frames,
            }

    def clear_stream(self) -> None:
        with self._tlock:
            self.chat_messages.clear()
            self.proto_frames.clear()
            self._current_turn_msg = None
            self._tx_audio_frames = 0
            self._tx_audio_bytes = 0
            self._rx_audio_frames = 0
            self._rx_audio_bytes = 0

    def _resolve_endpoint(
        self, ota_url: str, device_id: str, client_id: str, user_agent: str, fallback_url: str, fallback_token: str
    ) -> tuple[str, str]:
        now = time.time()
        cached = self._ota_cache.get(device_id)
        if cached and now - cached[0] < 600 and cached[1]:
            self._record_proto("sys", "ota", "ota", f"命中 OTA 缓存 → {cached[1]}", {"url": cached[1], "cached": True})
            return cached[1], cached[2]

        url = fallback_url
        token = fallback_token
        if ota_url:
            t0 = time.time()
            try:
                body = json.dumps(
                    {"application": {"version": "2.6.0"}, "board": {"type": "deskbot-v2"}}
                ).encode("utf-8")
                req = urllib.request.Request(
                    ota_url,
                    data=body,
                    method="POST",
                    headers={
                        "Device-Id": device_id,
                        "Client-Id": client_id,
                        "User-Agent": user_agent or "deskbot-v2/2.6.0",
                        "Content-Type": "application/json",
                        "Accept-Language": "zh-CN",
                    },
                )
                with urllib.request.urlopen(req, timeout=6.0) as resp:
                    info = json.loads(resp.read().decode("utf-8", errors="replace"))
                rtt_ms = int((time.time() - t0) * 1000)
                ws_cfg = info.get("websocket") or {}
                if ws_cfg.get("url"):
                    url = str(ws_cfg["url"])
                    token = str(ws_cfg.get("token", ""))
                    self._ota_cache[device_id] = (now, url, token)
                    redacted = dict(info)
                    if "websocket" in redacted and isinstance(redacted["websocket"], dict):
                        redacted["websocket"] = {**redacted["websocket"], "token": "***"}
                    if "mqtt" in redacted and isinstance(redacted["mqtt"], dict):
                        redacted["mqtt"] = {**redacted["mqtt"], "password": "***"}
                    self._record_proto("sys", "ota", "ota", f"OTA 发现成功 ({rtt_ms}ms) → {url}", redacted)
            except Exception as exc:
                self.hub.log(f"USB 云端代理 OTA 获取失败({exc})，尝试使用本地配置")
                self._record_proto("err", "ota", "ota", f"OTA 请求失败: {exc}", {"ota_url": ota_url, "error": str(exc)})

        if not url:
            url = "wss://api.tenclass.net/xiaozhi/v1/"
        return url, token

    def open_session(self, req: dict[str, Any]) -> None:
        self.close_session(notify_device=False)
        with self._lock:
            self._gen += 1
            gen = self._gen
        threading.Thread(target=self._run_session, args=(gen, req), daemon=True).start()

    def _run_session(self, gen: int, req: dict[str, Any]) -> None:
        ota_url = str(req.get("ota_url", "")).strip()
        device_id = str(req.get("device_id", "")).strip()
        client_id = str(req.get("client_id", "")).strip()
        user_agent = str(req.get("user_agent", "deskbot-v2/2.6.0")).strip()
        ws_url_in = str(req.get("ws_url", "")).strip()
        ws_token_in = str(req.get("ws_token", "")).strip()
        ws_ver = int(req.get("ws_version", 1) or 1)
        hello = req.get("hello") or {}

        with self._tlock:
            self._tx_audio_frames = 0
            self._tx_audio_bytes = 0
            self._rx_audio_frames = 0
            self._rx_audio_bytes = 0
            self._session_id = ""
            self._last_emotion = ""

        ws_url, ws_token = self._resolve_endpoint(
            ota_url, device_id, client_id, user_agent, ws_url_in, ws_token_in
        )
        headers: dict[str, str] = {
            "Protocol-Version": str(ws_ver),
            "Device-Id": device_id,
            "Client-Id": client_id,
        }
        if ws_token:
            headers["Authorization"] = ws_token if " " in ws_token else f"Bearer {ws_token}"

        ws = SimpleTlsWebSocket(ws_url, headers=headers, timeout_s=8.0)
        reason = "closed"
        try:
            self.hub.log(f"USB 语音代理连接云端: {ws_url}")
            t0 = time.time()
            ws.connect()
            conn_ms = int((time.time() - t0) * 1000)
            with self._lock:
                if gen != self._gen:
                    ws.close()
                    return
                self._ws = ws
                self._active = True
            with self._tlock:
                self._ws_url = ws_url
                self._connected_since = time.time()
            self._record_proto("sys", "ws", "ws_open", f"TLS WebSocket 已建连 ({conn_ms}ms) · {ws_url}", {"url": ws_url, "device_id": device_id, "protocol_version": ws_ver})
            self._record_chat("system", f"已通过 USB 代理接入小智云端 ({conn_ms}ms)")

            hello_raw = json.dumps(hello, ensure_ascii=False, separators=(",", ":"))
            ws.send_text(hello_raw)
            ptype, summary = self._summarize_json("tx", hello if isinstance(hello, dict) else {})
            self._record_proto("tx", "json", ptype, summary, hello, len(hello_raw.encode("utf-8")))

            while True:
                msg = ws.recv_message()
                if msg is None:
                    break
                opcode, payload = msg
                if opcode == 0x1:
                    try:
                        parsed = json.loads(payload.decode("utf-8", errors="replace"))
                    except json.JSONDecodeError:
                        continue
                    parsed.pop("text_glyphs", None)
                    ptype, summary = self._summarize_json("rx", parsed)
                    self._record_proto("rx", "json", ptype, summary, parsed, len(payload))

                    mtype = parsed.get("type")
                    if mtype == "hello" and parsed.get("session_id"):
                        with self._tlock:
                            self._session_id = str(parsed["session_id"])
                    elif mtype == "stt" and parsed.get("text"):
                        self.hub.log(f"语音识别 >> {parsed['text']}")
                        self._record_chat("user", str(parsed["text"]), meta="语音识别 STT")
                    elif mtype == "llm":
                        emo = str(parsed.get("emotion", "")).strip()
                        if emo:
                            with self._tlock:
                                self._last_emotion = emo
                                if self._current_turn_msg is not None:
                                    self._current_turn_msg["emotion"] = emo
                                    self._current_turn_msg["rev"] = self._next_seq()
                    elif mtype == "tts":
                        st = parsed.get("state")
                        if st == "start":
                            self._finish_assistant_turn()
                            self.hub.log("云端 TTS: start")
                        elif st == "sentence_start" and parsed.get("text"):
                            self.hub.log(f"小歪回复 << {parsed['text']}")
                            with self._tlock:
                                emo = self._last_emotion
                            self._append_assistant_chunk(str(parsed["text"]), emotion=emo)
                        elif st == "stop":
                            self._finish_assistant_turn()
                            self.hub.log("云端 TTS: stop")
                    elif mtype == "mcp":
                        pl = parsed.get("payload") or {}
                        if isinstance(pl, dict) and pl.get("method") == "tools/call":
                            params = pl.get("params") or {}
                            tname = params.get("name", "unknown")
                            targs = json.dumps(params.get("arguments", {}), ensure_ascii=False)
                            self._record_chat("tool", f"模型调用工具: {tname}({targs})", meta="MCP Tool Call")

                    if mtype == "tts" and parsed.get("state") == "stop":
                        time.sleep(0.02)
                    self.hub._write_json({"type": "bridge_rx_json", "p": parsed})
                elif opcode == 0x2:
                    self._record_opus("rx", len(payload))
                    self.hub._write_json(
                        {"type": "bridge_rx_audio", "d": base64.b64encode(payload).decode("ascii")}
                    )
                    time.sleep(0.018)
        except Exception as exc:
            if not ws._closed:
                reason = str(exc)
                self.hub.log(f"USB 语音代理连接断开: {reason}")
                self._record_proto("err", "ws", "ws_err", f"连接异常: {reason}", {"reason": reason})
        finally:
            ws.close()
            notify = False
            with self._lock:
                if gen == self._gen:
                    self._ws = None
                    self._active = False
                    notify = True
            if notify:
                self._finish_assistant_turn()
                self._record_proto("sys", "ws", "ws_close", f"会话已结束 ({reason})", {"reason": reason})
                self._record_chat("system", f"会话结束 ({reason})")
                self.hub._write_json({"type": "bridge_closed", "reason": reason[:120]})

    def send_audio_b64(self, b64_data: str) -> None:
        ws = self._ws
        if ws is None or not b64_data:
            return
        try:
            raw = base64.b64decode(b64_data)
            ws.send_binary(raw)
            self._record_opus("tx", len(raw))
        except Exception as exc:
            self.hub.log(f"USB 代理上行语音失败: {exc}")
            self.close_session(notify_device=True, reason=str(exc))

    def send_json(self, payload: Any) -> None:
        ws = self._ws
        if ws is None or not isinstance(payload, dict):
            return
        try:
            raw = json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
            ws.send_text(raw)
            ptype, summary = self._summarize_json("tx", payload)
            self._record_proto("tx", "json", ptype, summary, payload, len(raw.encode("utf-8")))
            if payload.get("type") == "mcp":
                pl = payload.get("payload") or {}
                if isinstance(pl, dict) and ("result" in pl or "error" in pl) and pl.get("id") is not None:
                    res = pl.get("result") or pl.get("error")
                    if isinstance(res, dict) and "content" in res:
                        txt_parts = [str(c.get("text", "")) for c in (res.get("content") or []) if isinstance(c, dict)]
                        txt = " ".join(p for p in txt_parts if p).strip()
                        if txt:
                            self._record_chat("tool", f"设备返回结果: {txt[:180]}", meta="MCP Result")
        except Exception as exc:
            self.hub.log(f"USB 代理上行信令失败: {exc}")
            self.close_session(notify_device=True, reason=str(exc))

    def close_session(self, *, notify_device: bool = False, reason: str = "closed") -> None:
        with self._lock:
            self._gen += 1
            ws = self._ws
            self._ws = None
            was_active = self._active
            self._active = False
        if ws is not None:
            ws.close()
        if was_active and not notify_device and reason == "device_closed":
            self._record_proto("sys", "ws", "ws_close", "设备主动结束会话", {"reason": reason})
            self._record_chat("system", "会话已结束")
        if notify_device and was_active:
            self._record_proto("sys", "ws", "ws_close", f"主动断开会话 ({reason})", {"reason": reason})
            self._record_chat("system", f"会话已断开 ({reason})")
            self.hub._write_json({"type": "bridge_closed", "reason": reason[:120]})


