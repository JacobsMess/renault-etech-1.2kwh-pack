"""Offline tests: no CAN hardware needed.  python3 -m pytest tests"""
import socket
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))

import send0f5_v2  # noqa: E402
import sendzoe  # noqa: E402
import uds  # noqa: E402

FMT = "=IB3x8s"


class FakeBus:
    """Stands in for the raw CAN socket: records what is sent, replays queued BMS frames."""

    def __init__(self, replies):
        self.replies = [bytes.fromhex(r) for r in replies]
        self.sent = []
        self.blocking = True

    def send(self, raw):
        cid, dlc, data = struct.unpack(FMT, raw)
        self.sent.append((cid, data[:dlc]))

    def setblocking(self, flag):
        self.blocking = flag

    def settimeout(self, t):
        self.blocking = True

    def recv(self, n):
        if not self.blocking:              # uds.drain() before the request: bus is quiet
            raise BlockingIOError
        if not self.replies:
            raise socket.timeout
        return struct.pack(FMT, uds.RESP_ID | socket.CAN_EFF_FLAG, 8, self.replies.pop(0))


def test_keepalive_crc_forms_agree():
    # send0f5_v2 uses init 0xC4; sendzoe uses init 0 + final XOR 0x16. Same bytes on the wire.
    for n in range(16):
        assert send0f5_v2.frame(n) == sendzoe.f_0f5(n, 0x00, 0xD0)


def test_sendzoe_selftest_matches_logged_frames():
    assert sendzoe.selftest() == 0


def test_single_frame_read():
    bus = FakeBus(["05 62 90 01 1F 40 AA AA"])
    assert uds.uds(bus, b"\x22\x90\x01") == bytes.fromhex("62 90 01 1F 40")
    cid, data = bus.sent[0]
    assert cid == uds.REQ_ID | socket.CAN_EFF_FLAG
    assert data == bytes.fromhex("03 22 90 01 AA AA AA AA")


def test_multi_frame_sends_flow_control():
    bus = FakeBus(["10 0B 59 02 FF E1 40 81", "21 50 1B 07 15 50 AA AA"])
    assert uds.uds(bus, b"\x19\x02\xFF") == bytes.fromhex("59 02 FF E1 40 81 50 1B 07 15 50")
    assert bus.sent[1][1] == bytes.fromhex("30 00 00 AA AA AA AA AA")


def test_response_pending_is_waited_out():
    bus = FakeBus(["03 7F 19 78 AA AA AA AA", "06 59 01 FF 01 00 0F AA"])
    assert uds.uds(bus, b"\x19\x01\xFF") == bytes.fromhex("59 01 FF 01 00 0F")


def test_negative_reply_and_timeout():
    assert uds.describe(uds.uds(FakeBus(["03 7F 22 31 AA AA AA AA"]), b"\x22\xF1\x90")) == \
        "negative response, code 0x31: request out of range (DID not supported)"
    assert uds.uds(FakeBus([]), b"\x22\x90\x01", timeout=0.01) is None


def test_cli_refuses_writes():
    assert uds.allowed(bytes.fromhex("229001"))
    assert uds.allowed(bytes.fromhex("1001"))
    for req in ("14FFFFFF", "1003", "2701", "2E928101", "3101B009"):
        assert not uds.allowed(bytes.fromhex(req))


def test_dtc_list_end_to_end(monkeypatch, capsys):
    import dtc_list
    bus = FakeBus(["10 0B 59 02 FF E1 40 81", "21 50 1B 07 15 50 AA AA"])
    monkeypatch.setattr(uds, "open_socket", lambda: bus)
    csv = Path(__file__).resolve().parent.parent / "data" / "captur_bms_dtcs.csv"
    assert dtc_list.main([str(csv)]) == 0
    out = capsys.readouterr().out
    assert "2 DTCs" in out and "E14081  status 0x50  CAN from HECM" in out and "1B0715  status 0x50" in out
