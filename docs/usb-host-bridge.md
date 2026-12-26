# USB Host Bridge

USB Host Bridge is an optional feature (`CONFIG_USE_USB_HOST_BRIDGE`, default `n`) for targets with native USB Serial/JTAG (`SOC_USB_SERIAL_JTAG_SUPPORTED`). It lets a USB-connected host computer forward cloud voice sessions, sync wall-clock time, control board peripherals, and execute allowlisted reverse-MCP actions while optionally keeping the device Wi-Fi radio powered off to reduce current draw and heat.

## Kconfig Options

| Option | Default | Description |
| :--- | :--- | :--- |
| `CONFIG_USE_USB_HOST_BRIDGE` | `n` | Enable the USB Serial/JTAG JSON bridge and `UsbBridgeProtocol`. |
| `CONFIG_USB_HOST_BRIDGE_PREFER_OVER_WIFI` | `n` | When a PC USB host is detected at boot, send `bridge_probe` and wait up to 3 seconds for `bridge_hello` before starting Wi-Fi. Automatically falls back to Wi-Fi if no host bridge replies. |
| `CONFIG_USB_HOST_BRIDGE_AGENT_HUD` | `n` | Optional EmoteDisplay overlay for host-pushed agent status cards (`depends on USE_USB_HOST_BRIDGE && USE_EMOTE_MESSAGE_STYLE`). |

## Line Protocol Overview

Frames are newline-delimited JSON objects prefixed with `@@DB1 ` (`@@DB1 {...}\n`) exchanged over USB Serial/JTAG so protocol frames remain cleanly separated from interleaved `ESP_LOG` lines:

- **Handshake & Time Sync**
  - Device → Host: `@@DB1 {"type":"bridge_probe"}`, `@@DB1 {"type":"dev_time_req"}`
  - Host → Device: `@@DB1 {"type":"bridge_hello"}`, `@@DB1 {"type":"dev_set_time","timestamp_ms":...,"timezone_offset":480}`
- **Cloud Voice Tunnel (`UsbBridgeProtocol`)**
  - Device → Host: `bridge_open`, `bridge_tx_json` (`p`), `bridge_tx_audio` (`d` base64 Opus), `bridge_close`
  - Host → Device: `bridge_rx_json` (`p`), `bridge_rx_audio` (`d` base64 Opus), `bridge_closed`
- **HTTP Proxy (`UsbProxyHttp` / `UsbProxyNetwork`)**
  - Device → Host: `http_req_begin`, `http_req_chunk`, `http_req_end`, `http_req_cancel`
  - Host → Device: `http_res_begin`, `http_res_chunk`, `http_res_end`
- **Device Control & Media**
  - Host → Device: `dev_info`, `dev_wifi_power`, `dev_wifi_config`, `dev_set_volume`, `dev_emotion`, `dev_head`, `dev_cam_snap`, `dev_image_begin`/`chunk`/`end`/`clear`, `agent_sound`, `agent_audio_chunk`, `agent_speak`
  - Device → Host: `dev_info_res`, `dev_head_res`, `cam_begin`/`chunk`/`end`, `agent_ack`
- **Reverse MCP (`self.pc.run_action`)**
  - Device → Host: `@@DB1 {"type":"mcp_req","id":1,"action":"lock_screen","arg":""}`
  - Host → Device: `@@DB1 {"type":"mcp_res","id":1,"ok":true,"result":"..."}`

## Host Integration Notes

- Open the ESP32-S3 USB Serial/JTAG TTY without toggling DTR/RTS (clear `HUPCL` on POSIX) so attaching a host bridge does not reset the MCU.
- Send and parse newline-delimited frames prefixed with `@@DB1 `, replying `@@DB1 {"type":"bridge_hello"}` on connect or upon receiving `@@DB1 {"type":"bridge_probe"}`.
