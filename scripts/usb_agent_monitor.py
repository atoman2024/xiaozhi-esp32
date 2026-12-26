#!/usr/bin/env python3
"""Thin CLI and Codex `notify` hook for DeskBot USB Host Bridge.

When `scripts/deskbot_console.py` is running (http://127.0.0.1:5088), `codex-notify`
forwards notifications over HTTP without opening `/dev/cu.usbmodem*` concurrently.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import urllib.request
from pathlib import Path
from typing import Any

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from deskbot_studio.host_utils import (  # noqa: E402
    UsbJsonLink,
    auto_detect_port,
    build_status_payload,
    find_latest_codex_session,
    find_usb_port,
    parse_codex_session,
    stream_spoken_reminder,
)


def _run_codex_notify_deskbot(
    port: str | None, raw_event: str, voice: str, via_cloud: bool
) -> None:
    task_summary = "任务已完成"
    try:
        ev = json.loads(raw_event) if raw_event else {}
    except json.JSONDecodeError:
        ev = {}
    if isinstance(ev, dict):
        ev_type = str(ev.get("type", ""))
        if ev_type and ev_type != "agent-turn-complete":
            return
        last_msg = str(ev.get("last-assistant-message", "") or "").strip().replace("\n", " ")
        if last_msg:
            task_summary = last_msg[:50]

    # Prefer the running DeskBot Studio console over direct serial access so two
    # processes never open /dev/cu.usbmodem* concurrently.
    try:
        with urllib.request.urlopen("http://127.0.0.1:5088/api/state", timeout=0.4) as resp:
            state_obj = json.loads(resp.read().decode("utf-8", errors="replace"))
        if isinstance(state_obj, dict) and state_obj.get("connected"):
            if not state_obj.get("codex_watch_enabled") and not state_obj.get("bridge_active"):
                req = urllib.request.Request(
                    "http://127.0.0.1:5088/api/speak",
                    data=json.dumps(
                        {"text": "Codex 任务已完成，可以回来验收了", "chime": True}
                    ).encode("utf-8"),
                    method="POST",
                    headers={"Content-Type": "application/json"},
                )
                urllib.request.urlopen(req, timeout=1.0).close()
            return
    except Exception:
        pass

    target_port = port or find_usb_port()
    if not target_port:
        return

    payload: dict[str, Any] = {
        "type": "agent_status",
        "agent": "Codex",
        "status": "done",
        "task": task_summary,
        "progress": 100,
        "ttl_ms": 30000,
        "notify": True,
    }
    latest = find_latest_codex_session(Path.home() / ".codex" / "sessions")
    if latest is not None:
        session_info = parse_codex_session(latest)
        for key in ("tokens", "tokens_in", "tokens_out", "tokens_limit", "detail"):
            if key in session_info and session_info[key]:
                payload[key] = session_info[key]

    try:
        with UsbJsonLink(target_port) as link:
            link.send(payload, wait_ack_s=0.6)
            stream_spoken_reminder(
                link,
                "Codex 任务已完成，可以回来验收了",
                voice=voice,
                chime=True,
                via_cloud=via_cloud,
            )
    except OSError:
        return


def cmd_codex_notify(
    port: str | None,
    raw_event: str,
    voice: str,
    via_cloud: bool,
    chain_cmd: list[str],
    foreground: bool,
) -> None:
    """Entry point for ~/.codex/config.toml `notify = [...]` hook."""
    if chain_cmd:
        chained = list(chain_cmd)
        if raw_event:
            chained.append(raw_event)
        try:
            subprocess.Popen(
                chained,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            )
        except OSError:
            pass

    if not foreground:
        cmd = [sys.executable, str(Path(__file__).resolve())]
        if port:
            cmd.extend(["--port", port])
        cmd.extend(["codex-notify", "--foreground", "--voice", voice])
        if via_cloud:
            cmd.append("--cloud")
        if raw_event:
            cmd.append(raw_event)
        try:
            subprocess.Popen(
                cmd,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            )
            return
        except OSError:
            pass

    _run_codex_notify_deskbot(port, raw_event, voice=voice, via_cloud=via_cloud)


def main() -> None:
    parser = argparse.ArgumentParser(description="DeskBot USB Host Bridge CLI & Codex notify hook")
    parser.add_argument("--port", help="Serial port (auto-detected if omitted)")
    sub = parser.add_subparsers(dest="cmd", required=True)

    sub.add_parser("ping", help="Send agent_ping and print device ACK")
    sub.add_parser("clear", help="Clear Agent HUD on screen")

    p_push = sub.add_parser("push", help="Push one Agent status update")
    p_push.add_argument("--agent", default="Codex")
    p_push.add_argument("--status", default="running")
    p_push.add_argument("--task", default="")
    p_push.add_argument("--progress", type=int, default=-1)
    p_push.add_argument("--tokens", type=int, default=-1)
    p_push.add_argument("--tokens-in", type=int, default=-1)
    p_push.add_argument("--tokens-out", type=int, default=-1)
    p_push.add_argument("--tokens-limit", type=int, default=-1)
    p_push.add_argument("--usage", default="")
    p_push.add_argument("--cost", default="")
    p_push.add_argument("--step", default="")
    p_push.add_argument("--elapsed", default="")
    p_push.add_argument("--detail", default="")
    p_push.add_argument("--ttl-ms", type=int, default=60000)
    p_push.add_argument("--notify", action="store_true")

    p_cn = sub.add_parser("codex-notify", help="Codex config.toml notify hook")
    p_cn.add_argument("--voice", default="Tingting")
    p_cn.add_argument("--cloud", action="store_true")
    p_cn.add_argument("--foreground", action="store_true")
    p_cn.add_argument("--chain", nargs=argparse.REMAINDER, default=[])
    p_cn.add_argument("event", nargs="?", default="")

    args = parser.parse_args()
    if args.cmd == "codex-notify":
        chain = list(args.chain)
        raw_event = args.event
        if not raw_event and chain and chain[-1].lstrip().startswith("{"):
            raw_event = chain.pop()
        cmd_codex_notify(
            args.port,
            raw_event,
            voice=args.voice,
            via_cloud=args.cloud,
            chain_cmd=chain,
            foreground=args.foreground,
        )
        return

    port = args.port or auto_detect_port()
    with UsbJsonLink(port) as link:
        if args.cmd == "ping":
            print(json.dumps(link.send({"type": "agent_ping"}, wait_ack_s=1.0), ensure_ascii=False))
        elif args.cmd == "clear":
            print(json.dumps(link.send({"type": "agent_clear"}, wait_ack_s=1.0), ensure_ascii=False))
        elif args.cmd == "push":
            payload = build_status_payload(args)
            print(json.dumps(link.send(payload, wait_ack_s=1.0), ensure_ascii=False))


if __name__ == "__main__":
    main()
