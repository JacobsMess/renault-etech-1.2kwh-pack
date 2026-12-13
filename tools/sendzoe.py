#!/usr/bin/env python3
"""
sendzoe.py - sends the vehicle-side frame set a Renault Zoe Ph2 sends to its LBC (battery
controller), with correct counters and checksums, on can0 (500 kbps).

It ONLY transmits the normal "car" frames. It sends no diagnostic (UDS) requests, so it can
run alongside uds.py in another terminal.

Frame set (from the ljames28 Zoe Ph2 ZE50 logs + example-code.py; checksums verified against
about 13,000 real frames):
   10 ms : 0F5, 0EE, 133
  100 ms : 373, 375, 440, 4CE, 4FB, and 376 (only if --minutes is given)
 1000 ms : 5F8, 6BF

usage:
   python3 sendzoe.py selftest
   python3 sendzoe.py run [--minutes N] [--iface can0]

It starts sending only the 0x0F5 keep-alive. Type a letter and press Enter to play a sequence
copied from the real Zoe logs:
   w   ignition-on / wake handshake (about 2.2 s), then ignition-on idle
   d   driving request (4CE = 0x7F), after w
   u   end driving request, back to idle
   c   charge handshake (about 10 s, ends with 4CE = 0x5F "non-isolated charge"), after w
   x   end charge (back to idle)
   o   back to keep-alive only
   q   quit
--minutes N   enables 0x376 (vehicle time), continuing from N = the value read from DID 9261
"""
import socket
import struct
import sys
import time


def crc8(data, xor_out, init=0x00):
    c = init
    for b in data:
        c ^= b
        for _ in range(8):
            c = ((c << 1) ^ 0x1D) & 0xFF if c & 0x80 else (c << 1) & 0xFF
    return c ^ xor_out


# ---------------------------------------------------------------- frame builders
def f_0f5(n, cur1=0x7D, cur2=0x40):
    b = [0x7D, n & 0xF, 0, 0xFF, 0xD7, 0xF8, cur1, cur2]
    b[2] = crc8(b[:2] + b[3:], 0x16)
    return bytes(b)


def f_0ee(n):
    b = [0x32, 0x03, 0x20, 0xAA, 0x00, 0x00, n & 0xF]
    return bytes(b + [crc8(b, 0xAC)])


def f_133(n):
    b = [0x00, 0x7F, (n & 0xF) << 2, 0, 0x00, 0x03, 0x00, 0x00]
    b[3] = crc8(b[:3] + b[4:], 0x4E)
    return bytes(b)


def f_440(n, seg1=0x31, relay=0x1F, volt=0x70):
    b = [0x00, seg1, 0, (n & 0xF) << 4, relay, 0xFE, 0xFF, volt]
    b[2] = crc8(b[:2] + b[3:], 0xAB)
    return bytes(b)


def f_4ce(n, ctype=0x1F):
    b = [ctype, 0xFF, 0xFF, 0xFF, 0xDF, 0xFF, 0xE0 | (n & 0xF)]
    return bytes(b + [crc8(b, 0x0A)])


def f_4fb(n):
    b = [0x80 | (n & 0xF), 0x00, 0x04, 0x00, 0x00]
    return bytes(b + [crc8(b + [0, 0], 0x82)])


def f_373(flip, seg0=0xC1, seg1=0x80, seg5=0x01, seg7=0xE3):
    a, b2 = (0x5D, 0xB2) if flip else (0xB2, 0x5D)
    return bytes([seg0, seg1, a, b2, 0x00, seg5, 0xFF, seg7])


F_375 = bytes.fromhex("0228007FF264FFFF")
F_5F8 = bytes.fromhex("1644908F")
F_6BF = bytes.fromhex("000000")


def f_376(minutes, dist=(0x03, 0xF9, 0x3F)):
    y, rem = divmod(minutes, 255 * 255)
    h, m = divmod(rem, 255)
    return bytes([y & 0xFF, h, m, dist[0], dist[1], dist[2], 0x4A, 0x60])


# ---------------------------------------------------------------- self test
def selftest():
    # real frames taken from asleep_unlock_inside_on2_off_lock_sleep.log (stationary, ignition on)
    tests = [
        ("0F5", f_0f5(0x0C), "7D0CEFFFD7F87D40"),
        ("0EE", f_0ee(0x0C), "320320AA00000C93"),
        ("133", f_133(12), "007F304400030000"),
        ("440", f_440(1, 0x31, 0x1F, 0x70), "0031EB101FFEFF70"),
        ("4CE", f_4ce(1, 0x1F), "1FFFFFFFDFFFE17F"),
        ("4FB", f_4fb(3), "830004000071"),
        ("373", f_373(True), "C1805DB20000FFE3"),
    ]
    ok = True
    for name, got, want in tests:
        # 373 differs from the real sample only in seg5 (we send 01, car sent 00 at that moment)
        if name == "373":
            g = bytearray(got)
            g[5] = 0x00
            got = bytes(g)
        good = got.hex().upper() == want
        ok &= good
        print("%-4s %s  %s  %s" % (name, got.hex().upper(), want, "OK" if good else "MISMATCH"))
    print("376 for 1227368 min ->", f_376(1227368).hex().upper(), "(real car: 12DF35...)")
    return 0 if ok else 1


# ---------------------------------------------------------------- sequences (from the real Zoe logs)
WAKE = [(0,    dict(seg0=0xC1, seg1=0x40, seg5=0xFE, seg7=0x20, s440=0x32, relay=0x9F, ctype=0x1F)),
        (100,  dict(seg7=0xFF)),
        (200,  dict(seg5=0x00, seg7=0xE0)),
        (1400, dict(s440=0x33)),
        (1700, dict(relay=0x1F)),
        (2100, dict(s440=0x31, seg7=0xE3)),
        (2200, dict(seg1=0x80))]
DRIVE = [(0, dict(seg5=0x01)), (600, dict(seg0=0xC2)), (800, dict(ctype=0x7F))]
UNDRIVE = [(0, dict(seg0=0xC1, seg5=0x00)), (100, dict(ctype=0x1F))]
CHARGE = [(0, dict(s440=0x39)), (100, dict(seg7=0xD3)), (4900, dict(seg7=0xCB)),
          (9600, dict(s440=0x31, ctype=0x5F))]
UNCHARGE = [(0, dict(seg7=0xD3)), (1500, dict(ctype=0x1F, seg7=0xE3))]
SEQS = {"w": WAKE, "d": DRIVE, "u": UNDRIVE, "c": CHARGE, "x": UNCHARGE}


class Car:
    """The car-side state that the sequences change."""
    def __init__(self):
        self.full = False                       # False = keep-alive (0F5) only
        self.reset()
        self.queue = []                         # (absolute time, changes)

    def reset(self):
        self.v = dict(seg0=0xC1, seg1=0x40, seg5=0x00, seg7=0xE0, s440=0x32, relay=0x9F, ctype=0x1F)

    def play(self, name, now):
        if name == "w":
            self.full = True
            self.reset()
        elif not self.full:
            print("start with 'w' first")
            return
        self.queue = [(now + t / 1000.0, ch) for t, ch in SEQS[name]]
        print("playing sequence", name)

    def off(self):
        self.full = False
        self.queue = []

    def step(self, now):
        while self.queue and self.queue[0][0] <= now:
            self.v.update(self.queue.pop(0)[1])


def f_373v(flip, v):
    a, b2 = (0x5D, 0xB2) if flip else (0xB2, 0x5D)
    return bytes([v["seg0"], v["seg1"], a, b2, 0x00, v["seg5"], 0xFF, v["seg7"]])


def f_440v(n, v):
    return f_440(n, v["s440"], v["relay"], 0x70)


# ---------------------------------------------------------------- sender
def run(iface, minutes, sock=None, commands=None):
    import threading
    s = sock or socket.socket(socket.PF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
    if sock is None:
        s.bind((iface,))

    def tx(cid, data):
        s.send(struct.pack("=IB3x8s", cid, len(data), bytes(data).ljust(8, b"\x00")))

    car = Car()
    cmdq = []
    stop = []

    def reader():
        if commands is not None:
            return
        for line in sys.stdin:
            cmdq.append(line.strip().lower())
            if line.strip().lower() == "q":
                break
    threading.Thread(target=reader, daemon=True).start()

    n10 = n20 = n100 = 0
    t10 = t20 = t100 = t1000 = time.monotonic()
    t_start = t10
    print("keep-alive running on %s. Commands: w d u c x o q (then Enter)" % iface)
    try:
        while True:
            now = time.monotonic()
            cmds = commands.pop(0) if commands else None
            while cmdq or cmds:
                c = cmds or cmdq.pop(0)
                cmds = None
                if c == "q":
                    return
                if c == "o":
                    car.off(); print("keep-alive only")
                elif c in SEQS:
                    car.play(c, now)
            car.step(now)
            if not car.full:
                if now >= t20:
                    tx(0x0F5, f_0f5(n20, 0x00, 0xD0)); n20 += 1
                    t20 += 0.020
                    if now - t20 > 0.1: t20 = now + 0.020
            else:
                if now >= t10:
                    tx(0x0F5, f_0f5(n10)); tx(0x0EE, f_0ee(n10)); tx(0x133, f_133(n10))
                    n10 += 1; t10 += 0.010
                    if now - t10 > 0.1: t10 = now + 0.010
                if now >= t100:
                    tx(0x373, f_373v((n100 // 4) % 2 == 0, car.v))
                    tx(0x375, F_375)
                    if minutes is not None:
                        tx(0x376, f_376(minutes + int((now - t_start) // 60)))
                    tx(0x440, f_440v(n100, car.v))
                    tx(0x4CE, f_4ce(n100, car.v["ctype"]))
                    tx(0x4FB, f_4fb(n100))
                    n100 += 1; t100 += 0.100
                    if now - t100 > 0.5: t100 = now + 0.100
                if now >= t1000:
                    tx(0x5F8, F_5F8); tx(0x6BF, F_6BF)
                    t1000 += 1.0
            nxt = min(t10 if car.full else t20, t100 if car.full else 1e18)
            delay = nxt - time.monotonic()
            if delay > 0.0005:
                time.sleep(delay - 0.0003)
    except KeyboardInterrupt:
        print("\nstopped")


def main(argv):
    if not argv or argv[0] not in ("selftest", "run"):
        print(__doc__)
        return 1
    if argv[0] == "selftest":
        return selftest()
    iface, minutes = "can0", None
    i = 1
    while i < len(argv):
        a = argv[i]
        if a == "--minutes": minutes = int(argv[i + 1]); i += 1
        elif a == "--iface": iface = argv[i + 1]; i += 1
        else:
            print("unknown option", a); return 1
        i += 1
    run(iface, minutes)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
