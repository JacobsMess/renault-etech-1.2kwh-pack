#!/usr/bin/env python3
"""Read-only DTC list from the Captur LBC: sends only 19 02 FF (ReadDTCInformation,
reportDTCByStatusMask). Needs uds.py in the same folder and can0 up at 500 kbps with the
0x0F5 keep-alive running (the ESP32 monitor does that).
Optional: pass captur_bms_dtcs.csv to name each code and flag any that were not in it.
usage:  python3 dtc_list.py [captur_bms_dtcs.csv]
"""
import csv
import sys

import uds


def load_names(path):
    names = {}
    with open(path, newline="") as f:
        for row in csv.DictReader(f):
            names[row["DTC hex (3 bytes)"].strip().upper()] = (
                row["Component (CanZE LBC list)"] + " / " + row["Failure type (FTB)"])
    return names


def main(argv):
    names = load_names(argv[0]) if argv else {}
    s = uds.open_socket()
    msg = uds.uds(s, bytes([0x19, 0x02, 0xFF]), timeout=3.0)
    if msg is None:
        print("no answer (is the BMS awake and the keep-alive running?)")
        return 1
    if msg[0] != 0x59:
        print(uds.describe(msg))
        return 1
    # 59 02 <availabilityMask> then repeated: DTC high, mid, low, status
    body = msg[3:]
    n = len(body) // 4
    print("availability mask 0x%02X, %d DTCs" % (msg[2], n))
    for i in range(n):
        d = body[4 * i:4 * i + 4]
        code = d[:3].hex().upper()
        flag = ""
        if names:
            flag = "  " + names.get(code, "*** NOT IN LIST ***")
        print("%s  status 0x%02X%s" % (code, d[3], flag))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
