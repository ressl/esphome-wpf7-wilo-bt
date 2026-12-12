#!/usr/bin/env python3
"""Offline decoder for Wilo-Smart Connect module BT Apple PacketLogger (.pklg) dumps.

Parses HCI/L2CAP/ATT packets, Wilo credit flow control, transport bootstrap,
PIN authentication, and RFC 7252 CoAP + CBOR telemetry/write messages.

Highlights write/control commands (CoAP POST/PUT/DELETE on non-0xF000 keys)
so captures of changing settings in Wilo-Assistant can be decoded immediately.
"""

from __future__ import annotations

import argparse
import math
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

WILO_BATCH_KEY = 0xF000
WILO_BATCH_URI = f"{WILO_BATCH_KEY:04X}"

KNOWN_KEYS: dict[int, str] = {
    0x0001: "control_mode",
    0x0079: "setpoint_norm_q14",
    0x0191: "pressure_independent_valve",
    0x025A: "night_setback",
    0x03A2: "medium_temperature_c",
    0x0669: "pump_operation_mode",
    0x06F5: "setpoint_min_map",
    0x06F6: "setpoint_max_map",
    0x06F7: "setpoint_scale_map",
    0x08FD: "actual_head_m",
    0x08FE: "actual_flow_m3h",
    0x0939: "max_head_m",
    0x093B: "max_flow_m3h",
    0x09D9: "motor_speed_rpm",
    0x09DC: "operating_seconds",
    0x09EE: "electrical_power_w",
    0x0A23: "electrical_energy_kwh",
    0x0B36: "device_uuid",
    0x0B3D: "pump_type",
    0x0B3F: "pump_family",
    0x0B42: "serial_number",
    0x0B44: "software_version",
    0x0BC4: "application_type",
    0x0BC5: "sub_application_type",
    0x0BC6: "installation_type",
    0x0BC9: "factor_setpoint",
    0x0C8B: "active_alarms",
    0x0C8C: "failure_detail",
    0x0F02: "device_name",
    0xDF02: "module_info_df02",
    0xDF03: "module_info_df03",
    0xDF05: "module_info_df05",
    0xDF06: "factor_setpoint",
}


def decode_cbor(buf: bytes, offset: int = 0) -> tuple[Any, int]:
    """Decode exactly one CBOR value, never a prefix of a damaged payload."""
    try:
        value, end = _decode_item(buf, offset)
    except (IndexError, struct.error) as exc:
        raise ValueError("truncated CBOR number") from exc
    except (TypeError, RecursionError) as exc:
        raise ValueError("unsupported CBOR structure") from exc
    if end != len(buf):
        raise ValueError("trailing bytes after CBOR value")
    return value, end


def _decode_item(buf: bytes, offset: int) -> tuple[Any, int]:
    if not 0 <= offset < len(buf):
        raise ValueError("unexpected end of CBOR input")
    initial = buf[offset]
    offset += 1
    major = initial >> 5
    ai = initial & 0x1F

    def read_u(additional: int, off: int) -> tuple[int, int]:
        if additional <= 23:
            return additional, off
        if additional == 24:
            return buf[off], off + 1
        if additional == 25:
            return struct.unpack_from(">H", buf, off)[0], off + 2
        if additional == 26:
            return struct.unpack_from(">I", buf, off)[0], off + 4
        if additional == 27:
            return struct.unpack_from(">Q", buf, off)[0], off + 8
        raise ValueError(f"unsupported CBOR additional info {additional}")

    if major == 0:
        return read_u(ai, offset)
    if major == 1:
        val, offset = read_u(ai, offset)
        return -1 - val, offset
    if major in (2, 3):
        n, offset = read_u(ai, offset)
        if n > len(buf) - offset:
            raise ValueError("truncated CBOR byte or text string")
        data = buf[offset : offset + n]
        return (data if major == 2 else data.decode("utf-8")), offset + n
    if major == 4:
        n, offset = read_u(ai, offset)
        arr = []
        for _ in range(n):
            item, offset = _decode_item(buf, offset)
            arr.append(item)
        return arr, offset
    if major == 5:
        n, offset = read_u(ai, offset)
        mapping = {}
        for _ in range(n):
            k, offset = _decode_item(buf, offset)
            v, offset = _decode_item(buf, offset)
            if k in mapping:
                raise ValueError("duplicate CBOR map key")
            mapping[k] = v
        return mapping, offset
    if major == 6:
        _tag, offset = read_u(ai, offset)
        return _decode_item(buf, offset)
    if major == 7:
        if ai == 20:
            return False, offset
        if ai == 21:
            return True, offset
        if ai in (22, 23):
            return None, offset
        if ai == 25:
            return struct.unpack_from(">e", buf, offset)[0], offset + 2
        if ai == 26:
            return struct.unpack_from(">f", buf, offset)[0], offset + 4
        if ai == 27:
            return struct.unpack_from(">d", buf, offset)[0], offset + 8
    raise ValueError(f"unsupported CBOR type major={major} ai={ai}")


def parse_coap(data: bytes) -> dict[str, Any]:
    if len(data) < 4:
        raise ValueError("CoAP packet shorter than 4 bytes")
    ver = (data[0] >> 6) & 3
    ctype = (data[0] >> 4) & 3
    tkl = data[0] & 0x0F
    if ver != 1 or tkl > 8 or tkl > len(data) - 4:
        raise ValueError("invalid CoAP version or token length")
    code = data[1]
    mid = struct.unpack_from(">H", data, 2)[0]
    token = data[4 : 4 + tkl]
    off = 4 + tkl
    opt_num = 0
    options: list[tuple[int, bytes]] = []
    payload = b""

    def option_field(nibble: int, pos: int) -> tuple[int, int]:
        if nibble < 13:
            return nibble, pos
        if nibble == 15:
            raise ValueError("reserved CoAP option nibble")
        size = 1 if nibble == 13 else 2
        if len(data) - pos < size:
            raise ValueError("truncated CoAP option extension")
        base = 13 if size == 1 else 269
        return base + int.from_bytes(data[pos : pos + size], "big"), pos + size

    while off < len(data):
        if data[off] == 0xFF:
            if off + 1 == len(data):
                raise ValueError("empty CoAP payload after marker")
            payload = data[off + 1 :]
            break
        delta = data[off] >> 4
        olen = data[off] & 0x0F
        off += 1
        delta, off = option_field(delta, off)
        olen, off = option_field(olen, off)
        opt_num += delta
        if opt_num > 0xFFFF or olen > len(data) - off:
            raise ValueError("invalid CoAP option number or length")
        options.append((opt_num, data[off : off + olen]))
        off += olen
    uri = "/".join(v.decode("ascii", "replace") for n, v in options if n == 11)
    return {
        "version": ver,
        "type": ctype,
        "code": code,
        "code_str": f"{code >> 5}.{code & 31:02d}",
        "mid": mid,
        "token": token,
        "uri": uri,
        "options": options,
        "payload": payload,
    }


def decode_physical(key: int, val: Any, context: dict[int, Any]) -> str | None:
    if type(val) is not int:
        return None
    if val == 0xFFFFFFFF:
        return "unavailable"
    if not 0 <= val < 0xFFFFFFFF:
        return None
    if key == 0x03A2:
        return f"{(val - 14335) / 256.0:.3f} °C"
    if key in (0x0BC9, 0xDF06):
        return f"{val / 4096.0:.4f}"
    if key == 0x08FD:
        return f"{val / 1024.0:.3f} m"
    if key in (0x08FE, 0x0939, 0x093B):
        signed = struct.unpack("<i", struct.pack("<I", (val - 0x80000000) & 0xFFFFFFFF))[0]
        unit = "m" if key == 0x0939 else "m³/h"
        return f"{signed / 1024.0:.3f} {unit}"
    if key == 0x09D9:
        rpm = ((val & 0xFFFF) - 0x8000) / 2.0
        return f"{rpm:.1f} RPM"
    if key == 0x09DC:
        return f"{val / 3600.0:.2f} h ({val} s)"
    if key == 0x09EE:
        return f"{val / 2.0:.1f} W"
    if key == 0x0A23:
        return f"{val / 128.0:.3f} kWh"
    if key == 0x0B44:
        return f"v{val // 10000:02d}.{(val // 100) % 100:02d}.{val % 100:02d}"
    if key == 0x0079:
        pct = (val / 16384.0) * 100.0
        mode = context.get(0x0001)
        scale_map = context.get(0x06F7)
        if val > 16384 or mode == 40:
            return "unavailable"
        scale = scale_map.get(mode) if type(mode) is int and isinstance(scale_map, dict) else None
        if type(scale) in (int, float) and math.isfinite(scale) and 0 < scale < 0xFFFFFFFF:
            phys = (val / 16384.0) * scale
            unit = "m" if mode in (8, 9, 10, 16, 17) else "RPM" if mode == 1 else None
            if unit:
                return f"{phys:.2f} {unit} ({pct:.1f}%)"
        return f"{pct:.1f}%"
    return None


@dataclass
class Connection:
    handle: int
    session: int
    latest_values: dict[int, Any] = field(default_factory=dict)
    pending: dict[tuple[int, bytes], dict[str, Any]] = field(default_factory=dict, repr=False)
    last_read: dict[int, int] = field(default_factory=dict, repr=False)
    fragments: dict[tuple[str, int], tuple[float, bytearray]] = field(default_factory=dict, repr=False)
    segments: dict[tuple[str, int, int], tuple[float, bytearray]] = field(default_factory=dict, repr=False)

    def observe(self, key: int, value: Any, request_index: int) -> None:
        # A slow response must not replace a newer single or batch read.
        if self.last_read.get(key, -1) > request_index:
            return
        if key == 0x0001 and key in self.latest_values and self.latest_values[key] != value:
            # Never interpret an old pressure setpoint as RPM or vice versa.
            if self.last_read.get(0x0079, -1) < request_index:
                self.latest_values.pop(0x0079, None)
                self.last_read[0x0079] = request_index
        self.last_read[key] = request_index
        self.latest_values[key] = value

    def close(self) -> None:
        self.pending.clear()
        self.last_read.clear()
        self.fragments.clear()
        self.segments.clear()


@dataclass
class DumpAnalysis:
    device_macs: list[str] = field(default_factory=list)
    client_addr: int | None = None
    max_frame_size: int | None = None
    auth_pin: int | None = None
    auth_ok: bool = False
    tx_credits_granted: list[int] = field(default_factory=list)
    rx_credit_writes: int = 0
    connections: list[Connection] = field(default_factory=list)
    write_commands: list[dict[str, Any]] = field(default_factory=list)
    coap_errors: list[dict[str, Any]] = field(default_factory=list)
    coap_transactions: int = 0
    malformed: list[tuple[int, str]] = field(default_factory=list)

    @property
    def latest_values(self) -> dict[int, Any]:
        """Compatibility for single-session captures. Never merge different pumps."""
        return self.connections[0].latest_values if len(self.connections) == 1 else {}


def _record_response(result: DumpAnalysis, connection: Connection, coap: dict[str, Any], value: Any) -> None:
    mid = coap["mid"]
    if coap["code"] == 0 and coap["type"] == 2:
        return  # Empty ACK, no data or write outcome yet.
    req = connection.pending.pop((mid, coap["token"]), None)
    if req is not None and req["write"] is not None:
        req["write"]["response"] = {"code": coap["code_str"], "cbor": value}
    if coap["code"] >> 5 != 2:
        result.coap_errors.append({
            "handle": connection.handle,
            "session": connection.session,
            "mid": mid,
            "code": coap["code_str"],
            "uri": req["uri"] if req else coap["uri"],
            "cbor": value,
        })
        return
    if req is None or not coap["payload"] or value is None:
        return

    # A successful write, including a 2.04 with an echo, is not a readback.
    uri = req["uri"].upper()
    if uri == WILO_BATCH_URI and req["code"] == 0x03 and isinstance(value, dict):
        requested = req["cbor"]
        if isinstance(requested, list):
            allowed = {k for k in requested if type(k) is int and 0 <= k <= 0xFFFF}
            for key, item in value.items():
                if type(key) is int and key in allowed:
                    connection.observe(key, item, req["idx"])
    elif req["code"] == 0x01 and len(uri) == 4 and all(c in "0123456789ABCDEF" for c in uri):
        connection.observe(int(uri, 16), value, req["idx"])


def analyze_pklg(path: Path, verbose: bool = False) -> DumpAnalysis:
    raw = path.read_bytes()
    result = DumpAnalysis()
    pos = 0
    records = []
    while pos < len(raw):
        if len(raw) - pos < 13:
            result.malformed.append((len(records), "truncated PacketLogger header"))
            break
        rec_len, ts_sec, ts_usec = struct.unpack_from("<III", raw, pos)
        if rec_len < 9 or rec_len > len(raw) - pos - 4:
            result.malformed.append((len(records), "invalid PacketLogger record length"))
            break
        ptype = raw[pos + 12]
        payload = raw[pos + 13 : pos + 4 + rec_len]
        records.append((len(records), ts_sec + ts_usec / 1e6, ptype, payload))
        pos += 4 + rec_len

    def connected(ptype: int, pl: bytes) -> bool:
        return ptype == 0x01 and len(pl) >= 14 and pl[0] == 0x3E and pl[2] in (0x01, 0x0A) and pl[3] == 0

    # Preserve the original time origin even when the capture starts with
    # adapter setup or unrelated packets before the first LE connection.
    t0 = next((ts for _, ts, ptype, pl in records if connected(ptype, pl)), records[0][1] if records else 0.0)
    l2_buf: dict[tuple[int, int], bytearray] = {}
    l2_exp: dict[tuple[int, int], int] = {}
    l2_cid: dict[tuple[int, int], int] = {}
    active: dict[int, Connection] = {}

    def close(handle: int, idx: int) -> None:
        old = active.pop(handle, None)
        if old is not None:
            if old.fragments or old.segments:
                result.malformed.append((idx, f"incomplete Wilo data in session {old.session}"))
            old.close()
        for direction in (0x02, 0x03):
            key = handle, direction
            l2_buf.pop(key, None)
            l2_exp.pop(key, None)
            l2_cid.pop(key, None)

    for idx, ts, ptype, pl in records:
        if ptype == 0x01:
            # HCI connection handles can be reused for a different device.
            if connected(ptype, pl):
                close(struct.unpack_from("<H", pl, 4)[0] & 0x0FFF, idx)
                result.device_macs.append(":".join(f"{b:02X}" for b in reversed(pl[8:14])))
            elif len(pl) >= 6 and pl[0] == 0x05 and pl[2] == 0:
                close(struct.unpack_from("<H", pl, 3)[0] & 0x0FFF, idx)
            continue
        if ptype not in (0x02, 0x03) or len(pl) < 4:
            continue
        hflags, dlen = struct.unpack_from("<HH", pl, 0)
        conn_handle = hflags & 0x0FFF
        pb = (hflags >> 12) & 0x03
        key = conn_handle, ptype
        if len(pl) - 4 != dlen:
            l2_buf.pop(key, None)
            result.malformed.append((idx, "invalid ACL data length"))
            continue
        frag = pl[4:]
        if pb in (0, 2):
            if len(frag) < 4:
                l2_buf.pop(key, None)
                result.malformed.append((idx, "truncated L2CAP header"))
                continue
            l2len, cid = struct.unpack_from("<HH", frag, 0)
            l2_buf[key] = bytearray(frag[4:])
            l2_exp[key] = l2len
            l2_cid[key] = cid
        elif pb == 1 and key in l2_buf:
            l2_buf[key].extend(frag)
        else:
            continue

        if len(l2_buf[key]) < l2_exp[key]:
            continue
        msg = bytes(l2_buf.pop(key))
        cid = l2_cid.pop(key)
        if len(msg) != l2_exp.pop(key):
            result.malformed.append((idx, "invalid L2CAP payload length"))
            continue
        if cid != 0x0004 or not msg:
            continue

        op = msg[0]
        dt = ts - t0

        # RX credit grants (client -> pump Write Request of 0x18)
        if ptype == 0x02 and op == 0x12 and len(msg) == 4 and msg[3] == 0x18:
            result.rx_credit_writes += 1
            continue

        # TX credit grants (pump -> client Indication of 1 byte)
        if ptype == 0x03 and op == 0x1D and len(msg) == 4:
            result.tx_credits_granted.append(msg[3])
            if verbose:
                print(f"[{idx:4d}] {dt:7.3f}s RX IND   tx_credits += {msg[3]} (0x{msg[3]:02X})")
            continue

        if op not in (0x52, 0x1B) or len(msg) < 4:
            continue

        val = msg[3:]
        direction = "TX" if ptype == 0x02 else "RX"

        # ATT packet boundaries and Wilo transport segments are distinct.
        # Neither may cross a connection, characteristic or direction.
        attr = struct.unpack_from("<H", msg, 1)[0]
        stream = direction, attr
        connection = active.get(conn_handle)
        if connection is not None and stream in connection.fragments:
            started, buf = connection.fragments[stream]
            if ts - started >= 2:
                connection.fragments.pop(stream)
                connection.segments.pop((direction, attr, buf[0]), None)
                result.malformed.append((idx, "incomplete Wilo envelope timed out"))
        if connection is None or stream not in connection.fragments:
            if val[0] not in (0x01, 0x05, 0x1F) or (len(val) >= 2 and val[1] > 3):
                continue
        if connection is None:
            connection = Connection(conn_handle, len(result.connections) + 1)
            result.connections.append(connection)
            active[conn_handle] = connection

        _, buf = connection.fragments.setdefault(stream, (ts, bytearray()))
        buf.extend(val)
        if len(buf) < 4:
            continue
        expected = 4 + struct.unpack_from("<H", buf, 2)[0]
        if len(buf) < expected:
            continue
        connection.fragments.pop(stream)
        val = bytes(buf)
        ch, flag = val[:2]
        segment_key = direction, attr, ch
        if flag > 3 or len(val) != expected:
            connection.segments.pop(segment_key, None)
            result.malformed.append((idx, "invalid Wilo envelope"))
            continue

        body = val[4:]
        pending = connection.segments.pop(segment_key, None)
        if flag in (2, 3) and pending is not None:
            result.malformed.append((idx, "incomplete Wilo segment sequence"))
        if flag == 2:
            connection.segments[segment_key] = (ts, bytearray(body))
            continue
        if flag in (0, 1):
            if pending is None or ts - pending[0] >= 2 or len(pending[1]) + len(body) > 0xFFFF:
                result.malformed.append((idx, "unmatched or invalid Wilo segment"))
                continue
            pending[1].extend(body)
            if flag == 1:
                connection.segments[segment_key] = (ts, pending[1])
                continue
            body = bytes(pending[1])
            val = struct.pack("<BBH", ch, 3, len(body)) + body

        if ch == 0x01 and direction == "RX" and body:
            if body[0] == 0x02 and len(body) >= 3:
                result.max_frame_size = struct.unpack_from("<H", body, 1)[0]
            elif body[0] == 0x06 and len(body) >= 2:
                result.client_addr = body[1]
            if verbose:
                print(f"[{idx:4d}] {dt:7.3f}s RX CTRL  {val.hex()}")
        elif ch == 0x05 and body:
            if direction == "TX" and body[0] == 0x03 and len(body) >= 3:
                result.auth_pin = struct.unpack_from("<H", body, 1)[0]
                if verbose:
                    print(f"[{idx:4d}] {dt:7.3f}s TX AUTH  PIN={result.auth_pin:04d} ({val.hex()})")
            elif direction == "RX" and body[0] == 0x04:
                result.auth_ok = True
                if verbose:
                    print(f"[{idx:4d}] {dt:7.3f}s RX AUTH  OK ({val.hex()})")
            elif verbose:
                print(f"[{idx:4d}] {dt:7.3f}s {direction} AUTH  {val.hex()}")
        elif ch == 0x1F:
            try:
                coap = parse_coap(body)
            except ValueError as exc:
                result.malformed.append((idx, str(exc)))
                continue
            mid = coap["mid"]
            try:
                cbor_val = decode_cbor(coap["payload"])[0] if coap["payload"] else None
            except ValueError as exc:
                result.malformed.append((idx, str(exc)))
                connection.pending.pop((mid, coap["token"]), None)
                continue

            if direction == "TX":
                result.coap_transactions += 1
                write = None
                if coap["code"] in (0x02, 0x03, 0x04) and coap["uri"].upper() != WILO_BATCH_URI:
                    write = {
                        "idx": idx,
                        "dt": dt,
                        "handle": conn_handle,
                        "session": connection.session,
                        "code": coap["code_str"],
                        "uri": coap["uri"],
                        "mid": mid,
                        "cbor": cbor_val,
                        "payload_hex": coap["payload"].hex(),
                        "frame_hex": val.hex(),
                        "response": None,
                    }
                    result.write_commands.append(write)
                connection.pending[mid, coap["token"]] = {
                    "idx": idx,
                    "code": coap["code"],
                    "uri": coap["uri"],
                    "cbor": cbor_val,
                    "write": write,
                }
            else:
                _record_response(result, connection, coap, cbor_val)
            if verbose:
                print(
                    f"[{idx:4d}] {dt:7.3f}s {direction} CoAP  session={connection.session} "
                    f"mid=0x{mid:04X} {coap['code_str']} /{coap['uri']} cbor={cbor_val!r}"
                )

    for handle in list(active):
        close(handle, len(records))
    if len(result.connections) > 1:
        # No single transport state describes a capture of several sessions.
        result.client_addr = result.max_frame_size = result.auth_pin = None
        result.auth_ok = False

    return result


def main() -> int:
    parser = argparse.ArgumentParser(description="Analyze Wilo Smart Connect BT .pklg captures")
    parser.add_argument("pklg", type=Path, help="Path to Apple PacketLogger .pklg file")
    parser.add_argument("-v", "--verbose", action="store_true", help="Print every decoded Wilo/CoAP packet")
    args = parser.parse_args()

    res = analyze_pklg(args.pklg, verbose=args.verbose)
    print(f"=== Wilo BT Capture Summary: {args.pklg.name} ===")
    print(f"Connected MAC(s):   {', '.join(res.device_macs) or 'unknown'}")
    if len(res.connections) <= 1:
        print(f"Max Frame Size:     {res.max_frame_size}")
        print(f"Assigned CoAP Addr: {f'0x{res.client_addr:02X}' if res.client_addr is not None else 'unknown'}")
        print(f"Session PIN:        {f'{res.auth_pin:04d}' if res.auth_pin is not None else 'none'} (auth_ok={res.auth_ok})")
    print(f"TX Credit Grants:   {res.tx_credits_granted} (total={sum(res.tx_credits_granted)})")
    print(f"RX Credit Writes:   {res.rx_credit_writes}")
    print(f"CoAP Requests:      {res.coap_transactions}")

    if res.malformed:
        print(f"Skipped malformed data: {len(res.malformed)} issue(s)", file=sys.stderr)
        for idx, reason in res.malformed:
            print(f"  [{idx}] {reason}", file=sys.stderr)

    print("\n=== Decoded Registers (Latest Values) ===")
    for connection in res.connections:
        print(f"Session {connection.session}, handle 0x{connection.handle:03X}")
        for key, val in sorted(connection.latest_values.items()):
            name = KNOWN_KEYS.get(key, "unknown")
            phys = decode_physical(key, val, connection.latest_values)
            phys_str = f"  ==> {phys}" if phys else ""
            print(f"  0x{key:04X} ({name:22s}): {val!r}{phys_str}")

    if res.coap_errors:
        print("\n=== CoAP Non-2xx Responses ===")
        for err in res.coap_errors:
            print(f"  Session {err['session']} /{err['uri']} -> {err['code']} payload={err['cbor']!r}")

    print("\n=== Detected Write / Control Commands (Non-GET, Non-F000) ===")
    if not res.write_commands:
        print("  (none found in this capture)")
    else:
        for w in res.write_commands:
            print(
                f"  [{w['idx']}] Session {w['session']} +{w['dt']:.2f}s {w['code']} /{w['uri']} "
                f"cbor={w['cbor']!r} payload={w['payload_hex']} resp={w['response']}"
            )
            print(f"      raw frame: {w['frame_hex']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
