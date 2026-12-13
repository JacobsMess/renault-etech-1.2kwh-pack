# Renault E-Tech full-hybrid 1.2 kWh pack (Captur): bench reverse engineering

This page documents how the OEM traction battery from a Renault Captur E-Tech full hybrid is built, wired and controlled. It is meant for anyone who wants to wake one up on the bench, read it, or reuse it in a conversion. Everything here comes from bench work on one pack and public Renault Zoe work (see [Credits](#credits-and-sources)). It includes the tools used: an ESP32 web monitor and Linux command-line scripts.

> **Safety.** This is a ~240 V DC traction pack. Work on it only if you are competent with HV. Remove the service plug before opening anything. Nothing here has been signed off by Renault or by an HV professional.

> **Status.** The BMS wakes, answers diagnostics and reports every cell. It has **not** yet requested contactor closure on the bench (see [Open questions](#open-questions)).

## Contents

- [Pack overview](#pack-overview)
- [Connectors and pinouts](#connectors-and-pinouts)
- [Contactors](#contactors)
- [CAN interface](#can-interface)
- [Diagnostic data (DIDs)](#diagnostic-data-dids)
- [DTCs](#dtcs)
- [Bench procedure](#bench-procedure)
- [Bench results](#bench-results)
- [Hardware](#hardware)
- [Web monitor: build and flash](#web-monitor-build-and-flash)
- [Laptop scripts](#laptop-scripts)
- [Repository layout](#repository-layout)
- [Open questions](#open-questions)
- [Related packs](#related-packs)
- [Credits and sources](#credits-and-sources)
- [Licence](#licence)

## Pack overview

| Item | Value |
|---|---|
| Vehicles | Renault Clio, Captur, Arkana, Symbioz E-Tech full hybrid; Dacia Jogger and Duster 1.6 Full Hybrid (same pack family) |
| Energy / nominal voltage | 1.2 kWh, about 230 V (Renault figure) |
| Cells | **68 in series**, in two removable 34-cell modules |
| BMS | LBC "MASTER BTA VEJ 500K", Renault part 295102091R. Zoe-style master board with a satellite per module |
| BMS supply | 12 V (DID 9011 reads it) |
| Temperature sensing | 4 module sensors (DIDs 9131–9134), plus an input for a separate cooling thermistor |
| Cooling | Liquid |
| Contactors | Main (positive) and precharge only. Pack negative is hard-wired |
| External connections | One 12-way LV connector, the HV connector and one ground. There is no other pack connector |

**Measured on the bench pack**

| Item | Value |
|---|---|
| Pack voltage | 239.6 V at SOC 23.5 % (each module about 120 V, about 3.54 V per cell) |
| SOH | 90.6 % |
| Cell spread | about 18 mV across 68 cells after balancing |
| BMS power limits | about 21.5 kW discharge, 35 kW regen, 0 kW charge (DIDs 900F / 900E / 9018). These did not change with mode |
| Main contactor coil | 22.8 Ω, 0.535 A at 12 V, pulls in at 5.5 V, no internal diode |
| Precharge contactor coil | about 56 Ω, 0.2 A at 12 V, pulls in at 6.8 V, no internal diode |
| Temperature sensors | Agree with external sensors within about 1 °C at 21 °C |

The cell chemistry and the per-cell maximum and minimum voltages have not been confirmed.

## Connectors and pinouts

Wire colours are as found on the bench pack.

### External LV connector (12-way)

| Pin | Wire | Function | Internal destination |
|---|---|---|---|
| 1 | red | BMS +12 V supply | BMS black 4 |
| 2 | – | unused | – |
| 3 | brown | Precharge contactor coil, low side | precharge coil pin 2 |
| 4 | blue | Main contactor coil, low side | main contactor plug |
| 5 | green | CAN H | BMS grey 4 |
| 6 | black | BMS ground | BMS black 10 |
| 7 | green | Common +12 V for both contactor coils | splice to both coils |
| 8 | blue | Sensor signal, probably the cooling thermistor (unconfirmed) | BMS grey 7 |
| 9 | – | unused | – |
| 10 | grey | CAN L | BMS grey 14 (to confirm, see below) |
| 11 | – | unused | – |
| 12 | peach | Ground / sensor return (to confirm) | BMS grey 8 |

- The internal CAN L link is recorded as grey 14 in one note and black 14 in another. Grey 14 is the likely one.
- Pins 8 and 12 are probably the cooling thermistor pair. **Don't link them together** as an "interlock" jumper. The HV interlocks are internal (below).

### BMS grey connector (16-way)

| Pin | Wire | Goes to |
|---|---|---|
| 1 | blue/white | Current sensor pin 4 |
| 2 | black/white | Current sensor pin 3 |
| 4 | green/white | CAN H |
| 5 | purple/white | Interlock, service plug |
| 6 | pink/white | Interlock, main HV connection |
| 7 | light brown/white | External LV pin 8 |
| 8 | blue/white | External LV pin 12 |
| 10 | black/white | Interlock, main HV connection (HV pin 2) |
| 14 | black/white | CAN L |
| 15 | brown/white | Interlock, service plug |
| 16 | black/white | Interlock, main HV connection |

Pins 3 and 9–13 are unpopulated.

### BMS black connector (16-way)

| Pin | Wire | Goes to |
|---|---|---|
| 3 | pink/white | Current sensor pin 2 |
| 4 | red/white | External LV pin 1 (+12 V) |
| 9 | purple/white | Current sensor pin 1 |
| 10 | light brown/white | External LV pin 6 (ground) |

Pins 1, 2, 5–8 and 11–16 are unpopulated.

### Current sensor (4-way)

| Pin | Wire | BMS |
|---|---|---|
| 1 | purple/white | black 9 |
| 2 | pink/white | black 3 |
| 3 | black/white | grey 2 |
| 4 | blue/white | grey 1 |

### HV interlock (HVIL) loops

| Loop | Pins | BMS |
|---|---|---|
| Service plug | 1 purple/white, 2 brown/white | grey 5, grey 15 |
| Main HV connection | 2 black/white, 3 pink/white | grey 10, grey 6 |

With both loops closed, DID 901A reads 2 and DIDs 91F6/91F7 read 1/1. With a loop open, 901A reads 1 and 91F6/91F7 read 0.

## Contactors

**The BMS cannot drive the contactors.** Continuity checks show no connection from the BMS board to either coil. The coils are brought straight out to the LV connector:

- pin 7: +12 V common to both coils;
- pin 3: precharge coil, switch to ground;
- pin 4: main coil, switch to ground.

So whatever controls the pack (a VCU, or the hybrid controller on the car) must switch the coils itself. It should do so only when the BMS requests closure: DIDs 91CA (main) and 91CB (precharge) read 0 for "open". The CAN frame that carries the request on the car has not been identified yet.

The coils have no internal suppression diode, so the driver needs one. The precharge resistor value has not been measured.

## CAN interface

- **Bus:** 500 kbit/s. 11-bit "car" frames plus 29-bit UDS.
- **Wiring:** LV pin 5 = CAN H, pin 10 = CAN L.

### Keep-alive: 0x0F5

The BMS stays awake, and answers UDS, only while it receives `0x0F5` every **20 ms**. This frame alone wakes it into mode 4 (idle/awake).

| Byte | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 |
|---|---|---|---|---|---|---|---|---|
| Value | `7D` | counter 0–F | CRC | `FF` | `D7` | `F8` | cur1 | cur2 |

- **CRC-8:** polynomial 0x1D over bytes 0, 1, 3, 4, 5, 6 and 7 (all except the CRC byte). Two equivalent ways to write it for this 7-byte input:
    - init 0x00, final XOR 0x16; or
    - init 0xC4, no final XOR.
- Bytes 6–7 (cur1, cur2) are probably a current value from the vehicle. Sending `00 D0` works on the bench.

```python
def crc8_0f5(data7):           # the 7 bytes, without the CRC byte
    crc = 0x00
    for b in data7:
        crc ^= b
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1D) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc ^ 0x16

ctr = 0
body = [0x7D, ctr, 0xFF, 0xD7, 0xF8, 0x00, 0xD0]
frame = body[:2] + [crc8_0f5(body)] + body[2:]
```

### UDS (diagnostics)

| | |
|---|---|
| Request (tester → BMS) | `0x18DADBF1` (29-bit) |
| Response (BMS → tester) | `0x18DAF1DB` |
| Padding | `0xAA` |
| Multi-frame replies | the tester sends flow control `30 00 00` |
| Read example | `03 22 90 01 AA AA AA AA` → `05 62 90 01 hi lo …` |

Replies are big-endian.

### Full car-frame set (Zoe Ph2 EVC mimic)

Sending a Zoe Phase 2 EVC frame set, taken from public ZE50 logs, moves the BMS between modes.

| Rate | Frames |
|---|---|
| 10 ms | `0F5`, `0EE`, `133` |
| 100 ms | `373`, `375`, `440`, `4CE`, `4FB`, `376` (vehicle time: read DID 9261 first) |
| 1000 ms | `5F8`, `6BF` |

- **Checksum final-XOR constants:** `0F5` 0x16, `0EE` 0xAC, `133` 0x4E, `440` 0xAB, `4CE` 0x0A, `4FB` 0x82. Only `0F5` is proven on the Captur; the others match Zoe logs only.
- **`0x4CE` byte 0 sets the mode:**
    - `1F` awake/idle → BMS mode 4
    - `7F` drive request → mode 5
    - `5F` charge → mode 2
  
  These are confirmed by DID 9259.
- **`0x440` byte 4** is a relay field (`9F` → `1F` during wake).
- **`0x373` byte 7:** `E3` for wake/drive, `CB`/`D3` for charge.

### Frames the BMS sends

- **With keep-alive only:** `381`, `0F8`, `36C`, `382`, `387`, `372`, `388`, `3EF`, `6BE`, `612`, `4AE`, `4AF`, and a run of mostly `FF`-filled `0x5xx` frames (`5F7`–`5B5`) at about 10 per second.
- **With the car-frame set:** about 44 IDs.
    - `EE`, `F5`, `F8`, `133` at 100/s.
    - `36C`, `373`, `375`, `381`, `382`, `3EF`, `440`, `4CE`, `4FB` at 10/s.
    - `0x5xx`/`0x6xx` slower.
- **Bytes that change with mode:**

| Frame | Byte | Change |
|---|---|---|
| `0x36C` | 0 | `80` → `40` |
| `0x36C` | 5 | `10` → `14` |
| `0x373` | 0 | `C1` → `C2` |
| `0x373` | 5 | `00` → `01` |
| `0x381` | 7 | `02` → `01` |
| `0x3EF` | 3 | `25` → `2D` |

On the car, the BMS expects valid frames from the HECM, the inverter and the EVC/HEVC. Its DTCs (E140xx–E143xx) show which ones it misses.

## Diagnostic data (DIDs)

All are read with UDS `22`. Names and scaling follow CanZE's Zoe LBC field list (`LBC_Fields.csv`). The cell, temperature, SOC and limit DIDs are confirmed against the bench pack. DIDs 91B7–91CF are not yet checked.

| DID | Meaning | Scale |
|---|---|---|
| 9001 | SOC | (raw − 300) × 0.01 % |
| 9002 / 9003 | Usable SOC / SOH | × 0.01 % |
| 9005 | Pack voltage | × 0.1 V |
| 9006 | Sum of all cell voltages (4 bytes) | ÷ 1024 V |
| 9007 / 9009 | Max / min cell voltage | ÷ 1024 V |
| 9008 / 900A | Index of max / min cell | 1 |
| 900C | Current sensor offset | 0.03125 A, offset 32640 |
| 900D | Instant current | 0.025 A, offset 48000 (**not trusted**, see open questions) |
| 900E / 900F / 9018 | Regen / discharge / charge power limit | × 0.01 kW |
| 9011 | 12 V supply | ÷ 1024 V |
| 9012 / 9013 / 9014 | Average / min / max temperature | (raw − 640) ÷ 16 °C |
| 9131–9134 | Module temperature sensors 1–4 | (raw − 640) ÷ 16 °C |
| 9021–9066 | Cell 1–68 voltage (skip 9040 and 9060: "DIDs supported" bitmaps) | ÷ 1024 V |
| 912B | Balancing switch states (32 bytes, multi-frame) | bits |
| 924F–9252, 9262, 9263 | Balancing totals (Ah / h), bit 31 set | ÷ 1024 |
| 9259 | BMS mode | 4 idle/awake, 2 charge, 5 drive |
| 901A | HVIL | 1 open, 2 closed |
| 91F6 / 91F7 | Interlock 1 / 2 raw state | 0 open, 1 closed |
| 91CA / 91CB | Main / precharge relay request | 0 = open command |
| 91D0 / 91DF / 91F3 | Relay 1 / 2 / 3 feedback | polarity unknown |
| 9129 / 912F / 91CC | Satellite / temp-sensor / busbar fault counts | counts |
| 9261 / 91C1 | Saved vehicle time / pack life | minutes |
| 9281 | Sleep temporisation flag | read-only |
| 91B7 | Main CPU board temperature | (raw − 640) ÷ 16 °C |
| 91B9 / 91BA | SOC min / max | × 0.01 % |
| 91BC / 91BD | SOH (available / generated power) | × 0.1 % |
| 91C6 / 91C7 | DC resistance, charge / discharge | 0.25 mΩ |
| 91C8 | Available energy | 0.001 kWh |
| 91C9 / 912E | Fan control request / fan speed | 0.5 % / 32 rpm |
| 91CF | Battery mileage | 0.03125 km |

## DTCs

- **Count:** `19 01 FF` returns `59 01 FF 01 00 NN`, where NN is the count.
- **List:** `19 02 FF` returns 3-byte DTCs, each with a status byte, after the tester sends flow control.

The status bits are:

| Bit | Meaning |
|---|---|
| 0 | testFailed |
| 1 | failedThisCycle |
| 2 | pending |
| 3 | confirmed |
| 4 | notCompletedSinceClear |
| 5 | failedSinceClear |
| 6 | notCompletedThisCycle |
| 7 | warningIndicator |

`0x50` means never tested.

| DTC | Meaning (CanZE LBC) |
|---|---|
| E14081 / E14087 | CAN from HECM invalid / missing |
| E14281 / E14287 | CAN from inverter invalid / missing |
| E14381 / E14387 | CAN from EVC/HEVC invalid / missing |
| EA0D88 | CAN controller bus off |
| 1B0016 / 1B0017 | 12 V supply below / above threshold |
| 1B0112, 1B0116, 1B0121, 1B0162, 1B01F2 | Cell input lines |
| 1B0301, 1B0319, 1B03F1 | Current sensor input |
| 1B0511 | Many module thermistors shorted to ground |
| 1B0711 / 1B0715 / 1B0762 | Cooling thermistor: short to ground / short to battery or open / signal compare |
| 1B0831 / 1B0914 | Fan speed input no signal / fan control output short to ground or open |
| 1B0E41 | External NV memory checksum |
| 1B1208 | Main ASSP bus failure |
| 1B1698 / 1B16F4 | MCPU / PCB temperature sensor |
| 1B1811, 1B1812, 1B1815 | Interlock 1 |
| 1B1911, 1B1912, 1B1915 | Interlock 2 |
| 1B1E1C | Current sensor 12 V supply |
| 1B1F81 / 1B1F87 | CAN current sensor invalid / missing |
| 1B3011, 1B3111, 1B3211, 1B3311 | Module thermistors 1–4 shorted to ground |
| 1B6012, 1B6021, 1B6112, 1B6121 | Cell sensing lines, modules 1 and 2 |
| 1B8396 | Cell SOHP internal failure |
| FD0006, FD0041, FD0051 | FOTA software block |
| FD0106, FD0141, FD0151 | FOTA calibration block |

**Active on the bench.** With keep-alive only, 28 DTCs were active. With the Zoe car-frame set, that dropped to 15:

| DTC | Status |
|---|---|
| E14081 | 0x6D |
| E14087 | 0x27 |
| E14381 | 0x2F |
| 1B0715 | 0x2F |

The interlock, 12 V supply, inverter-CAN, current-sensor and bus-off codes cleared. The remaining codes read `0x50`.

## Bench procedure

**Rules used throughout:**

- Read-only UDS only: services `22`, `19`, `3E` and `10 01`.
- No `10 03`, `27`, `2E` or `31`.
- No NVROL or temporisation writes.
- No `14` DTC clear unless you mean it.
- Keep LV pin 7 (coil +12 V) disconnected while testing frames, so no contactor can close.

**Steps:**

1. Connect 12 V to pin 1 and ground to pin 6. Connect CAN H to pin 5 and CAN L to pin 10. Terminate the bench bus with 120 Ω at each end if your adapter doesn't.
2. Start `0x0F5` every 20 ms. The BMS starts transmitting and answers UDS.
3. Read DIDs one at a time. A 20 ms round-robin works reliably: 741k reads with 5 failures.
4. To change modes, add the car-frame set and set `0x4CE` byte 0.
5. To read the DTC list, stop the fast DID polling first. While it runs, the BMS ignores `19 02`.

With SocketCAN, make sure the interface is not listen-only:

```
sudo ip link set can0 down
sudo ip link set can0 up type can bitrate 500000 listen-only off
```

## Bench results

| # | Test | Result |
|---|---|---|
| 1 | Contactor coil continuity | Coils OK. No connection from the BMS board to the coils |
| 2 | LV connector mapping | Pin 7 = coil +12 V. CAN H = 5, CAN L = 10. Pin 12 = ground. Pin 8 not identified |
| 3 | Passive capture, 12 V + CAN only | BMS sends `0F8` and a slow `0x5xx`/`0x6xx` set on its own |
| 4 | Replay of Zoe `0x0F5` | BMS wakes and answers UDS |
| 5 | Cell reads | All 68 cells readable |
| 6 | Pack warmed to about 21 °C | Internal sensors match external ones within about 1 °C |
| 7 | Staged bench charge of each module | Both modules to about 120 V (about 3.54 V per cell) |
| 8 | UDS reliability | 741k reads, 5 failures |
| 9 | Phases: keep-alive, wake, drive, end drive, charge, timeout | BMS mode 4 / 4 / 5 / 4 / 2. Relay request 91CA/91CB stayed 0/0 and limits didn't change in every phase |
| 10 | HVIL open vs closed | 901A 1 → 2; 91F6/91F7 0 → 1 |
| 11 | Relay feedback DIDs | 91D0/91DF/91F3 read 1/1/1 in every state |
| 12 | DTC count by frame set | 36 at first, 28 with keep-alive only, 15 with the car-frame set |

## Hardware

What was used for this work.

| Item | Used for | Notes |
|---|---|---|
| [ESP32VWMITM ("ESP32 CAN bridge") board](https://github.com/jamiejones85/ESP32VWMITM) by Jamie Jones, hardware v1.0/v1.1, carrying an **ESP32-DevKitC V4** (38-pin, classic ESP32) | Web monitor | The firmware uses only the ESP32's built-in CAN (TWAI): RX GPIO16, TX GPIO17. The board's MCP2515 second channel is unused. There is no relay on the board. |
| Linux PC (Linux Mint) with a SocketCAN USB-CAN adapter (a UCAN was used) | Laptop scripts | Any adapter that appears as `can0` works |
| SavvyCAN, LilyGO T-CAN | Captures | Optional |
| 12 V bench supply | BMS supply | LV pin 1 (+), pin 6 (−) |

### Wiring the ESP32 board to the pack

The board's 6-pin CAN header is two rows of three. The pin numbers below are from the board's v1.1 schematic. Find pin 4 with a meter: it has continuity to a GND pin on the DevKitC.

| Board header pin | Signal | Pack LV pin |
|---|---|---|
| 5 | CAN0 H (TWAI) | 5 (CAN H) |
| 2 | CAN0 L (TWAI) | 10 (CAN L) |
| 4 | GND | 6 (BMS ground) |
| 1 | +12 V in | leave open and power the board from USB, or feed 12 V here |

- Fit 120 Ω across CAN H/L at each end of the bench bus. The board has a solder-bridge terminator for this.
- **Keep LV pin 7 (coil +12 V) unconnected** unless you mean to close a contactor.

## Web monitor: build and flash

Source: [`firmware/captur_bms_monitor/captur_bms_monitor.ino`](firmware/captur_bms_monitor/captur_bms_monitor.ino).

**What it does**

- Wakes the BMS with `0x0F5` and polls DIDs over UDS.
- Serves a web page showing:
    - all 68 cells, both modules and a 20-minute module voltage history;
    - temperatures, BMS state and limits;
    - frames seen on the bus.
- Has buttons to play the car-frame sequences (wake, drive, end drive, charge, end charge, keep-alive only, 0x376 toggle).
- Does a one-shot DID read.
- Only `22 xx xx` and `19 01 FF` can leave the board, and DID reads are limited to 0x9000–0x9FFF. It sends no writes, routines or DTC clears.

**Build and flash** (Arduino IDE 2.x; the Arduino CLI works the same way):

1. Install the board package **esp32 by Espressif Systems** (2.x or 3.x). No other libraries are needed.
2. Open the `firmware/captur_bms_monitor` folder and select the board **ESP32 Dev Module**.
3. Optional: put your home Wi-Fi in `HOME_SSID` / `HOME_PASS` at the top of the sketch. **Don't commit them.** You can also set them later on the web page.
4. Connect the DevKitC by USB and click Upload. If the upload stalls at "Connecting…", hold BOOT.
5. Open the Serial Monitor at 115200 baud to see the IP address.

```
arduino-cli core install esp32:esp32
arduino-cli compile --fqbn esp32:esp32:esp32 firmware/captur_bms_monitor
arduino-cli upload  --fqbn esp32:esp32:esp32 -p /dev/ttyUSB0 firmware/captur_bms_monitor
```

**Using it**

- **Wi-Fi:** the board joins your home Wi-Fi if one is set. Otherwise, or if it can't connect within 20 s, it starts its own access point, **BMS-MONITOR**, with default password **`bmsmonitor1`**. Change the password under Settings.
- **Page address:** <http://192.168.4.1> on the board's own network, or <http://bms-monitor.local> on your home network.
- **Endpoints:**

| Path | Purpose |
|---|---|
| `/` | web page |
| `/api` | live JSON |
| `/cfg` | settings, GET/POST |
| `/cmd?c=…` | commands: arm, disarm, reset, seq, t376, read |
| `/cells.csv` | cell voltages |

- **OTA updates:** after the first USB flash, later updates can go over Wi-Fi. Choose the network port `bms-monitor` in the Arduino IDE. OTA has no password, so only use it on a network you trust.
- **DTC reads:** while the monitor polls, the BMS ignores `19 02`, so unplug the monitor before running `dtc_list.py`.

**Charge supervisor (optional, off by default)**

Choose a spare GPIO under Settings to drive a relay or SSR in your charger's supply. The output switches off when:
- a module reaches its target voltage (default 120.0 V, hysteresis 0.5 V);
- any cell reaches 3.60 V or more, or 2.80 V or less;
- the temperature is outside 5–45 °C;
- the data goes stale.

Optional phone alerts go through an [ntfy.sh](https://ntfy.sh) topic. **It is a supervisor, not a protective device:** give the charger its own hard voltage limit.

## Laptop scripts

The scripts are in [`tools/`](tools). They need Python 3 and use the standard library only, over SocketCAN.

Bring the adapter up. It must not be in listen-only mode, or it can't transmit:

```
sudo ip link set can0 down
sudo ip link set can0 up type can bitrate 500000 listen-only off
```

| Script | What it does | Run |
|---|---|---|
| `send0f5_v2.py` | Sends the `0x0F5` keep-alive every 20 ms. That's all you need to wake the BMS. An optional argument sets the last byte (hex) | `python3 tools/send0f5_v2.py` |
| `sendzoe.py` | Sends the full Zoe-style car-frame set with counters and checksums. Type a letter and press Enter: `w` wake, `d` drive, `u` end drive, `c` charge, `x` end charge, `o` keep-alive only, `q` quit. Add `--minutes N` to send `0x376`, using N from DID 9261. Sends no UDS | `python3 tools/sendzoe.py selftest`, then `python3 tools/sendzoe.py run [--minutes N] [--iface can0]` |
| `uds.py` | ISO-TP/UDS helper used by the DTC scripts. From the command line it sends read-only requests only (`22`, `19`, `3E`, `10 01`) and refuses anything else | `python3 tools/uds.py 229001 229259` (hex, no spaces); `python3 tools/uds.py --sweep 9000 90FF` lists every DID in a range that answers |
| `dtc_list.py` | Read-only DTC list (`19 02 FF`). Pass the CSV to name each code | `python3 tools/dtc_list.py data/captur_bms_dtcs.csv` |
| `dtc_clear_WRITE_DO_NOT_RUN.py` | **A write:** clears all DTCs (`14 FF FF FF`). It saves a "before" list and only runs after you type `CLEAR`. Don't run it unless you mean to | `python3 tools/dtc_clear_WRITE_DO_NOT_RUN.py` |

- Run a keep-alive (`send0f5_v2.py`, `sendzoe.py` or the ESP32) in one terminal before any UDS read in another.
- In keep-alive-only mode, `sendzoe.py` sends `00 D0` in the last two `0x0F5` bytes. With the full frame set, it sends `7D 40`, as in the Zoe log.
- [`data/captur_bms_dtcs.csv`](data/captur_bms_dtcs.csv) lists every DTC seen on the bench pack, with its status before and after the interlock loops were closed.
- Offline tests (no hardware needed): `python3 -m pytest tests`.

## Repository layout

```
README.md                                  this page
firmware/captur_bms_monitor/               ESP32 web monitor (Arduino)
tools/                                     SocketCAN scripts (Python 3)
data/captur_bms_dtcs.csv                   DTCs seen on the bench pack
tests/                                     offline tests for the scripts
```

## Open questions

1. **Why the BMS never requests contactor closure** (91CA/91CB stay 0/0 in every mode, with HVIL open or closed). The likely cause is missing or invalid HECM and EVC/HEVC frames (E14081/E14087/E14381), but that isn't proven. The HECM frame IDs and the Captur-specific checksums are needed.
2. **Current decode.** 900D logged a raw value of 68955, which doesn't fit the 16-bit field definition. What `0x0F5` bytes 6–7 should carry is also unknown.
3. **Cell chemistry and voltage limits.** The per-cell maximum and minimum are not yet known.
4. **Pins 8 and 12.** Is this the cooling thermistor? The DTC 1B0715 (open) fits.
5. **Relay feedback polarity** (91D0/91DF/91F3) and the balancing counter's bit 31.
6. **Internal CAN L pin:** grey 14 or black 14.
7. **Precharge resistor value.**

## Related packs

None of these has been tested.

- **Renault Zoe Ph2 (ZE40/ZE50) LBC.** Same UDS addressing, DID layout and `0x0F5` keep-alive. High confidence that it's the same protocol family.
- **Other 1.2 kWh E-Tech full hybrids** (Clio, Arkana, Symbioz, Dacia Jogger/Duster). Probably the same LBC; part numbers not compared.
- **1.4 kWh E-Tech 160 and 1.7 kWh (Austral, Espace, Rafale).** Likely the same family. Low confidence.
- **Nissan Leaf LBC.** Different protocol (`0x79B`/`0x7BB`); not related.

To check a pack, read DIDs 9021–9066 for the cell count and compare its fields with the CanZE LBC list.

## Credits and sources

- **[CanZE](https://github.com/fesch/CanZE)** (GPL-3.0): the Zoe LBC field list. The DID names and scaling, and the DTC component and failure names in this repo, follow it, and it's why this repo is GPL-3.0.
- **[ljames28/Renault-Zoe-PH2-ZE50-Canbus-LBC-Information](https://github.com/ljames28/Renault-Zoe-PH2-ZE50-Canbus-LBC-Information)**: Zoe Ph2 HEV-CAN logs. The car-frame set, its checksum constants and the sequence timings were derived from them. That repository has no licence; no log data is copied here, only the frame layouts and values needed to talk to the pack.
- **[Jamie Jones (jamiejones85)](https://github.com/jamiejones85)**: the ESP32VWMITM CAN board used for the web monitor.
- Everything else (pinouts, wire colours, bench results, firmware and scripts) is original bench work on one pack.

## Licence

[GPL-3.0](LICENSE), covering the firmware, the scripts, the data and this documentation. No warranty. This is an HV traction battery: use it at your own risk.
