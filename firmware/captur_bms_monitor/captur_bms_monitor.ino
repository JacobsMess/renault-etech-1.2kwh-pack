/*
  Captur E-Tech BMS monitor  -  ESP32 firmware for Jamie Jones' ESP32 CAN bridge board

  What it does
    * Wakes the Renault LBC (BMS) with the 0x0F5 keep-alive and reads it over UDS (read-only).
    * Shows all 68 cells, the two 34-cell modules, temperatures and BMS status on a web page.
    * Optional charge supervisor: drives one GPIO (for a relay/SSR on your charger) and switches it
      OFF at a per-module target voltage, on any cell limit, on temperature, or if data goes stale.
    * Optional phone notification through ntfy.sh (needs the board to join your WiFi).

  Board (Jamie Jones ESP32VWMITM, hardware v1.0/v1.1)
    * ESP32 built-in CAN (TWAI):  RX = GPIO16, TX = GPIO17  -> this firmware talks to the BMS here
    * MCP2515 on SPI (CS 5, INT 27, SCK 18, MISO 19, MOSI 23) is NOT used by this firmware
    * No relay on the board: the charger output is an optional spare GPIO you choose in Settings

  Libraries: none beyond the ESP32 Arduino core (WiFi, WebServer, Preferences, HTTPClient,
  ESPmDNS, ArduinoOTA). Board package: "esp32 by Espressif" 2.x or 3.x, board "ESP32 Dev Module".

  SAFETY: the firmware sends no diagnostic writes, no routines, no DTC clears - only service 0x22
  reads and a 0x19 01 DTC count. It is a supervisor, NOT a protective device. Give the charger its
  own hard voltage limit.
*/

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <ArduinoOTA.h>
#include "driver/twai.h"

// ------------------------------------------------------------------ pins / constants
#define CAN_RX_PIN 16
#define CAN_TX_PIN 17
#define LED_PIN 2

// Optional: your home WiFi. If set, the board joins it on first boot (no need to use its own network).
// You can also enter it later on the Settings section of the web page.
#define HOME_SSID ""
#define HOME_PASS ""

static const uint32_t UDS_REQ_ID  = 0x18DADBF1;   // tester -> LBC (29-bit)
static const uint32_t UDS_RESP_ID = 0x18DAF1DB;   // LBC -> tester
static const int N_CELLS = 68;
static const int CELLS_PER_MODULE = 34;

// ------------------------------------------------------------------ settings (stored in flash)
struct Settings {
  String apSsid = "BMS-MONITOR";
  String apPass = "bmsmonitor1";      // min 8 characters
  String staSsid = "";
  String staPass = "";
  float  targetV = 120.0f;            // per-module stop voltage
  float  hystV   = 0.5f;              // must fall this far below target before re-arming is allowed
  float  cellMaxV = 3.60f;            // any cell at/above -> FAULT
  float  cellMinV = 2.80f;            // any cell at/below -> FAULT
  float  tMin = 5.0f;                 // deg C, charging not allowed below
  float  tMax = 45.0f;                // deg C, charging not allowed above
  int    maskMods = 0;                // 0 = both modules count, 1 = module A only, 2 = module B only
  int    outPin = -1;                 // GPIO for the charger relay, -1 = none
  int    outActiveHigh = 1;
  String ntfy = "";                   // ntfy.sh topic, empty = off
} cfg;

Preferences prefs;

// ---- types (defined before any function so the Arduino IDE 1.x prototype generator can see them)
struct Pt {
  uint16_t did;
  uint8_t  grp;        // 0 = every sweep, 1 = every 10th sweep
  uint8_t  state;      // 0 never read, 1 ok, 2 unsupported
  uint8_t  nrc;        // count of "out of range" answers
  uint8_t  len;        // data bytes in last answer
  uint32_t raw;        // big-endian value of the first 4 data bytes
  uint32_t t;          // millis() of last good answer
};

struct Veh { uint8_t seg0, seg1, seg5, seg7, s440, relay, ctype; };
enum { F_SEG0 = 1, F_SEG1 = 2, F_SEG5 = 4, F_SEG7 = 8, F_S440 = 16, F_RELAY = 32, F_CTYPE = 64 };
struct Step { uint16_t t; uint8_t f; Veh v; };
enum UState { U_IDLE, U_WAIT_FIRST, U_WAIT_CF };
enum ChgState { C_DISARMED = 0, C_CHARGING, C_DONE, C_FAULT, C_STALE };


void loadCfg() {
  prefs.begin("bmsmon", true);
  cfg.apSsid = prefs.getString("apSsid", cfg.apSsid);
  cfg.apPass = prefs.getString("apPass", cfg.apPass);
  cfg.staSsid = prefs.getString("staSsid", HOME_SSID);
  cfg.staPass = prefs.getString("staPass", HOME_PASS);
  cfg.targetV = prefs.getFloat("targetV", cfg.targetV);
  cfg.hystV = prefs.getFloat("hystV", cfg.hystV);
  cfg.cellMaxV = prefs.getFloat("cellMaxV", cfg.cellMaxV);
  cfg.cellMinV = prefs.getFloat("cellMinV", cfg.cellMinV);
  cfg.tMin = prefs.getFloat("tMin", cfg.tMin);
  cfg.tMax = prefs.getFloat("tMax", cfg.tMax);
  cfg.maskMods = prefs.getInt("maskMods", 0);
  cfg.outPin = prefs.getInt("outPin", -1);
  cfg.outActiveHigh = prefs.getInt("outHigh", 1);
  cfg.ntfy = prefs.getString("ntfy", "");
  prefs.end();
  if (cfg.apPass.length() < 8) cfg.apPass = "bmsmonitor1";
}

void saveCfg() {
  prefs.begin("bmsmon", false);
  prefs.putString("apSsid", cfg.apSsid);
  prefs.putString("apPass", cfg.apPass);
  prefs.putString("staSsid", cfg.staSsid);
  prefs.putString("staPass", cfg.staPass);
  prefs.putFloat("targetV", cfg.targetV);
  prefs.putFloat("hystV", cfg.hystV);
  prefs.putFloat("cellMaxV", cfg.cellMaxV);
  prefs.putFloat("cellMinV", cfg.cellMinV);
  prefs.putFloat("tMin", cfg.tMin);
  prefs.putFloat("tMax", cfg.tMax);
  prefs.putInt("maskMods", cfg.maskMods);
  prefs.putInt("outPin", cfg.outPin);
  prefs.putInt("outHigh", cfg.outActiveHigh);
  prefs.putString("ntfy", cfg.ntfy);
  prefs.end();
}

// ------------------------------------------------------------------ data model

static const int MAXPT = 170;
Pt pts[MAXPT];
int nPts = 0;
int cellIdx[N_CELLS];

uint8_t balBytes[32];
uint8_t balLen = 0;
uint32_t balT = 0;
uint8_t dtcRaw[16];
uint8_t dtcLen = 0;
uint32_t dtcT = 0;

void addPt(uint16_t did, uint8_t grp) {
  if (nPts >= MAXPT) return;
  pts[nPts].did = did; pts[nPts].grp = grp; pts[nPts].state = 0; pts[nPts].nrc = 0;
  pts[nPts].len = 0; pts[nPts].raw = 0; pts[nPts].t = 0;
  nPts++;
}

Pt* findPt(uint16_t did) {
  for (int i = 0; i < nPts; i++) if (pts[i].did == did) return &pts[i];
  return nullptr;
}

void buildTable() {
  int c = 0;
  for (uint16_t d = 0x9021; d <= 0x9066; d++) {
    if (d == 0x9040 || d == 0x9060) continue;           // "DIDs supported" bitmaps
    cellIdx[c++] = nPts;
    addPt(d, 0);
  }
  static const uint16_t fast[] = {0x9005, 0x9006, 0x9007, 0x9008, 0x9009, 0x900A, 0x9259, 0x91CA, 0x91CB,
                                  0x901A, 0x91F6, 0x91F7, 0x9131, 0x9132, 0x9133, 0x9134, 0x9012, 0x9013,
                                  0x9014, 0x900D};
  static const uint16_t slow[] = {0x9001, 0x9002, 0x9003, 0x9011, 0x900C, 0x900E, 0x900F, 0x9018, 0x9019,
                                  0x9129, 0x912F, 0x91CC, 0x91D0, 0x91DF, 0x91F3, 0x91B7, 0x91B9, 0x91BA,
                                  0x91BC, 0x91BD, 0x91C6, 0x91C7, 0x91C8, 0x91C9, 0x912E, 0x9261, 0x9281,
                                  0x924F, 0x9250, 0x9251, 0x9252, 0x9262, 0x9263, 0x91C1, 0x91CF};
  for (unsigned i = 0; i < sizeof(fast) / sizeof(fast[0]); i++) addPt(fast[i], 0);
  for (unsigned i = 0; i < sizeof(slow) / sizeof(slow[0]); i++) addPt(slow[i], 1);
  addPt(0x912B, 1);                                     // balancing switches (32 bytes, multi-frame)
}

// value helpers (valid = answered within the last 15 s)
bool valid(const Pt* p, uint32_t maxAge = 15000) {
  return p && p->state == 1 && (millis() - p->t) < maxAge;
}
bool getRaw(uint16_t did, uint32_t& out, uint32_t maxAge = 15000) {
  Pt* p = findPt(did);
  if (!valid(p, maxAge)) return false;
  out = p->raw;
  return true;
}

// ------------------------------------------------------------------ shared status
volatile bool     carFull = false;      // false = 0x0F5 keep-alive only; true = full car frame set
volatile bool     send376on = false;    // also send the vehicle time frame (needs DID 9261 read first)
volatile uint8_t  seqReq = 0;           // 1 wake, 2 drive, 3 end drive, 4 charge, 5 end charge, 6 keep-alive only
const char*       seqName = "keep-alive only";

// car-side state that the sequences change (values copied from real Zoe logs)
Veh veh = {0xC1, 0x40, 0x00, 0xE0, 0x32, 0x9F, 0x1F};
// ignition-on / wake handshake, ~2.2 s
const Step SEQ_WAKE[] = {
  {0,    0x7F, {0xC1, 0x40, 0xFE, 0x20, 0x32, 0x9F, 0x1F}},
  {100,  F_SEG7, {0, 0, 0, 0xFF, 0, 0, 0}},
  {200,  F_SEG5 | F_SEG7, {0, 0, 0x00, 0xE0, 0, 0, 0}},
  {1400, F_S440, {0, 0, 0, 0, 0x33, 0, 0}},
  {1700, F_RELAY, {0, 0, 0, 0, 0, 0x1F, 0}},
  {2100, F_S440 | F_SEG7, {0, 0, 0, 0xE3, 0x31, 0, 0}},
  {2200, F_SEG1, {0, 0x80, 0, 0, 0, 0, 0}},
};
// driving request (4CE = 7F)
const Step SEQ_DRIVE[] = {
  {0,   F_SEG5, {0, 0, 0x01, 0, 0, 0, 0}},
  {600, F_SEG0, {0xC2, 0, 0, 0, 0, 0, 0}},
  {800, F_CTYPE, {0, 0, 0, 0, 0, 0, 0x7F}},
};
const Step SEQ_UNDRIVE[] = {
  {0,   F_SEG0 | F_SEG5, {0xC1, 0, 0x00, 0, 0, 0, 0}},
  {100, F_CTYPE, {0, 0, 0, 0, 0, 0, 0x1F}},
};
// charge handshake, ~10 s, ends with 4CE = 5F (non-isolated charge)
const Step SEQ_CHARGE[] = {
  {0,    F_S440, {0, 0, 0, 0, 0x39, 0, 0}},
  {100,  F_SEG7, {0, 0, 0, 0xD3, 0, 0, 0}},
  {4900, F_SEG7, {0, 0, 0, 0xCB, 0, 0, 0}},
  {9600, F_S440 | F_CTYPE, {0, 0, 0, 0, 0x31, 0, 0x5F}},
};
const Step SEQ_UNCHARGE[] = {
  {0,    F_SEG7, {0, 0, 0, 0xD3, 0, 0, 0}},
  {1500, F_SEG7 | F_CTYPE, {0, 0, 0, 0xE3, 0, 0, 0x1F}},
};
const Step* seqSteps = nullptr;
int seqN = 0, seqIdx = 0;
uint32_t seqT0 = 0;

void seqStart(const Step* st, int n, const char* name) {
  seqSteps = st; seqN = n; seqIdx = 0; seqT0 = millis(); seqName = name;
}
void seqTick(uint32_t now) {
  uint8_t r = seqReq;
  if (r) {
    seqReq = 0;
    if (r == 6) { carFull = false; seqSteps = nullptr; seqN = 0; seqName = "keep-alive only"; }
    else if (r == 1) { carFull = true; veh = {0xC1, 0x40, 0x00, 0xE0, 0x32, 0x9F, 0x1F}; seqStart(SEQ_WAKE, 7, "wake (ignition on)"); }
    else if (carFull) {
      if (r == 2) seqStart(SEQ_DRIVE, 3, "drive request");
      else if (r == 3) seqStart(SEQ_UNDRIVE, 2, "end drive request");
      else if (r == 4) seqStart(SEQ_CHARGE, 4, "charge handshake");
      else if (r == 5) seqStart(SEQ_UNCHARGE, 2, "end charge");
    }
  }
  while (seqSteps && seqIdx < seqN && (now - seqT0) >= seqSteps[seqIdx].t) {
    const Step& st = seqSteps[seqIdx++];
    if (st.f & F_SEG0) veh.seg0 = st.v.seg0;
    if (st.f & F_SEG1) veh.seg1 = st.v.seg1;
    if (st.f & F_SEG5) veh.seg5 = st.v.seg5;
    if (st.f & F_SEG7) veh.seg7 = st.v.seg7;
    if (st.f & F_S440) veh.s440 = st.v.s440;
    if (st.f & F_RELAY) veh.relay = st.v.relay;
    if (st.f & F_CTYPE) veh.ctype = st.v.ctype;
  }
}
volatile bool     online = false;       // BMS answering UDS
volatile uint32_t lastAnswerMs = 0;
volatile uint32_t udsOk = 0, udsFail = 0, txCount = 0, rxCount = 0;
volatile uint32_t sweeps = 0;
volatile uint32_t sweepMs = 0;
volatile int      busState = 0;

struct Seen { uint32_t id; bool ext; uint32_t n; uint32_t nlast; uint32_t rate; uint32_t t; uint8_t len; uint8_t d[8]; };
static const int MAXSEEN = 48;
Seen seen[MAXSEEN];
int nSeen = 0;

// one-shot read tool
volatile bool osPending = false;
volatile uint16_t osDid = 0;
String osResult = "";
volatile uint32_t osT = 0;

// charge supervisor
const char* chgName[] = {"DISARMED", "CHARGING", "DONE", "FAULT", "STALE DATA"};
volatile uint8_t  chgState = C_DISARMED;
volatile bool     armReq = false, disarmReq = false, resetReq = false;
String chgReason = "disarmed";
volatile bool     outOn = false;
uint32_t freshSince = 0;
uint32_t rebootAt = 0;
volatile uint8_t  notifyPending = 0;      // 1 = send chg state
String notifyText = "";

// ------------------------------------------------------------------ CAN helpers
bool canTx(uint32_t id, bool ext, const uint8_t* d, uint8_t len) {
  twai_message_t m;
  memset(&m, 0, sizeof(m));
  m.identifier = id;
  m.extd = ext ? 1 : 0;
  m.data_length_code = len;
  memcpy(m.data, d, len);
  esp_err_t e = twai_transmit(&m, 0);
  if (e == ESP_OK) txCount = txCount + 1;
  return e == ESP_OK;
}

uint8_t crc8(const uint8_t* data, int n, uint8_t xorOut) {
  uint8_t c = 0;
  for (int i = 0; i < n; i++) {
    c ^= data[i];
    for (int k = 0; k < 8; k++) c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x1D) : (uint8_t)(c << 1);
  }
  return c ^ xorOut;
}

// ---- vehicle frames (verified against real Zoe Ph2 logs)
void send0F5(uint8_t n, uint8_t cur1, uint8_t cur2) {
  uint8_t b[8] = {0x7D, (uint8_t)(n & 0xF), 0, 0xFF, 0xD7, 0xF8, cur1, cur2};
  uint8_t t[7] = {b[0], b[1], b[3], b[4], b[5], b[6], b[7]};
  b[2] = crc8(t, 7, 0x16);
  canTx(0x0F5, false, b, 8);
}
void send0EE(uint8_t n) {
  uint8_t b[8] = {0x32, 0x03, 0x20, 0xAA, 0x00, 0x00, (uint8_t)(n & 0xF), 0};
  b[7] = crc8(b, 7, 0xAC);
  canTx(0x0EE, false, b, 8);
}
void send133(uint8_t n) {
  uint8_t b[8] = {0x00, 0x7F, (uint8_t)((n & 0xF) << 2), 0, 0x00, 0x03, 0x00, 0x00};
  uint8_t t[7] = {b[0], b[1], b[2], b[4], b[5], b[6], b[7]};
  b[3] = crc8(t, 7, 0x4E);
  canTx(0x133, false, b, 8);
}
void send440(uint8_t n) {
  uint8_t b[8] = {0x00, veh.s440, 0, (uint8_t)((n & 0xF) << 4), veh.relay, 0xFE, 0xFF, 0x70};
  uint8_t t[7] = {b[0], b[1], b[3], b[4], b[5], b[6], b[7]};
  b[2] = crc8(t, 7, 0xAB);
  canTx(0x440, false, b, 8);
}
void send4CE(uint8_t n, uint8_t type) {
  uint8_t b[8] = {type, 0xFF, 0xFF, 0xFF, 0xDF, 0xFF, (uint8_t)(0xE0 | (n & 0xF)), 0};
  b[7] = crc8(b, 7, 0x0A);
  canTx(0x4CE, false, b, 8);
}
void send4FB(uint8_t n) {
  uint8_t b[6] = {(uint8_t)(0x80 | (n & 0xF)), 0x00, 0x04, 0x00, 0x00, 0};
  uint8_t t[7] = {b[0], b[1], b[2], b[3], b[4], 0, 0};
  b[5] = crc8(t, 7, 0x82);
  canTx(0x4FB, false, b, 6);
}
void send373(bool flip) {
  uint8_t a = flip ? 0x5D : 0xB2, c = flip ? 0xB2 : 0x5D;
  uint8_t b[8] = {veh.seg0, veh.seg1, a, c, 0x00, veh.seg5, 0xFF, veh.seg7};
  canTx(0x373, false, b, 8);
}
void send376(uint32_t minutes) {
  uint32_t y = minutes / (255UL * 255UL), rem = minutes % (255UL * 255UL);
  uint8_t b[8] = {(uint8_t)y, (uint8_t)(rem / 255), (uint8_t)(rem % 255), 0x03, 0xF9, 0x3F, 0x4A, 0x60};
  canTx(0x376, false, b, 8);
}

// ------------------------------------------------------------------ UDS client (read-only)
UState uState = U_IDLE;
uint8_t uBuf[64];
int uTotal = 0, uGot = 0;
uint8_t uSeq = 1;
uint32_t uDeadline = 0;
uint8_t uReq[3];
uint8_t uReqLen = 0;
bool uIsOneShot = false;
int uPt = -1;
uint8_t consecFail = 0;
uint32_t nextSend = 0;
int scanPos = 0;
bool dtcDue = false;

// Only these requests can ever leave the board: 22 xx xx (read data) and 19 01 FF (DTC count).
bool udsAllowed(const uint8_t* p, uint8_t n) {
  if (n == 3 && p[0] == 0x22) return true;
  if (n == 3 && p[0] == 0x19 && p[1] == 0x01 && p[2] == 0xFF) return true;
  return false;
}

bool udsSend(const uint8_t* p, uint8_t n) {
  if (!udsAllowed(p, n)) return false;
  uint8_t f[8] = {n, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA};
  memcpy(&f[1], p, n);
  memcpy(uReq, p, n);
  uReqLen = n;
  return canTx(UDS_REQ_ID, true, f, 8);
}

void storeAnswer() {
  // uBuf[0..uTotal-1] holds the complete UDS message
  if (uTotal >= 3 && uBuf[0] == 0x62) {
    uint16_t did = ((uint16_t)uBuf[1] << 8) | uBuf[2];
    int dl = uTotal - 3;
    Pt* p = findPt(did);
    if (p) {
      uint32_t r = 0;
      for (int i = 0; i < dl && i < 4; i++) r = (r << 8) | uBuf[3 + i];
      p->raw = r; p->len = dl > 255 ? 255 : dl; p->state = 1; p->nrc = 0; p->t = millis();
      if (did == 0x912B) {
        balLen = dl > 32 ? 32 : dl;
        memcpy(balBytes, &uBuf[3], balLen);
        balT = millis();
      }
    }
    if (uIsOneShot) {
      String s; s.reserve(uTotal * 3 + 8);
      for (int i = 0; i < uTotal; i++) { char h[4]; snprintf(h, sizeof(h), "%02X ", uBuf[i]); s += h; }
      osResult = s; osT = millis(); osPending = false;
    }
    udsOk = udsOk + 1; consecFail = 0; online = true; lastAnswerMs = millis();
  } else if (uTotal >= 2 && uBuf[0] == 0x59) {
    dtcLen = uTotal > 16 ? 16 : uTotal;
    memcpy(dtcRaw, uBuf, dtcLen);
    dtcT = millis();
    udsOk = udsOk + 1; consecFail = 0; online = true; lastAnswerMs = millis();
  }
}

void udsFinishFail(const char* why) {
  udsFail = udsFail + 1;
  if (consecFail < 255) consecFail++;
  if (consecFail >= 4) online = false;
  if (uIsOneShot) {
    osResult = String("no answer (") + why + ")";
    osT = millis(); osPending = false;
  }
}

void udsRx(const twai_message_t& m) {
  if (uState == U_IDLE || m.data_length_code < 1) return;
  uint8_t pci = m.data[0] >> 4;
  if (uState == U_WAIT_FIRST) {
    if (pci == 0) {                                   // single frame
      int len = m.data[0] & 0xF;
      if (len > 7) return;
      if (len >= 3 && m.data[1] == 0x7F && m.data[3] == 0x78) { uDeadline = millis() + 3000; return; }
      memcpy(uBuf, &m.data[1], len); uTotal = len;
      if (len >= 3 && uBuf[0] == 0x7F) {              // negative response
        if (uPt >= 0 && uBuf[2] == 0x31) { if (++pts[uPt].nrc >= 3) pts[uPt].state = 2; }
        if (uIsOneShot) {
          String s; for (int i = 0; i < len; i++) { char h[4]; snprintf(h, sizeof(h), "%02X ", uBuf[i]); s += h; }
          osResult = "negative: " + s; osT = millis(); osPending = false;
        }
        consecFail = 0; online = true; lastAnswerMs = millis();   // the BMS is alive, it just said no
      } else {
        storeAnswer();
      }
      uState = U_IDLE;
    } else if (pci == 1) {                            // first frame of a long answer
      uTotal = ((m.data[0] & 0xF) << 8) | m.data[1];
      if (uTotal > (int)sizeof(uBuf)) uTotal = sizeof(uBuf);
      int n = 6; if (n > uTotal) n = uTotal;
      memcpy(uBuf, &m.data[2], n); uGot = n; uSeq = 1;
      uint8_t fc[8] = {0x30, 0x00, 0x00, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA};
      canTx(UDS_REQ_ID, true, fc, 8);
      uState = U_WAIT_CF; uDeadline = millis() + 200;
    }
  } else if (uState == U_WAIT_CF) {
    if (pci != 2 || (m.data[0] & 0xF) != (uSeq & 0xF)) return;
    int n = uTotal - uGot; if (n > 7) n = 7;
    memcpy(&uBuf[uGot], &m.data[1], n); uGot += n; uSeq++;
    uDeadline = millis() + 200;
    if (uGot >= uTotal) { storeAnswer(); uState = U_IDLE; }
  }
}

// choose the next DID to ask for; returns false if nothing to do
bool pickNext(int& idx, bool& isDtc) {
  isDtc = false;
  for (int tries = 0; tries <= nPts + 1; tries++) {
    if (scanPos >= nPts) {
      scanPos = 0; sweeps = sweeps + 1;
      sweepMs = millis();
      if (sweeps % 10 == 0) dtcDue = true;
      if (dtcDue) { dtcDue = false; isDtc = true; idx = -1; return true; }
    }
    Pt& p = pts[scanPos];
    int i = scanPos++;
    if (p.state == 2) continue;
    if (p.grp == 1 && (sweeps % 10) != 0) continue;
    idx = i; return true;
  }
  return false;
}

void udsTick() {
  uint32_t now = millis();
  if (uState != U_IDLE) {
    if ((int32_t)(now - uDeadline) > 0) { udsFinishFail(uState == U_WAIT_FIRST ? "timeout" : "multi-frame timeout"); uState = U_IDLE; }
    return;
  }
  if ((int32_t)(now - nextSend) < 0) return;
  uint8_t req[3];
  uIsOneShot = false; uPt = -1;
  if (osPending) {
    req[0] = 0x22; req[1] = osDid >> 8; req[2] = osDid & 0xFF;
    uIsOneShot = true;
    uPt = -1;
    for (int i = 0; i < nPts; i++) if (pts[i].did == osDid) uPt = i;
  } else if (!online && consecFail >= 4) {
    // BMS silent: probe gently once a second with a harmless read
    req[0] = 0x22; req[1] = 0x92; req[2] = 0x59;
    nextSend = now + 1000;
    uPt = findPt(0x9259) - pts;
  } else {
    int idx; bool isDtc;
    if (!pickNext(idx, isDtc)) return;
    if (isDtc) { req[0] = 0x19; req[1] = 0x01; req[2] = 0xFF; }
    else { req[0] = 0x22; req[1] = pts[idx].did >> 8; req[2] = pts[idx].did & 0xFF; uPt = idx; }
  }
  if (udsSend(req, 3)) {
    uState = U_WAIT_FIRST; uDeadline = now + (online ? 150 : 400);
  }
  if (nextSend < now + 3) nextSend = now + 3;
}

// ------------------------------------------------------------------ charge supervisor
float cellV(int i) { Pt* p = &pts[cellIdx[i]]; return p->raw / 1024.0f; }
bool cellOk(int i) { return valid(&pts[cellIdx[i]], 10000); }

struct Calc {
  bool fresh;
  float modV[2], modMin[2], modMax[2];
  float cMin, cMax;
  int iMin, iMax;
  bool tOk; float tLo, tHi;
} calc;

void computeCalc() {
  Calc c; memset(&c, 0, sizeof(c));
  c.fresh = true; c.cMin = 99; c.cMax = -99; c.iMin = c.iMax = 0;
  for (int m = 0; m < 2; m++) { c.modV[m] = 0; c.modMin[m] = 99; c.modMax[m] = -99; }
  for (int i = 0; i < N_CELLS; i++) {
    if (!cellOk(i)) { c.fresh = false; continue; }
    float v = cellV(i);
    int m = i / CELLS_PER_MODULE;
    c.modV[m] += v;
    if (v < c.modMin[m]) c.modMin[m] = v;
    if (v > c.modMax[m]) c.modMax[m] = v;
    if (v < c.cMin) { c.cMin = v; c.iMin = i; }
    if (v > c.cMax) { c.cMax = v; c.iMax = i; }
  }
  c.tLo = 99; c.tHi = -99; c.tOk = false;
  static const uint16_t tdid[4] = {0x9131, 0x9132, 0x9133, 0x9134};
  for (int k = 0; k < 4; k++) {
    uint32_t r;
    if (getRaw(tdid[k], r, 15000)) {
      float t = ((int)r - 640) / 16.0f;
      c.tOk = true;
      if (t < c.tLo) c.tLo = t;
      if (t > c.tHi) c.tHi = t;
    }
  }
  calc = c;
}

void setOutput(bool on) {
  outOn = on;
  if (cfg.outPin >= 0) digitalWrite(cfg.outPin, (on == (cfg.outActiveHigh != 0)) ? HIGH : LOW);
}

void notify(const String& s) { notifyText = s; notifyPending = 1; }

void setChg(uint8_t st, const String& why) {
  if (st != chgState) {
    chgState = st;
    notify(String("BMS monitor: ") + chgName[st] + " - " + why);
  }
  chgReason = why;
}

void supervisorTick() {
  computeCalc();
  uint32_t now = millis();
  bool fresh = calc.fresh && online;
  if (fresh) { if (freshSince == 0) freshSince = now; } else freshSince = 0;

  // module voltage(s) that decide the stop
  bool useA = cfg.maskMods != 2, useB = cfg.maskMods != 1;
  float vDecide = 0;
  if (useA && calc.modV[0] > vDecide) vDecide = calc.modV[0];
  if (useB && calc.modV[1] > vDecide) vDecide = calc.modV[1];

  String fault = "";
  if (calc.fresh) {
    if (calc.cMax >= cfg.cellMaxV) fault = String("cell ") + (calc.iMax + 1) + " at " + String(calc.cMax, 3) + " V";
    else if (calc.cMin <= cfg.cellMinV) fault = String("cell ") + (calc.iMin + 1) + " low " + String(calc.cMin, 3) + " V";
    else if (calc.tOk && calc.tHi > cfg.tMax) fault = String("temperature ") + String(calc.tHi, 1) + " C too high";
    else if (calc.tOk && calc.tLo < cfg.tMin) fault = String("temperature ") + String(calc.tLo, 1) + " C too low";
  }

  if (resetReq) {
    resetReq = false;
    if (chgState == C_FAULT || chgState == C_DONE || chgState == C_STALE) setChg(C_DISARMED, "reset by user");
  }
  if (disarmReq) { disarmReq = false; setChg(C_DISARMED, "disarmed by user"); }

  if (fault.length() && chgState != C_DISARMED && chgState != C_FAULT) setChg(C_FAULT, fault);

  switch (chgState) {
    case C_DISARMED:
      if (armReq) {
        armReq = false;
        if (!fresh) setChg(C_DISARMED, "cannot arm: BMS data not fresh");
        else if (fault.length()) setChg(C_FAULT, fault);
        else if (vDecide >= cfg.targetV) setChg(C_DONE, String("already at target (") + String(vDecide, 1) + " V)");
        else setChg(C_CHARGING, "armed");
      }
      break;
    case C_CHARGING:
      if (!fresh) setChg(C_STALE, "BMS data stale - output off");
      else if (vDecide >= cfg.targetV) setChg(C_DONE, String("target reached: ") + String(vDecide, 2) + " V");
      else chgReason = String("module max ") + String(vDecide, 2) + " V of " + String(cfg.targetV, 1) + " V";
      break;
    case C_STALE:
      if (fresh && (now - freshSince) > 10000) setChg(C_DISARMED, "data back - press ARM to resume");
      break;
    default: break;
  }
  armReq = false;
  // the output is only ever on in CHARGING, with fresh data
  setOutput(chgState == C_CHARGING && fresh);
}

// ------------------------------------------------------------------ CAN task
uint8_t n10 = 0, n100 = 0;
uint32_t t10 = 0, t20 = 0, t100 = 0, t1000 = 0, tSup = 0;
uint32_t minutesBase = 0, minutesStart = 0;
bool minutesValid = false;

void canInit() {
  twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT((gpio_num_t)CAN_TX_PIN, (gpio_num_t)CAN_RX_PIN, TWAI_MODE_NORMAL);
  g.tx_queue_len = 32;
  g.rx_queue_len = 64;
  twai_timing_config_t t = TWAI_TIMING_CONFIG_500KBITS();
  twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();
  if (twai_driver_install(&g, &t, &f) == ESP_OK) twai_start();
}

void noteFrame(const twai_message_t& m) {
  rxCount = rxCount + 1;
  if (m.extd && m.identifier == UDS_RESP_ID) return;
  int k = -1;
  for (int i = 0; i < nSeen; i++) if (seen[i].id == m.identifier && seen[i].ext == (m.extd != 0)) { k = i; break; }
  if (k < 0) {
    if (nSeen >= MAXSEEN) return;
    k = nSeen++;
    seen[k].id = m.identifier; seen[k].ext = m.extd; seen[k].n = 0; seen[k].nlast = 0; seen[k].rate = 0;
  }
  seen[k].n++; seen[k].t = millis(); seen[k].len = m.data_length_code;
  memcpy(seen[k].d, m.data, 8);
}

void carFrames(uint32_t now) {
  seqTick(now);
  if (!carFull) {
    if ((int32_t)(now - t20) >= 0) {                       // proven keep-alive: 0F5 every 20 ms
      send0F5(n10++, 0x00, 0xD0);
      t20 += 20;
      if ((int32_t)(now - t20) > 100) t20 = now + 20;
    }
    return;
  }
  if ((int32_t)(now - t10) >= 0) {
    send0F5(n10, 0x7D, 0x40); send0EE(n10); send133(n10);
    n10++;
    t10 += 10;
    if ((int32_t)(now - t10) > 100) t10 = now + 10;
  }
  if ((int32_t)(now - t100) >= 0) {
    send373(((n100 / 4) % 2) == 0);
    uint8_t s375[8] = {0x02, 0x28, 0x00, 0x7F, 0xF2, 0x64, 0xFF, 0xFF};
    canTx(0x375, false, s375, 8);
    if (send376on && minutesValid) send376(minutesBase + (now - minutesStart) / 60000UL);
    send440(n100);
    send4CE(n100, veh.ctype);
    send4FB(n100);
    n100++;
    t100 += 100;
    if ((int32_t)(now - t100) > 500) t100 = now + 100;
  }
  if ((int32_t)(now - t1000) >= 0) {
    uint8_t a[4] = {0x16, 0x44, 0x90, 0x8F}, b[3] = {0, 0, 0};
    canTx(0x5F8, false, a, 4);
    canTx(0x6BF, false, b, 3);
    t1000 += 1000;
    if ((int32_t)(now - t1000) > 2000) t1000 = now + 1000;
  }
}

void canTask(void*) {
  canInit();
  uint32_t now = millis();
  t10 = t20 = t100 = t1000 = tSup = now;
  uint32_t tSec = now;
  for (;;) {
    now = millis();
    // receive
    twai_message_t m;
    int guard = 0;
    while (guard++ < 40 && twai_receive(&m, 0) == ESP_OK) {
      noteFrame(m);
      if (m.extd && m.identifier == UDS_RESP_ID) udsRx(m);
    }
    carFrames(now);
    udsTick();

    // capture the BMS's saved vehicle time (DID 9261, minutes) once, for the 0x376 frame
    if (!minutesValid) {
      uint32_t r;
      if (getRaw(0x9261, r, 60000) && r > 0) { minutesBase = r; minutesStart = millis(); minutesValid = true; }
    }

    if ((int32_t)(now - tSup) >= 0) { supervisorTick(); tSup = now + 500; }

    if ((int32_t)(now - tSec) >= 1000) {
      tSec = now;
      twai_status_info_t st;
      if (twai_get_status_info(&st) == ESP_OK) {
        busState = st.state;
        if (st.state == TWAI_STATE_BUS_OFF) twai_initiate_recovery();
        else if (st.state == TWAI_STATE_STOPPED) twai_start();
      }
      for (int i = 0; i < nSeen; i++) { seen[i].rate = seen[i].n - seen[i].nlast; seen[i].nlast = seen[i].n; }
    }
    vTaskDelay(1);
  }
}

// ------------------------------------------------------------------ web
extern const char PAGE[] PROGMEM;
WebServer server(80);

String hexLine(const uint8_t* d, int n) {
  String s; s.reserve(n * 2 + 1);
  for (int i = 0; i < n; i++) { char h[3]; snprintf(h, sizeof(h), "%02X", d[i]); s += h; }
  return s;
}

// scaled value or null
String jv(uint16_t did, float scale, float offset, int dec, uint32_t maxAge = 15000) {
  uint32_t r;
  if (!getRaw(did, r, maxAge)) return "null";
  return String(((float)r - offset) * scale, dec);
}
String jraw(uint16_t did) {
  uint32_t r;
  if (!getRaw(did, r)) return "null";
  return String(r);
}

void handleApi() {
  String j; j.reserve(7000);
  uint32_t now = millis();
  j += "{\"up\":" + String(now / 1000);
  j += ",\"online\":" + String(online ? "true" : "false");
  j += ",\"age\":" + String(online ? (now - lastAnswerMs) : 99999);
  j += ",\"carFull\":" + String(carFull ? "true" : "false") + ",\"seq\":\"" + String(seqName) + "\",\"s376\":" + String(send376on ? "true" : "false");
  j += ",\"veh\":{\"ctype\":" + String(veh.ctype) + ",\"seg7\":" + String(veh.seg7) + ",\"s440\":" + String(veh.s440) + ",\"relay\":" + String(veh.relay) + ",\"seg0\":" + String(veh.seg0) + ",\"seg1\":" + String(veh.seg1) + ",\"seg5\":" + String(veh.seg5) + "}";
  j += ",\"minutesValid\":" + String(minutesValid ? "true" : "false");
  j += ",\"can\":{\"state\":" + String(busState) + ",\"rx\":" + String(rxCount) + ",\"tx\":" + String(txCount) +
       ",\"udsOk\":" + String(udsOk) + ",\"udsFail\":" + String(udsFail) + ",\"sweeps\":" + String(sweeps) + "}";

  j += ",\"cells\":[";
  for (int i = 0; i < N_CELLS; i++) {
    if (i) j += ",";
    j += cellOk(i) ? String((int)(pts[cellIdx[i]].raw * 1000.0f / 1024.0f + 0.5f)) : String("null");
  }
  j += "]";

  j += ",\"mods\":[";
  for (int m = 0; m < 2; m++) {
    if (m) j += ",";
    if (calc.fresh) j += "{\"v\":" + String(calc.modV[m], 3) + ",\"min\":" + String(calc.modMin[m], 3) +
                          ",\"max\":" + String(calc.modMax[m], 3) + "}";
    else j += "null";
  }
  j += "]";

  j += ",\"bal\":\"" + (balLen ? hexLine(balBytes, balLen) : String("")) + "\"";
  j += ",\"balAge\":" + String(balLen ? (now - balT) : 0);
  j += ",\"temps\":[" + jv(0x9131, 0.0625f, 640, 1) + "," + jv(0x9132, 0.0625f, 640, 1) + "," +
       jv(0x9133, 0.0625f, 640, 1) + "," + jv(0x9134, 0.0625f, 640, 1) + "]";
  j += ",\"tavg\":" + jv(0x9012, 0.0625f, 640, 1) + ",\"tmin\":" + jv(0x9013, 0.0625f, 640, 1) +
       ",\"tmax\":" + jv(0x9014, 0.0625f, 640, 1);
  j += ",\"pack\":{\"v\":" + jv(0x9005, 0.1f, 0, 1) + ",\"sum\":" + jv(0x9006, 1.0f / 1024, 0, 2) +
       ",\"lv\":" + jv(0x9011, 1.0f / 1024, 0, 2) + ",\"soc\":" + jv(0x9001, 0.01f, 300, 1) +
       ",\"soh\":" + jv(0x9003, 0.01f, 0, 1) + ",\"cur\":" + jv(0x900D, 1, 0, 0) + ",\"curOff\":" + jv(0x900C, 1, 0, 0) + "}";
  j += ",\"lim\":{\"regen\":" + jv(0x900E, 0.01f, 0, 2) + ",\"disch\":" + jv(0x900F, 0.01f, 0, 2) +
       ",\"chg\":" + jv(0x9018, 0.01f, 0, 2) + "}";
  j += ",\"st\":{\"mode\":" + jraw(0x9259) + ",\"hvil\":" + jraw(0x901A) + ",\"il1\":" + jraw(0x91F6) +
       ",\"il2\":" + jraw(0x91F7) + ",\"rMain\":" + jraw(0x91CA) + ",\"rPre\":" + jraw(0x91CB) +
       ",\"fb1\":" + jraw(0x91D0) + ",\"fb2\":" + jraw(0x91DF) + ",\"fb3\":" + jraw(0x91F3) +
       ",\"slave\":" + jraw(0x9129) + ",\"tfail\":" + jraw(0x912F) + ",\"busbar\":" + jraw(0x91CC) +
       ",\"time\":" + jraw(0x9261) + ",\"temporisation\":" + jraw(0x9281) +
       ",\"b4f\":" + jraw(0x924F) + ",\"b50\":" + jraw(0x9250) + ",\"b51\":" + jraw(0x9251) +
       ",\"b52\":" + jraw(0x9252) + ",\"b62\":" + jraw(0x9262) + ",\"b63\":" + jraw(0x9263) +
       ",\"dtc\":\"" + hexLine(dtcRaw, dtcLen) + "\"}";

  j += ",\"chg\":{\"state\":\"" + String(chgName[chgState]) + "\",\"code\":" + String((int)chgState) +
       ",\"reason\":\"" + chgReason + "\",\"out\":" + String(outOn ? "true" : "false") +
       ",\"pin\":" + String(cfg.outPin) + ",\"target\":" + String(cfg.targetV, 1) + "}";

  j += ",\"os\":\"" + osResult + "\",\"osBusy\":" + String(osPending ? "true" : "false");

  j += ",\"frames\":[";
  for (int i = 0; i < nSeen; i++) {
    if (i) j += ",";
    char buf[24]; snprintf(buf, sizeof(buf), seen[i].ext ? "%08X" : "%03X", (unsigned)seen[i].id);
    j += "[\"" + String(buf) + "\"," + String(seen[i].rate) + "," + String(now - seen[i].t) + ",\"" +
         hexLine(seen[i].d, seen[i].len) + "\"]";
  }
  j += "]}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

void handleCfgGet() {
  String j = "{";
  j += "\"apSsid\":\"" + cfg.apSsid + "\",\"staSsid\":\"" + cfg.staSsid + "\"";
  j += ",\"staIp\":\"" + WiFi.localIP().toString() + "\",\"apIp\":\"" + WiFi.softAPIP().toString() + "\"";
  j += ",\"targetV\":" + String(cfg.targetV, 2) + ",\"hystV\":" + String(cfg.hystV, 2);
  j += ",\"cellMaxV\":" + String(cfg.cellMaxV, 3) + ",\"cellMinV\":" + String(cfg.cellMinV, 3);
  j += ",\"tMin\":" + String(cfg.tMin, 1) + ",\"tMax\":" + String(cfg.tMax, 1);
  j += ",\"maskMods\":" + String(cfg.maskMods) + ",\"outPin\":" + String(cfg.outPin);
  j += ",\"outHigh\":" + String(cfg.outActiveHigh) + ",\"ntfy\":\"" + cfg.ntfy + "\"}";
  server.send(200, "application/json", j);
}

void handleCfgPost() {
  bool wifiChanged = false;
  if (server.hasArg("targetV")) cfg.targetV = constrain(server.arg("targetV").toFloat(), 50.0f, 140.0f);
  if (server.hasArg("hystV")) cfg.hystV = constrain(server.arg("hystV").toFloat(), 0.0f, 10.0f);
  if (server.hasArg("cellMaxV")) cfg.cellMaxV = constrain(server.arg("cellMaxV").toFloat(), 3.0f, 4.3f);
  if (server.hasArg("cellMinV")) cfg.cellMinV = constrain(server.arg("cellMinV").toFloat(), 2.0f, 3.5f);
  if (server.hasArg("tMin")) cfg.tMin = server.arg("tMin").toFloat();
  if (server.hasArg("tMax")) cfg.tMax = server.arg("tMax").toFloat();
  if (server.hasArg("maskMods")) cfg.maskMods = constrain(server.arg("maskMods").toInt(), 0, 2);
  if (server.hasArg("outHigh")) cfg.outActiveHigh = server.arg("outHigh").toInt() ? 1 : 0;
  if (server.hasArg("ntfy")) cfg.ntfy = server.arg("ntfy");
  if (server.hasArg("outPin")) {
    int p = server.arg("outPin").toInt();
    // refuse pins that are used by the board or are input-only / flash pins
    bool bad = (p == CAN_RX_PIN || p == CAN_TX_PIN || p == 5 || p == 18 || p == 19 || p == 23 || p == 27 ||
                (p >= 6 && p <= 11) || p == 0 || p == 2 || p == 12 || p == 15 || p == 1 || p == 3 || (p >= 34 && p <= 39) || p > 39);
    if (p < 0) { if (cfg.outPin >= 0) pinMode(cfg.outPin, INPUT); cfg.outPin = -1; }
    else if (!bad) { cfg.outPin = p; }
    if (cfg.outPin >= 0) { pinMode(cfg.outPin, OUTPUT); setOutput(false); }
  }
  if (server.hasArg("apSsid") && server.arg("apSsid").length() > 0 && server.arg("apSsid") != cfg.apSsid) { cfg.apSsid = server.arg("apSsid"); wifiChanged = true; }
  if (server.hasArg("apPass") && server.arg("apPass").length() >= 8) { cfg.apPass = server.arg("apPass"); wifiChanged = true; }
  if (server.hasArg("staSsid") && server.arg("staSsid") != cfg.staSsid) { cfg.staSsid = server.arg("staSsid"); wifiChanged = true; }
  if (server.hasArg("staPass") && server.arg("staPass").length() > 0) { cfg.staPass = server.arg("staPass"); wifiChanged = true; }
  saveCfg();
  if (wifiChanged) rebootAt = millis() + 1500;
  server.send(200, "text/plain", wifiChanged ? "saved - the board is restarting to apply the WiFi change; reload this page in about 20 s (or use the new address)" : "saved");
}

void handleCmd() {
  String c = server.arg("c");
  if (c == "arm") armReq = true;
  else if (c == "disarm") disarmReq = true;
  else if (c == "reset") resetReq = true;
  else if (c == "seq") {
    int m = constrain(server.arg("v").toInt(), 1, 6);
    seqReq = m;
  } else if (c == "t376") {
    send376on = server.arg("v").toInt() ? true : false;
  } else if (c == "read") {
    String h = server.arg("did");
    uint16_t d = (uint16_t)strtoul(h.c_str(), nullptr, 16);
    if (d >= 0x9000 && d <= 0x9FFF) {      // read-only data range only
      osDid = d; osResult = "waiting..."; osPending = true;
    } else { server.send(400, "text/plain", "DID must be 9000-9FFF"); return; }
  } else { server.send(400, "text/plain", "unknown command"); return; }
  server.send(200, "text/plain", "ok");
}

void handleCsv() {
  String s = "cell,mV\n";
  for (int i = 0; i < N_CELLS; i++) s += String(i + 1) + "," + (cellOk(i) ? String((int)(pts[cellIdx[i]].raw * 1000.0f / 1024.0f + 0.5f)) : String("")) + "\n";
  server.sendHeader("Content-Disposition", "attachment; filename=cells.csv");
  server.send(200, "text/csv", s);
}

bool apOn = false, netStarted = false;
uint32_t wifiT0 = 0;

void startAp() {
  if (apOn) return;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(cfg.apSsid.c_str(), cfg.apPass.c_str());
  apOn = true;
}

// Join the home network if one is configured; only open the board's own network if there is none
// or the home network cannot be reached for 20 s (so you can always get back in to fix it).
void setupWifi() {
  WiFi.setHostname("bms-monitor");
  WiFi.setAutoReconnect(true);
  wifiT0 = millis();
  if (cfg.staSsid.length()) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(cfg.staSsid.c_str(), cfg.staPass.c_str());
  } else {
    startAp();
  }
}

void wifiTick() {
  bool up = WiFi.status() == WL_CONNECTED;
  if (!apOn && !up && (millis() - wifiT0) > 20000) startAp();
  if (!netStarted && (up || apOn)) {
    netStarted = true;
    MDNS.begin("bms-monitor");
    ArduinoOTA.setHostname("bms-monitor");
    ArduinoOTA.begin();
    Serial.println(up ? WiFi.localIP().toString().c_str() : "own network: 192.168.4.1");
  }
  if (rebootAt && (int32_t)(millis() - rebootAt) > 0) ESP.restart();
}

void sendNotification() {
  if (!notifyPending) return;
  notifyPending = 0;
  if (!cfg.ntfy.length() || WiFi.status() != WL_CONNECTED) return;
  HTTPClient http;
  http.setTimeout(3000);
  if (http.begin(String("http://ntfy.sh/") + cfg.ntfy)) {
    http.POST(notifyText);
    http.end();
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  loadCfg();
  buildTable();
  if (cfg.outPin >= 0) { pinMode(cfg.outPin, OUTPUT); setOutput(false); }
  server.on("/", []() { server.send_P(200, "text/html", PAGE); });
  server.on("/api", handleApi);
  server.on("/cfg", HTTP_GET, handleCfgGet);
  server.on("/cfg", HTTP_POST, handleCfgPost);
  server.on("/cmd", handleCmd);
  server.on("/cells.csv", handleCsv);
  server.begin();
  xTaskCreatePinnedToCore(canTask, "can", 8192, nullptr, 3, nullptr, 1);   // BMS keep-alive starts first
  setupWifi();
  Serial.println("BMS monitor started");
}

void loop() {
  server.handleClient();
  wifiTick();
  if (netStarted) ArduinoOTA.handle();
  sendNotification();
  digitalWrite(LED_PIN, online ? ((millis() / 500) % 2) : 0);
  delay(2);
}

// ------------------------------------------------------------------ web page
const char PAGE[] PROGMEM = R"HTMLPAGE(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Captur BMS monitor</title>
<style>
:root{--bg:#f4f5f7;--card:#fff;--ink:#14181f;--mut:#6b7380;--line:#dde1e8;--ok:#1a8f4c;--warn:#c47a00;--bad:#c62828;--acc:#1f5fd6;--bar:#4a7bd8}
@media(prefers-color-scheme:dark){:root{--bg:#0f1318;--card:#171c23;--ink:#e8ebf0;--mut:#8b94a3;--line:#2a313b;--ok:#3ec47a;--warn:#e2a23b;--bad:#ff6b6b;--acc:#6b9bff;--bar:#5b86e0}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--ink);font:15px/1.4 system-ui,sans-serif}
header{display:flex;flex-wrap:wrap;gap:8px 16px;align-items:center;padding:12px 16px;border-bottom:1px solid var(--line);background:var(--card)}
h1{font-size:17px;margin:0;flex:1 1 auto}h2{font-size:13px;text-transform:uppercase;letter-spacing:.06em;color:var(--mut);margin:0 0 8px}
main{max-width:1100px;margin:0 auto;padding:16px;display:grid;gap:16px}
.card{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:14px}
.grid{display:grid;gap:12px;grid-template-columns:repeat(auto-fit,minmax(240px,1fr))}
.chip{display:inline-block;padding:2px 10px;border-radius:99px;font-size:13px;font-weight:600;border:1px solid currentColor}
.ok{color:var(--ok)}.warn{color:var(--warn)}.bad{color:var(--bad)}.mut{color:var(--mut)}
.big{font-size:34px;font-weight:650;font-variant-numeric:tabular-nums}.sm{font-size:13px;color:var(--mut)}
.prog{height:8px;background:var(--line);border-radius:4px;overflow:hidden;margin:8px 0}.prog>i{display:block;height:100%;background:var(--acc)}
table{border-collapse:collapse;width:100%;font-size:13px}td,th{padding:3px 6px;border-bottom:1px solid var(--line);text-align:left;font-variant-numeric:tabular-nums}
.cells{display:grid;grid-template-columns:repeat(34,1fr);gap:2px;align-items:end;height:150px}
.cells div{position:relative;background:var(--bar);border-radius:2px 2px 0 0;min-height:2px}
.cells div.b{outline:2px solid var(--warn)}.cells div.mx{background:var(--bad)}.cells div.mn{background:var(--ok)}
button{font:inherit;padding:6px 12px;border-radius:7px;border:1px solid var(--line);background:var(--card);color:var(--ink);cursor:pointer}
button.p{background:var(--acc);color:#fff;border-color:var(--acc)}button.d{border-color:var(--bad);color:var(--bad)}
input,select{font:inherit;padding:5px 7px;border:1px solid var(--line);border-radius:6px;background:var(--bg);color:var(--ink);width:100%}
label{display:block;font-size:12px;color:var(--mut);margin-top:6px}
canvas{width:100%;height:110px}
code{font-family:ui-monospace,monospace;font-size:12px}
</style></head><body>
<header><h1>Captur BMS monitor</h1><span id="conn" class="chip mut">connecting</span><span id="cs" class="chip mut">-</span><span class="sm" id="up"></span></header>
<main>
<section class="grid" id="mods"></section>

<section class="card"><h2>Charge supervisor</h2>
<div class="grid">
<div><div class="big" id="cstate">-</div><div class="sm" id="creason"></div><div class="sm" id="cout"></div></div>
<div><button class="p" onclick="cmd('arm')">ARM charging</button> <button onclick="cmd('disarm')">Disarm</button> <button class="d" onclick="cmd('reset')">Reset fault</button>
<p class="sm">Output switches on only while armed, data is fresh, and every limit is met. It always boots disarmed. Set a hard limit on the charger as well.</p></div>
</div></section>

<section class="card"><h2>Cells (mV)</h2>
<div class="sm" id="cellinfo"></div>
<div class="cells" id="cA"></div><div class="sm">Module A, cells 1-34</div><br>
<div class="cells" id="cB"></div><div class="sm">Module B, cells 35-68 &middot; orange outline = balancing switch on &middot; red = highest, green = lowest &middot; <a href="/cells.csv">CSV</a></div></section>

<section class="card"><h2>Module voltage history (this page, last 20 min)</h2><canvas id="hist" width="1000" height="220"></canvas></section>

<section class="grid">
<div class="card"><h2>Temperatures</h2><table id="tt"></table></div>
<div class="card"><h2>BMS state</h2><table id="st"></table></div>
<div class="card"><h2>Limits &amp; pack</h2><table id="pk"></table></div>
</section>

<section class="grid">
<div class="card"><h2>Car frames sent to the BMS</h2>
<div class="sm" id="seqst"></div>
<div style="display:flex;flex-wrap:wrap;gap:6px;margin:8px 0">
<button class="p" onclick="cmd('seq&v=1')">1 Wake (ignition on)</button>
<button onclick="cmd('seq&v=2')">2 Drive request</button><button onclick="cmd('seq&v=3')">End drive</button>
<button onclick="cmd('seq&v=4')">3 Charge handshake</button><button onclick="cmd('seq&v=5')">End charge</button>
<button class="d" onclick="cmd('seq&v=6')">Keep-alive only</button></div>
<label style="display:flex;gap:6px;align-items:center"><input type="checkbox" id="t376" style="width:auto" onchange="cmd('t376&v='+(this.checked?1:0))"> also send vehicle time (0x376, needs DID 9261 read)</label>
<p class="sm">Sequences are copied, with their timing, from real Zoe logs and are untested on this BMS. Watch relay requests, BMS mode and the frame table. The board always restarts in keep-alive-only. Keep the contactor coil supply off unless you mean it.</p>
<h2 style="margin-top:12px">Read a DID (read-only)</h2>
<div style="display:flex;gap:6px"><input id="did" placeholder="e.g. 9259" maxlength="4"><button onclick="rd()">Read</button></div><div class="sm"><code id="osr"></code></div></div>
<div class="card"><h2>Frames seen on the bus</h2><table id="fr"></table></div>
</section>

<section class="card"><h2>Settings</h2>
<form id="cf" onsubmit="return sv(event)"><div class="grid">
<div><label>Target per module (V)</label><input name="targetV" type="number" step="0.1"><label>Re-arm hysteresis (V)</label><input name="hystV" type="number" step="0.1">
<label>Modules that decide the stop</label><select name="maskMods"><option value="0">Both A and B</option><option value="1">Module A only</option><option value="2">Module B only</option></select></div>
<div><label>Any cell high limit (V) &rarr; FAULT</label><input name="cellMaxV" type="number" step="0.01"><label>Any cell low limit (V) &rarr; FAULT</label><input name="cellMinV" type="number" step="0.01">
<label>Temperature min / max (C)</label><div style="display:flex;gap:6px"><input name="tMin" type="number" step="1"><input name="tMax" type="number" step="1"></div></div>
<div><label>Charger relay GPIO (-1 = none)</label><input name="outPin" type="number"><label>Relay active level</label><select name="outHigh"><option value="1">HIGH = charge</option><option value="0">LOW = charge</option></select>
<label>ntfy.sh topic (phone alerts, needs home WiFi)</label><input name="ntfy"></div>
<div><label>Board WiFi name</label><input name="apSsid"><label>Board WiFi password (8+)</label><input name="apPass" type="password" placeholder="unchanged">
<label>Join home WiFi (name)</label><input name="staSsid"><label>Home WiFi password</label><input name="staPass" type="password" placeholder="unchanged"><div class="sm" id="ips"></div></div>
</div><p><button class="p">Save</button> <span id="sm" class="sm"></span></p></form></section>
</main>
<script>
const $=id=>document.getElementById(id);let hist=[],cfgLoaded=false;
const MODES={0:'-',1:'?',2:'?',3:'?'};
function f(v,d){return v==null?'-':Number(v).toFixed(d)}
function row(k,v){return '<tr><td class="mut">'+k+'</td><td>'+v+'</td></tr>'}
async function cmd(c){await fetch('/cmd?c='+c);tick()}
async function rd(){const d=$('did').value.trim();if(!d)return;const r=await fetch('/cmd?c=read&did='+d);if(!r.ok)$('osr').textContent=await r.text()}
async function sv(e){e.preventDefault();const b=new URLSearchParams(new FormData($('cf')));const r=await fetch('/cfg',{method:'POST',body:b});$('sm').textContent=await r.text();return false}
async function loadCfg(){const c=await (await fetch('/cfg')).json();const F=$('cf');for(const k in c){if(F[k]&&F[k].type!=='password')F[k].value=c[k]}$('ips').textContent=(c.staIp&&c.staIp!=='0.0.0.0'?'Home network: http://'+c.staIp+'  or  http://bms-monitor.local':'Not on home WiFi')+(c.apIp&&c.apIp!=='0.0.0.0'?'  |  own network: http://'+c.apIp:'');cfgLoaded=true}
function draw(){const c=$('hist'),x=c.getContext('2d');x.clearRect(0,0,c.width,c.height);if(hist.length<2)return;
 const all=hist.flatMap(h=>[h.a,h.b]).filter(v=>v!=null);let lo=Math.min(...all)-.2,hi=Math.max(...all)+.2;const T=getComputedStyle(document.body).color;
 x.strokeStyle='#8884';x.fillStyle=T;x.font='20px sans-serif';x.lineWidth=1;for(let i=0;i<=3;i++){const y=10+i*(c.height-30)/3;x.beginPath();x.moveTo(60,y);x.lineTo(c.width,y);x.stroke();x.fillText((hi-i*(hi-lo)/3).toFixed(1),0,y+6)}
 [['a','#4a7bd8'],['b','#e2a23b']].forEach(([k,col])=>{x.beginPath();x.strokeStyle=col;x.lineWidth=3;let s=false;hist.forEach((h,i)=>{if(h[k]==null)return;const X=60+i*(c.width-60)/(hist.length-1),Y=10+(hi-h[k])/(hi-lo)*(c.height-30);s?x.lineTo(X,Y):x.moveTo(X,Y);s=true});x.stroke()});
 x.fillStyle='#4a7bd8';x.fillText('A',70,c.height-4);x.fillStyle='#e2a23b';x.fillText('B',110,c.height-4)}
function cells(el,arr,off,mn,mx,bal){const vals=arr.slice(off,off+34).filter(v=>v!=null);if(!vals.length){el.innerHTML='';return}
 const lo=Math.min(...vals)-10,hi=Math.max(...vals)+10;let h='';arr.slice(off,off+34).forEach((v,i)=>{const n=off+i;const p=v==null?2:Math.max(3,(v-lo)/(hi-lo)*100);
 const b=bal&&((bal[(n>>3)]>>(n&7))&1);h+='<div class="'+(b?'b ':'')+(n==mx?'mx ':'')+(n==mn?'mn':'')+'" style="height:'+p+'%" title="cell '+(n+1)+': '+v+' mV"></div>'});el.innerHTML=h}
async function tick(){let d;try{d=await (await fetch('/api')).json()}catch(e){$('conn').textContent='no link';$('conn').className='chip bad';return}
 $('conn').textContent=d.online?'BMS online':'BMS silent';$('conn').className='chip '+(d.online?'ok':'bad');
 $('up').textContent='uptime '+Math.floor(d.up/60)+' min | UDS ok '+d.can.udsOk+' fail '+d.can.udsFail+' | sweeps '+d.can.sweeps;
 const c=d.chg;$('cs').textContent=c.state;$('cs').className='chip '+(c.code==1?'ok':c.code>=3?'bad':c.code==2?'warn':'mut');
 $('cstate').textContent=c.state;$('creason').textContent=c.reason;$('cout').textContent=c.pin<0?'Relay output: no GPIO chosen (monitor only)':'Relay output (GPIO '+c.pin+'): '+(c.out?'ON - charger enabled':'OFF');
 $('seqst').textContent=(d.carFull?'Full car frame set: ':'')+d.seq+(d.carFull?'  |  4CE '+d.veh.ctype.toString(16).toUpperCase()+' 373.7 '+d.veh.seg7.toString(16).toUpperCase()+' 440.1 '+d.veh.s440.toString(16).toUpperCase()+' relay '+d.veh.relay.toString(16).toUpperCase():'');if(document.activeElement!==$('t376'))$('t376').checked=d.s376;
 const bal=d.bal?d.bal.match(/../g).map(h=>parseInt(h,16)):null;
 let mh='';['A','B'].forEach((n,i)=>{const m=d.mods[i];const pc=m?Math.min(100,m.v/c.target*100):0;
  mh+='<div class="card"><h2>Module '+n+'</h2><div class="big">'+(m?m.v.toFixed(2):'-')+' V</div><div class="prog"><i style="width:'+pc+'%"></i></div>'+
  '<div class="sm">target '+c.target+' V &middot; '+(m?'cells '+m.min.toFixed(3)+' - '+m.max.toFixed(3)+' V, spread '+((m.max-m.min)*1000).toFixed(0)+' mV, avg '+(m.v/34).toFixed(3)+' V':'waiting for all 34 cells')+'</div></div>'});
 $('mods').innerHTML=mh;
 const ok=d.cells.filter(v=>v!=null);let mx=-1,mn=-1;if(ok.length){mx=d.cells.indexOf(Math.max(...ok));mn=d.cells.indexOf(Math.min(...ok))}
 cells($('cA'),d.cells,0,mn,mx,bal);cells($('cB'),d.cells,34,mn,mx,bal);
 $('cellinfo').textContent=ok.length?('min '+Math.min(...ok)+' mV (cell '+(mn+1)+'), max '+Math.max(...ok)+' mV (cell '+(mx+1)+'), spread '+(Math.max(...ok)-Math.min(...ok))+' mV'):'no cell data yet';
 hist.push({a:d.mods[0]?d.mods[0].v:null,b:d.mods[1]?d.mods[1].v:null});if(hist.length>1200)hist.shift();draw();
 $('tt').innerHTML=d.temps.map((t,i)=>row('Sensor '+(i+1),f(t,1)+' C')).join('')+row('Average',f(d.tavg,1)+' C')+row('Min / max',f(d.tmin,1)+' / '+f(d.tmax,1)+' C');
 const s=d.st;const mname={0:'?'};
 $('st').innerHTML=row('BMS mode (9259)',s.mode==null?'-':s.mode)+row('HVIL (901A)',s.hvil==null?'-':({0:'not used',1:'open',2:'closed'}[s.hvil]||s.hvil))+row('Interlock 1 / 2',(s.il1==null?'-':s.il1)+' / '+(s.il2==null?'-':s.il2))+
  row('Relay request main / pre',(s.rMain==null?'-':s.rMain)+' / '+(s.rPre==null?'-':s.rPre))+row('Relay feedback',[s.fb1,s.fb2,s.fb3].map(v=>v==null?'-':v).join(' / '))+
  row('Slave / temp-sensor / busbar faults',[s.slave,s.tfail,s.busbar].map(v=>v==null?'-':v).join(' / '))+row('Saved vehicle time (min)',s.time==null?'-':s.time)+
  row('Balancing counters 924F-9252',[s.b4f,s.b50,s.b51,s.b52].map(v=>v==null?'-':v).join(' / '))+row('Balancing switches on',bal?bal.reduce((a,b)=>a+b.toString(2).replace(/0/g,'').length,0):'-')+row('DTC reply',s.dtc||'-');
 const p=d.pack,l=d.lim;
 $('pk').innerHTML=row('Pack voltage (BMS, not valid for 34S2P)',f(p.v,1)+' V')+row('Sum of cells',f(p.sum,2)+' V')+row('BMS supply',f(p.lv,2)+' V')+row('SOC / SOH (BMS)',f(p.soc,1)+' % / '+f(p.soh,1)+' %')+
  row('Max charge / discharge / regen',f(l.chg,2)+' / '+f(l.disch,2)+' / '+f(l.regen,2)+' kW')+row('Current raw (offset)',(p.cur==null?'-':p.cur)+' ('+(p.curOff==null?'-':p.curOff)+')');
 $('fr').innerHTML='<tr><th>ID</th><th>/s</th><th>age ms</th><th>data</th></tr>'+d.frames.map(r=>'<tr><td>'+r[0]+'</td><td>'+r[1]+'</td><td>'+r[2]+'</td><td><code>'+r[3]+'</code></td></tr>').join('');
 $('osr').textContent=d.osBusy?'waiting...':d.os;
 if(!cfgLoaded)loadCfg()}
tick();setInterval(tick,1000);
</script></body></html>)HTMLPAGE";
