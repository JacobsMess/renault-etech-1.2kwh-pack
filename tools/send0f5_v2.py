import errno
import socket
import struct
import sys
import time


def crc8(data, poly=0x1D, init=0xC4):
    crc = init
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc << 1) ^ poly) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc


def frame(counter, b8=0xD0):
    body = [0x7D, counter & 0xF, 0xFF, 0xD7, 0xF8, 0x00, b8]
    return bytes([0x7D, counter & 0xF, crc8(body), 0xFF, 0xD7, 0xF8, 0x00, b8])


def main():
    b8 = int(sys.argv[1], 16) if len(sys.argv) > 1 else 0xD0
    print("Sending 0x0F5 every 20 ms on can0 with byte 8 = %02X. Ctrl-C to stop." % b8)
    s = socket.socket(socket.PF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
    s.bind(("can0",))
    n = 0
    while True:
        try:
            s.send(struct.pack("=IB3x8s", 0xF5, 8, frame(n, b8)))
            n += 1
        except OSError as e:
            if e.errno != errno.ENOBUFS:
                raise
        time.sleep(0.02)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\nstopped")
