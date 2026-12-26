#!/usr/bin/env python3
"""Entry point for DeskBot Studio local Web Console and USB Host Bridge.

Usage:
  python3 scripts/deskbot_console.py
  # Open http://127.0.0.1:5088 in your browser
"""

from __future__ import annotations

import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from deskbot_studio.cloud_bridge import CloudVoiceBridge, SimpleTlsWebSocket  # noqa: E402, F401
from deskbot_studio.hub import EMOTIONS, HEAD_PRESETS, DeskbotHub, read_mac_stats  # noqa: E402, F401
from deskbot_studio.serial_console import (  # noqa: E402, F401
    BULK_RX_TYPES,
    BULK_TX_TYPES,
    SERIAL_EOL_MAP,
    SERIAL_SHORTCUT_HELP,
    SerialConsoleBuffer,
    parse_esp_log_line,
    resolve_serial_shortcut,
)
from deskbot_studio.server import main, make_handler  # noqa: E402, F401

if __name__ == "__main__":
    main()
