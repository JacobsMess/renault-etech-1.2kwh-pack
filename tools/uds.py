#!/usr/bin/env python3
"""Minimal ISO-TP / UDS client for the Renault LBC (BMS) over Linux SocketCAN.

Used by dtc_list.py and dtc_clear_WRITE_DO_NOT_RUN.py. Standard library only.

  tester -> BMS : 0x18DADBF1 (29-bit), padding 0xAA
  BMS -> tester : 0x18DAF1DB
  multi-frame replies get flow control 30 00 00

This module only moves bytes; it does not decide which services are safe. The scripts that
import it choose the request.

Quick read from a shell (needs the 0x0F5 keep-alive running):
    python3 uds.py 22 90 01        # SOC
"""
import socket
import struct
import sys
import time

IFACE = "can0"
REQ_ID = 0x18DADBF1
RESP_ID = 0x18DAF1DB
PAD = 0xAA

_EFF = socket.CAN_EFF_FLAG
_FMT = "=IB3x8s"

NRC = {
    0x10: "generalReject", 0x11: "serviceNotSupported", 0x12: "subFunctionNotSupported",
    0x13: "incorrectMessageLengthOrInvalidFormat", 0x14: "responseTooLong",
    0x22: "conditionsNotCorrect", 0x24: "requestSequenceError", 0x31: "requestOutOfRange",
    0x33: "securityAccessDenied", 0x35: "invalidKey", 0x72: "generalProgrammingFailure",
    0x78: "responsePending", 0x7E: "subFunctionNotSupportedInActiveSession",
    0x7F: "serviceNotSupportedInActiveSession",
}


def open_socket(iface=IFACE):
    """Raw CAN socket on iface, filtered to the BMS's UDS replies."""
    s = socket.socket(socket.PF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
    flt = struct.pack("=II", RESP_ID | _EFF, socket.CAN_EFF_MASK | _EFF | socket.CAN_RTR_FLAG)
    s.setsockopt(socket.SOL_CAN_RAW, socket.CAN_RAW_FILTER, flt)
    s.bind((iface,))
    return s


def _send(s, data):
    s.send(struct.pack(_FMT, REQ_ID | _EFF, 8, bytes(data).ljust(8, bytes([PAD]))))


def _recv(s, deadline):
    """Next 8-byte payload from the BMS, or None at the deadline."""
    while True:
        left = deadline - time.monotonic()
        if left <= 0:
            return None
        s.settimeout(left)
        try:
            cid, dlc, data = struct.unpack(_FMT, s.recv(16))
        except socket.timeout:
            return None
        if cid & socket.CAN_EFF_MASK == RESP_ID:
            return data[:dlc]


def uds(s, req, timeout=1.0):
    """Send one request (up to 7 bytes, single frame) and return the reply payload, or None.

    The reply starts with the service byte (0x62, 0x59, 0x7F ...). responsePending (7F xx 78)
    is waited out; any other negative reply is returned as is.
    """
    req = bytes(req)
    if not 1 <= len(req) <= 7:
        raise ValueError("single-frame requests only (1-7 bytes)")
    _send(s, bytes([len(req)]) + req)
    deadline = time.monotonic() + timeout
    while True:
        f = _recv(s, deadline)
        if f is None:
            return None
        kind = f[0] >> 4
        if kind == 0:                                   # single frame
            msg = bytes(f[1:1 + (f[0] & 0x0F)])
            if len(msg) >= 3 and msg[0] == 0x7F and msg[2] == 0x78:
                deadline = time.monotonic() + max(timeout, 5.0)
                continue
            return msg
        if kind == 1:                                   # first frame: ask for the rest
            total = ((f[0] & 0x0F) << 8) | f[1]
            msg = bytearray(f[2:8])
            _send(s, b"\x30\x00\x00")
            seq = 1
            while len(msg) < total:
                c = _recv(s, deadline)
                if c is None:
                    return None
                if c[0] >> 4 != 2:
                    continue
                if c[0] & 0x0F != seq & 0x0F:
                    return None                         # lost a frame
                msg += c[1:8]
                seq += 1
            return bytes(msg[:total])
        # flow control or anything else from the BMS: ignore


def describe(msg):
    """One-line text for a reply."""
    if msg is None:
        return "no answer"
    if len(msg) >= 3 and msg[0] == 0x7F:
        return "negative reply to 0x%02X: 0x%02X %s" % (msg[1], msg[2], NRC.get(msg[2], ""))
    return msg.hex(" ").upper()


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)
    print(describe(uds(open_socket(), bytes(int(x, 16) for x in sys.argv[1:]))))
