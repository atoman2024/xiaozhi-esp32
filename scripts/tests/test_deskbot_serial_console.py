import sys
import base64
import json
import threading
import unittest
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parents[1]
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import deskbot_console as dc  # noqa: E402


class _FakeLink:
    def __init__(self) -> None:
        self.writes: list[bytes] = []
        self.closed = False

    def _write(self, data: bytes) -> None:
        self.writes.append(data)

    def close(self) -> None:
        self.closed = True


class DeskbotSerialConsoleTest(unittest.TestCase):
    def test_parse_esp_log_line_strips_ansi_and_extracts_fields(self) -> None:
        raw = "\x1b[0;32mI (123456) UsbAgentMonitor: USB time synced: 2026-12-26\x1b[0m\r"
        parsed = dc.parse_esp_log_line(raw)
        self.assertEqual(parsed["level"], "I")
        self.assertEqual(parsed["mcu_ms"], 123456)
        self.assertEqual(parsed["tag"], "UsbAgentMonitor")
        self.assertEqual(parsed["msg"], "USB time synced: 2026-12-26")
        self.assertNotIn("\x1b", parsed["text"])

    def test_parse_esp_log_line_detects_panic_as_error(self) -> None:
        parsed = dc.parse_esp_log_line("Guru Meditation Error: Core 0 panic'ed (LoadProhibited)")
        self.assertEqual(parsed["level"], "E")

    def test_resolve_serial_shortcut(self) -> None:
        self.assertEqual(dc.resolve_serial_shortcut("/ping")["payload"], {"type": "agent_ping"})
        self.assertEqual(
            dc.resolve_serial_shortcut("/head 110 92 350")["payload"],
            {"type": "dev_head", "cmd": "set_angle", "x": 110, "y": 92, "duration_ms": 350},
        )
        self.assertEqual(
            dc.resolve_serial_shortcut("/head nod_head")["payload"],
            {"type": "dev_head", "cmd": "play_action", "action": "nod_head"},
        )
        self.assertEqual(
            dc.resolve_serial_shortcut("/vol 150")["payload"],
            {"type": "dev_set_volume", "volume": 100},
        )
        self.assertEqual(
            dc.resolve_serial_shortcut("/wifi off")["payload"],
            {"type": "dev_wifi_power", "enabled": False},
        )
        self.assertEqual(
            dc.resolve_serial_shortcut("/say Jarvis 你好")["payload"],
            {"type": "agent_speak", "text": "Jarvis 你好"},
        )
        self.assertEqual(dc.resolve_serial_shortcut("/unknown")["action"], "error")

    def test_serial_buffer_incremental_truncation_and_clear(self) -> None:
        buf = dc.SerialConsoleBuffer(maxlen=4)
        e1 = buf.record_log("I (10) App: one")
        e2 = buf.record_log("W (20) App: two")
        e3 = buf.record_log("E (30) App: three")
        assert e1 and e2 and e3
        snap = buf.snapshot(after_seq=e1["seq"])
        self.assertEqual([e["seq"] for e in snap["entries"]], [e2["seq"], e3["seq"]])
        self.assertFalse(snap["truncated"])
        self.assertEqual(snap["stats"]["error_count"], 1)
        self.assertEqual(snap["stats"]["warn_count"], 1)

        # Overflow maxlen=4 so seq 1..2 are evicted.
        buf.record_log("I (40) App: four")
        buf.record_log("I (50) App: five")
        buf.record_log("I (60) App: six")
        snap_trunc = buf.snapshot(after_seq=e1["seq"])
        self.assertTrue(snap_trunc["truncated"])
        self.assertEqual(len(snap_trunc["entries"]), 4)

        prev_seq = snap_trunc["last_seq"]
        buf.clear()
        e_after = buf.record_log("I (70) App: fresh")
        assert e_after
        self.assertGreater(e_after["seq"], prev_seq)
        snap_after = buf.snapshot(after_seq=0)
        self.assertEqual(snap_after["stats"]["error_count"], 0)
        self.assertEqual(len(snap_after["entries"]), 1)

    def test_hub_interleaved_line_and_manual_serial_input(self) -> None:
        hub = dc.DeskbotHub()
        fake = _FakeLink()
        hub._link = fake  # type: ignore[assignment]
        hub._connected_port = "/dev/cu.usbmodem_test"

        # Interleaved firmware log + protocol JSON
        hub._handle_incoming_line('I (100) App: ready {"type":"agent_ack","ok":true}')
        # Bulk audio frame should be suppressed from log entries
        hub._handle_incoming_line('{"type":"bridge_tx_audio","d":"AAAA"}')
        # Background dev_info_res should be tagged as poll
        hub._handle_incoming_line('{"type":"dev_info_res","ok":true}')
        # Manual /info should promote subsequent dev_info_res to proto
        res = hub.send_serial_input("/info")
        self.assertTrue(res["ok"])
        self.assertEqual(fake.writes[-1], b'@@DB1 {"type":"dev_info"}\n')
        hub._handle_incoming_line('{"type":"dev_info_res","ok":true}')
        # Raw serial input with CRLF and shortcuts disabled
        raw_res = hub.send_serial_input("/raw_test", eol="crlf", allow_shortcuts=False)
        self.assertTrue(raw_res["ok"])
        self.assertEqual(fake.writes[-1], b"/raw_test\r\n")

        snap = hub.serial_console.snapshot()
        self.assertEqual(snap["stats"]["rx_media_suppressed"], 1)
        kinds = [(e["dir"], e["kind"], e["tag"]) for e in snap["entries"]]
        self.assertEqual(
            kinds,
            [
                ("rx", "log", "App"),
                ("rx", "proto", "agent_ack"),
                ("rx", "poll", "dev_info_res"),
                ("tx", "manual", "dev_info"),
                ("rx", "proto", "dev_info_res"),
                ("tx", "manual", "RAW"),
            ],
        )

    def test_bridge_probe_triggers_immediate_bridge_hello(self) -> None:
        hub = dc.DeskbotHub()
        fake = _FakeLink()
        hub._link = fake  # type: ignore[assignment]
        hub._handle_incoming_line('@@DB1 {"type":"bridge_probe"}')
        self.assertIn(b'@@DB1 {"type":"bridge_hello"}\n', fake.writes)

    def test_db1_frame_prefix_clean_and_interleaved(self) -> None:
        hub = dc.DeskbotHub()
        fake = _FakeLink()
        hub._link = fake  # type: ignore[assignment]
        hub._connected_port = "/dev/cu.usbmodem_test"

        hub._handle_incoming_line('I (100) App: ready @@DB1 {"type":"agent_ack","ok":true}')
        hub._handle_incoming_line('I (105) App: brace log {"foo":1}')
        snap = hub.serial_console.snapshot()
        kinds = [(e["dir"], e["kind"], e["tag"]) for e in snap["entries"]]
        self.assertEqual(
            kinds,
            [
                ("rx", "log", "App"),
                ("rx", "proto", "agent_ack"),
                ("rx", "log", "App"),
            ],
        )

    def test_hub_usb_http_proxy_roundtrip(self) -> None:
        hub = dc.DeskbotHub()
        fake = _FakeLink()
        hub._link = fake  # type: ignore[assignment]
        hub._connected_port = "/dev/cu.usbmodem_test"

        captured: dict[str, object] = {}
        done = threading.Event()

        class _FakeResp:
            status = 200
            headers = {"Content-Type": "application/json"}

            def read(self, _n: int = -1) -> bytes:
                return b'{"success":true,"text":"a cute robot"}'

            def __enter__(self) -> "_FakeResp":
                return self

            def __exit__(self, *_args: object) -> None:
                return None

        orig_write = fake._write

        def _watch_write(data: bytes) -> None:
            orig_write(data)
            if b'"type":"http_res_end"' in data:
                done.set()

        fake._write = _watch_write  # type: ignore[method-assign]

        def _fake_urlopen(req, timeout: float = 0.0):
            captured["url"] = req.full_url
            captured["method"] = req.get_method()
            captured["body"] = req.data
            captured["ct"] = req.get_header("Content-type")
            captured["auth"] = req.get_header("Authorization")
            captured["timeout"] = timeout
            return _FakeResp()

        hub._http_opener = _fake_urlopen

        payload_body = b"--BOUND\r\nhello-jpeg-\xff\xd8\xff\xd9\r\n--BOUND--\r\n"
        hub._handle_incoming_line(
            json.dumps(
                {
                    "type": "http_req_begin",
                    "id": 7,
                    "method": "POST",
                    "url": "https://api.xiaozhi.me/mcp/vision/explain",
                    "headers": {
                        "Content-Type": "multipart/form-data; boundary=BOUND",
                        "Authorization": "Bearer secret-tok",
                        "Content-Length": "999",
                    },
                    "timeout_ms": 8000,
                },
                separators=(",", ":"),
            )
        )
        hub._handle_incoming_line(
            json.dumps(
                {
                    "type": "http_req_chunk",
                    "id": 7,
                    "d": base64.b64encode(payload_body[:16]).decode("ascii"),
                },
                separators=(",", ":"),
            )
        )
        hub._handle_incoming_line(
            json.dumps(
                {
                    "type": "http_req_chunk",
                    "id": 7,
                    "d": base64.b64encode(payload_body[16:]).decode("ascii"),
                },
                separators=(",", ":"),
            )
        )
        hub._handle_incoming_line(json.dumps({"type": "http_req_end", "id": 7}, separators=(",", ":")))

        self.assertTrue(done.wait(3.0), "expected http_res_end to be sent")
        self.assertEqual(captured["url"], "https://api.xiaozhi.me/mcp/vision/explain")
        self.assertEqual(captured["method"], "POST")
        self.assertEqual(captured["body"], payload_body)
        self.assertEqual(captured["ct"], "multipart/form-data; boundary=BOUND")
        self.assertEqual(captured["auth"], "Bearer secret-tok")

        sent_msgs = [
            json.loads(w.decode("utf-8").removeprefix("@@DB1 ")) for w in fake.writes
        ]
        types = [m["type"] for m in sent_msgs]
        self.assertEqual(types, ["http_res_begin", "http_res_chunk", "http_res_end"])
        self.assertTrue(sent_msgs[0]["ok"])
        self.assertEqual(sent_msgs[0]["status"], 200)
        self.assertEqual(base64.b64decode(sent_msgs[1]["d"]), b'{"success":true,"text":"a cute robot"}')
        self.assertEqual(hub.serial_console.snapshot()["stats"]["rx_media_suppressed"], 2)
        self.assertEqual(hub.serial_console.snapshot()["stats"]["tx_media_suppressed"], 1)


if __name__ == "__main__":
    unittest.main()
