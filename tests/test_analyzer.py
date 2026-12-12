import pathlib
import struct
import sys
import unittest
from unittest.mock import Mock

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "tools"))
import analyze_wilo_pklg as analyzer  # noqa: E402


def record(kind, data, seconds=100):
    return struct.pack("<IIIB", 9 + len(data), seconds, 0, kind) + data


def att(handle, tx, fragment):
    packet = struct.pack("<BH", 0x52 if tx else 0x1B, 0x0123) + fragment
    l2cap = struct.pack("<HH", len(packet), 4) + packet
    return record(2 if tx else 3, struct.pack("<HH", 0x2000 | handle, len(l2cap)) + l2cap)


def coap(mid, code, key, cbor=b""):
    request = code < 32
    body = struct.pack(">BBHH", 0x42 if request else 0x62, code, mid, key)
    if request:
        body += b"\xb4" + f"{key:04X}".encode("ascii")
    if cbor:
        body += b"\xff" + cbor
    return struct.pack("<BBH", 0x1F, 3, len(body)) + body


def capture(*records):
    path = Mock(spec=pathlib.Path)
    path.read_bytes.return_value = b"".join(records)
    return analyzer.analyze_pklg(path)


class TestWiloAnalyzer(unittest.TestCase):
    def test_decode_cbor_primitives_and_map(self):
        # CBOR map {0x09EE: 32, 0x0A23: 3960, 0x0B44: 10222}
        raw = bytes.fromhex("a31909ee1820190a23190f78190b441927ee")
        val, end = analyzer.decode_cbor(raw)
        self.assertEqual(end, len(raw))
        self.assertEqual(val, {0x09EE: 32, 0x0A23: 3960, 0x0B44: 10222})

    def test_parse_coap_response(self):
        # CoAP 2.05 Content response with mid=0x00FF and CBOR uint 10222 (v01.02.22)
        pkt = bytes.fromhex("624500ff0b44c13ce106e7002113ff1927ee")
        coap = analyzer.parse_coap(pkt)
        self.assertEqual(coap["code_str"], "2.05")
        self.assertEqual(coap["mid"], 0x00FF)
        cbor_val, _ = analyzer.decode_cbor(coap["payload"])
        self.assertEqual(cbor_val, 10222)

    def test_decode_physical_units(self):
        ctx = {
            0x0001: 8,
            0x06F7: {1: 4200.0, 8: 6.0, 10: 6.0, 40: 0.0},
        }
        self.assertEqual(analyzer.decode_physical(0x0B44, 10222, ctx), "v01.02.22")
        self.assertEqual(analyzer.decode_physical(0x09EE, 32, ctx), "16.0 W")
        self.assertEqual(analyzer.decode_physical(0x0A23, 3960, ctx), "30.938 kWh")
        self.assertEqual(analyzer.decode_physical(0x09D9, 0x937E, ctx), "2495.0 RPM")
        self.assertEqual(analyzer.decode_physical(0x08FD, 2560, ctx), "2.500 m")
        self.assertEqual(analyzer.decode_physical(0x08FE, 0x800003A0, ctx), "0.906 m³/h")
        self.assertTrue(analyzer.decode_physical(0x0079, 6007, ctx).startswith("2.20 "))

    def test_malformed_lengths_and_trailing_cbor(self):
        for raw in ("430102", "634142", "1a0000", "f901", "8201", "0102", "63ffffff"):
            with self.subTest(raw=raw), self.assertRaises(ValueError):
                analyzer.decode_cbor(bytes.fromhex(raw))
        for raw in ("42010001ff", "40010001b401", "40010001d0", "400100010e00", "40010001ff", "40010001f0"):
            with self.subTest(raw=raw), self.assertRaises(ValueError):
                analyzer.parse_coap(bytes.fromhex(raw))

    def test_sentinel_and_register_names(self):
        for key in (0x08FD, 0x08FE, 0x09EE, 0x09D9, 0x0A23, 0x0079, 0x03A2):
            self.assertEqual(analyzer.decode_physical(key, 0xFFFFFFFF, {}), "unavailable")
        self.assertIsNone(analyzer.decode_physical(0x09EE, True, {}))
        self.assertEqual(analyzer.KNOWN_KEYS[0x0B36], "device_uuid")
        self.assertEqual(analyzer.KNOWN_KEYS[0x0B3F], "pump_family")
        self.assertEqual(analyzer.KNOWN_KEYS[0x0BC6], "installation_type")
        self.assertEqual(analyzer.decode_physical(0x03A2, 0x58F7, {}), "32.969 °C")
        self.assertEqual(analyzer.decode_physical(0xDF06, 4096, {}), "1.0000")
        ctx = {1: 1, 0x06F7: {1: 4200.0}}
        self.assertEqual(analyzer.decode_physical(0x0079, 8192, ctx), "2100.00 RPM (50.0%)")

    def test_reused_mid_and_interleaved_fragments(self):
        first = coap(1, 0x45, 0x09EE, b"\x18\x20")
        second = coap(1, 0x45, 0x09EE, b"\x18\x40")
        data = capture(
            att(1, True, coap(1, 1, 0x09EE)), att(2, True, coap(1, 1, 0x09EE)),
            att(1, False, first[:3]), att(2, False, second[:7]),
            att(1, False, first[3:]), att(2, False, second[7:]),
            att(1, False, second),  # duplicate response, no pending request
            att(1, True, coap(2, 3, 1, b"\x08")), att(2, True, coap(2, 3, 1, b"\x0a")),
            att(1, False, coap(2, 0x44, 1)), att(2, False, coap(2, 0x84, 1)),
        )
        self.assertFalse(data.malformed)
        self.assertEqual([c.latest_values for c in data.connections], [{0x09EE: 32}, {0x09EE: 64}])
        self.assertEqual(data.latest_values, {})  # no combined state across pumps
        self.assertEqual([w["response"]["code"] for w in data.write_commands], ["2.04", "4.04"])
        self.assertEqual(data.coap_errors[0]["handle"], 2)

    def test_segmented_wilo_response(self):
        data = capture(
            att(1, True, coap(1, 1, 0x09EE)),
            att(1, False, bytes.fromhex("1f0202006245")),
            att(1, False, bytes.fromhex("010302000613")),  # interleaved transport reply
            att(1, False, bytes.fromhex("1f010400000109ee")),
            att(1, False, bytes.fromhex("1f000300ff1820")),
            att(1, False, bytes.fromhex("1f000300ff1840")),  # extra final segment
        )
        self.assertEqual(data.latest_values, {0x09EE: 32})
        self.assertEqual(len(data.malformed), 1)
        self.assertIn("segment", data.malformed[0][1])

    def test_reusing_disconnected_handle_discards_old_request(self):
        data = capture(
            att(1, True, coap(5, 3, 1, b"\x08")),
            record(1, bytes.fromhex("050400010016")),  # successful HCI disconnect
            att(1, False, coap(5, 0x44, 1)),
            att(1, True, coap(5, 1, 1)), att(1, False, coap(5, 0x45, 1, b"\x0a")),
        )
        self.assertIsNone(data.write_commands[0]["response"])
        self.assertEqual(data.connections[1].latest_values, {1: 10})

    def test_delayed_batch_does_not_undo_newer_read(self):
        data = capture(
            att(1, True, coap(1, 3, 0xF000, bytes.fromhex("821909ee1908fe"))),
            att(1, True, coap(2, 1, 0x09EE)),
            att(1, False, coap(2, 0x45, 0x09EE, b"\x18\x40")),
            att(1, False, coap(1, 0x45, 0xF000, bytes.fromhex("a21909ee18201908fe1a80000000"))),
        )
        self.assertEqual(data.latest_values, {0x09EE: 64, 0x08FE: 0x80000000})

    def test_mode_change_invalidates_older_setpoint_and_inflight_read(self):
        data = capture(
            att(1, True, coap(1, 1, 1)), att(1, False, coap(1, 0x45, 1, b"\x08")),
            att(1, True, coap(2, 1, 0x0079)), att(1, False, coap(2, 0x45, 0x0079, b"\x19\x20\x00")),
            att(1, True, coap(3, 1, 0x0079)),
            att(1, True, coap(4, 1, 1)), att(1, False, coap(4, 0x45, 1, b"\x01")),
            att(1, False, coap(3, 0x45, 0x0079, b"\x19\x20\x00")),
        )
        self.assertEqual(data.latest_values, {1: 1})

    def test_connection_time_and_incomplete_fragment_on_disconnect(self):
        data = capture(
            record(1, b"\x00", seconds=80),
            record(1, bytes.fromhex("3e0c010001000000112233445566"), seconds=98),
            att(1, True, coap(7, 3, 1, b"\x0a")),
            att(1, False, coap(7, 0x44, 1)[:3]),
            record(1, bytes.fromhex("050400010016")),
        )
        self.assertEqual(data.write_commands[0]["dt"], 2.0)
        self.assertEqual(len(data.malformed), 1)
        self.assertIn("incomplete Wilo data", data.malformed[0][1])

    def test_only_readbacks_change_measurements(self):
        data = capture(
            att(1, True, coap(1, 1, 1)), att(1, False, coap(1, 0x45, 1, b"\x08")),
            att(1, True, coap(2, 3, 1, b"\x0a")), att(1, False, coap(2, 0x44, 1)),
            att(1, True, coap(3, 3, 1, b"\x01")), att(1, False, coap(3, 0x44, 1, b"\x01")),
            att(1, True, coap(4, 1, 1)), att(1, False, coap(4, 0x45, 1, b"\x62A")),
            att(1, True, coap(5, 3, 0xF000, bytes.fromhex("821909ee1908fe"))),
            att(1, False, coap(5, 0x45, 0xF000, bytes.fromhex("a11909ee1820"))),
        )
        self.assertEqual(len(data.malformed), 1)
        self.assertEqual(data.latest_values, {1: 8, 0x09EE: 32})
        self.assertEqual(len(data.write_commands), 2)
        self.assertEqual(data.write_commands[0]["response"]["code"], "2.04")


if __name__ == "__main__":
    unittest.main()
