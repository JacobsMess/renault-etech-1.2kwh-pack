#!/usr/bin/env python3
"""Clear the stored DTCs on the Captur LBC. This is a WRITE.

Sends exactly one write request: 14 FF FF FF (ClearDiagnosticInformation, all groups).
It never changes diagnostic session and never resends the clear. Before and after it reads
DID 9129 (slave failure mask) and the DTC list (19 02 FF). Every reply is checked to be the
answer to THAT request, so replies meant for another tester (the ESP32 monitor) are ignored.
The "before" list is saved to dtc_before_<timestamp>.txt.

Needs uds.py in the same folder, can0 up at 500 kbps (NOT listen-only), and the BMS awake.
Best run with the ESP32 UNPLUGGED and send0f5_v2.py running on the laptop, so nothing else
is talking to the BMS.
usage:  python3 dtc_clear.py
"""
import sys
import time

import uds


def matches(req, msg):
    if msg is None:
        return False
    if msg[0] == 0x7F and len(msg) >= 2 and msg[1] == req[0]:
        return True                                   # negative reply to this request
    if req[0] == 0x22:
        return msg[:3] == bytes([0x62, req[1], req[2]])
    if req[0] == 0x19:
        return msg[:2] == bytes([0x59, req[1]])
    if req[0] == 0x14:
        return msg[0] == 0x54
    return False


def ask(s, req, tries=6, timeout=3.0):
    """Send a READ request until its own reply arrives. Returns the reply or None."""
    for _ in range(tries):
        msg = uds.uds(s, bytes(req), timeout=timeout)
        if matches(req, msg):
            return msg
        time.sleep(0.3)
    return None


def snapshot(s):
    slave = ask(s, [0x22, 0x91, 0x29])
    dtc = ask(s, [0x19, 0x02, 0xFF])
    codes = []
    if dtc and dtc[0] == 0x59:
        body = dtc[3:]
        for i in range(len(body) // 4):
            d = body[4 * i:4 * i + 4]
            codes.append("%s %02X" % (d[:3].hex().upper(), d[3]))
    return slave, dtc, codes


def show(label, slave, dtc, codes):
    print(label)
    print("  9129: %s" % uds.describe(slave))
    if dtc and dtc[0] == 0x59:
        print("  DTCs: %d" % len(codes))
    else:
        print("  DTC list: %s" % uds.describe(dtc))


def main():
    s = uds.open_socket()
    slave, dtc, codes = snapshot(s)
    show("BEFORE", slave, dtc, codes)
    if slave is None or dtc is None or dtc[0] != 0x59 or slave[0] != 0x62:
        print("Could not read the BMS cleanly, so nothing was sent.")
        print("Unplug the ESP32, run send0f5_v2.py on the laptop, then try again.")
        return 1
    fname = time.strftime("dtc_before_%Y%m%d_%H%M%S.txt")
    with open(fname, "w") as f:
        f.write("9129 %s\n" % " ".join("%02X" % b for b in slave))
        f.write("\n".join(codes) + "\n")
    print("  saved baseline to %s" % fname)
    print("\nAbout to send 14 FF FF FF (clear all DTCs). This erases the stored list and status.")
    if input("Type CLEAR to send it, anything else cancels: ").strip() != "CLEAR":
        print("cancelled, nothing sent")
        return 0
    resp = uds.uds(s, bytes([0x14, 0xFF, 0xFF, 0xFF]), timeout=3.0)      # sent ONCE
    print("clear request: %s" % uds.describe(resp))
    if resp is not None and resp[0] == 0x7F and len(resp) >= 2 and resp[1] == 0x14:
        print("The BMS refused the clear. Stopping. Nothing else was sent.")
        return 1
    if not matches([0x14], resp):
        print("That reply was not the answer to the clear (another device's reply). Checking the list.")
    time.sleep(1.5)
    slave2, dtc2, codes2 = snapshot(s)
    show("AFTER", slave2, dtc2, codes2)
    gone = sorted(set(codes) - set(codes2))
    new = sorted(set(codes2) - set(codes))
    print("  removed or changed: %d, new or changed: %d" % (len(gone), len(new)))
    for c in new:
        print("    now: %s" % c)
    return 0


if __name__ == "__main__":
    sys.exit(main())
