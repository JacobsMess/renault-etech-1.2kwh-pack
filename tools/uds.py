import socket
import struct
import sys
import time

REQ_ID = 0x18DADBF1    # tester -> battery controller
RESP_ID = 0x18DAF1DB   # battery controller -> tester
PAD = 0xAA

NRC = {
    0x10: "general reject", 0x11: "service not supported",
    0x12: "sub-function not supported", 0x13: "incorrect length or format",
    0x22: "conditions not correct", 0x24: "request sequence error",
    0x31: "request out of range (DID not supported)",
    0x33: "security access denied", 0x7E: "sub-function not supported in session",
    0x7F: "service not supported in session",
}


def open_socket():
    s = socket.socket(socket.PF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
    flt = struct.pack("=II", RESP_ID | socket.CAN_EFF_FLAG,
                      socket.CAN_EFF_MASK | socket.CAN_EFF_FLAG)
    s.setsockopt(socket.SOL_CAN_RAW, socket.CAN_RAW_FILTER, flt)
    s.bind(("can0",))
    return s


def send_can(s, data):
    data = bytes(data) + bytes([PAD]) * (8 - len(data))
    s.send(struct.pack("=IB3x8s", REQ_ID | socket.CAN_EFF_FLAG, 8, data))


def recv_can(s, timeout):
    s.settimeout(max(timeout, 0.001))
    _id, dlc, data = struct.unpack("=IB3x8s", s.recv(16))
    return data[:dlc]


def drain(s):
    s.setblocking(False)
    try:
        while True:
            s.recv(16)
    except BlockingIOError:
        pass


def uds(s, payload, timeout=1.0):
    """Send one UDS request (max 7 bytes) and return the full response bytes, or None."""
    drain(s)
    send_can(s, [len(payload)] + list(payload))
    end = time.time() + timeout
    while True:
        try:
            d = recv_can(s, end - time.time())
        except socket.timeout:
            return None
        ptype = d[0] >> 4
        if ptype == 0:                                  # single frame
            msg = bytes(d[1:1 + (d[0] & 0xF)])
        elif ptype == 1:                                # first frame of a long reply
            total = ((d[0] & 0xF) << 8) | d[1]
            buf = bytearray(d[2:8])
            send_can(s, [0x30, 0x00, 0x00])             # flow control: send everything
            seq = 1
            end = time.time() + timeout
            while len(buf) < total:
                try:
                    c = recv_can(s, end - time.time())
                except socket.timeout:
                    return None
                if c[0] >> 4 != 2:
                    continue
                if (c[0] & 0xF) != seq:
                    print("  (sequence error in multi-frame reply)")
                    return None
                buf += c[1:8]
                seq = (seq + 1) & 0xF
            msg = bytes(buf[:total])
        else:
            continue
        if len(msg) >= 3 and msg[0] == 0x7F and msg[2] == 0x78:   # response pending
            end = time.time() + 5.0
            continue
        return msg


def describe(msg):
    if msg is None:
        return "no answer"
    if len(msg) >= 3 and msg[0] == 0x7F:
        return "negative response, code 0x%02X: %s" % (msg[2], NRC.get(msg[2], "unknown"))
    return "OK  " + " ".join("%02X" % b for b in msg)


def allowed(payload):
    # read-only services only: ReadDataByIdentifier, ReadDTC, TesterPresent, default session
    return (payload[0] in (0x22, 0x19, 0x3E)) or payload == bytes([0x10, 0x01])


def main(argv):
    if not argv:
        print("usage:  python3 uds.py 229001 22F190 ...      (hex requests, no spaces)\n"
              "        python3 uds.py --sweep 9000 90FF       (try 22 <DID> for a range)")
        return 1
    s = open_socket()
    if argv[0] == "--sweep":
        lo, hi = int(argv[1], 16), int(argv[2], 16)
        hits = silent = 0
        for did in range(lo, hi + 1):
            msg = uds(s, bytes([0x22, did >> 8, did & 0xFF]), timeout=0.3)
            if msg is None:
                silent += 1
            elif msg[0] == 0x62:
                hits += 1
                print("%04X  %s" % (did, describe(msg)))
            elif msg[0] == 0x7F and msg[2] != 0x31:
                print("%04X  %s" % (did, describe(msg)))
        print("done: %d positive, %d silent, of %d" % (hits, silent, hi - lo + 1))
        return 0
    for arg in argv:
        payload = bytes.fromhex(arg)
        if not payload or len(payload) > 7 or not allowed(payload):
            print("%s  refused (this tool only sends read-only requests, max 7 bytes)" % arg)
            continue
        print("%-12s %s" % (arg, describe(uds(s, payload))))
        time.sleep(0.05)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
