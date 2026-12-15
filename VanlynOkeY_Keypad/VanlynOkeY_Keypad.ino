/*
 * VanlynOkeY Keypad  -  by Jovanie and Eddielyn
 * Copyright (c) 2026 Jovanie and Eddielyn. All rights reserved.
 * Hindi pinapayagan ang pagkopya, pag-edit, o pamamahagi nang walang pahintulot.
 * --------------------------------------------------------------
 * Board   : ESP32-C3 Super Mini
 * Core    : Arduino-ESP32 2.0.17
 *           Board = "ESP32C3 Dev Module", USB CDC On Boot = "Enabled"
 * Library : "ESP32 BLE Keyboard" by T-vK
 *
 * Features
 *  - 5x5 matrix keypad: rows GPIO0-4 (outputs), columns GPIO5-9 (inputs, pull-up)
 *  - 25 ms software debounce
 *  - Number-first multi-tap: 1st press = digit, then letters, 700 ms timeout
 *      1 -> 1 A B C     2 -> 2 D E F     0 -> 0 Space
 *      STOP -> STOP (1st press), Backspace (2nd press)
 *  - Dual connectivity at the same time:
 *      * Bluetooth LE keyboard + media keys (paired with a phone / PC)
 *      * WiFi hotspot "Vanlyn Keypad" (password 123456789) with a web keypad at http://192.168.4.1
 *
 * NOTE: ESP32-C3 has no classic Bluetooth. This uses BLE (Bluetooth Low Energy),
 *       which is what phones and PCs use for HID keyboards.
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <BleKeyboard.h>

// ============================================================
//  SETTINGS
// ============================================================
static const char* AP_SSID  = "Vanlyn Keypad";
static const char* AP_PASS  = "123456789";             // WPA2, min 8 chars
static const char* BLE_NAME = "VanlynOkeY Keypad";
static const char* BLE_MFR  = "Jovanie & Eddielyn";

static const uint8_t ROW_PINS[5] = {0, 1, 2, 3, 4};    // GPIO00..GPIO04 (rows)
static const uint8_t COL_PINS[5] = {5, 6, 7, 8, 9};    // GPIO05..GPIO09 (columns)

static const uint16_t MULTITAP_TIMEOUT_MS = 700;
static const uint16_t DEBOUNCE_MS        = 25;
static const size_t   LOG_MAX            = 1500;       // characters kept for web view

// ============================================================
//  KEY DEFINITIONS  (matches the printed layout, row by row)
// ============================================================
enum KeyType  : uint8_t { T_TAP, T_HID, T_MEDIA, T_CUSTOM };
enum MediaId  : uint8_t { M_VOL_UP, M_VOL_DOWN, M_NEXT, M_PLAY_PAUSE, M_STOP };

struct KeyDef {
  const char* name;    // label used in the log
  KeyType     type;
  const char* seq;     // T_TAP: one char per press ('\x01' = STOP, '\b' = DELETE)
  uint8_t     code;    // T_HID: HID keycode, T_MEDIA: MediaId
};

static const KeyDef KEYS[5][5] = {
  // Row 1 (GPIO00)
  { {"BGV",        T_CUSTOM, nullptr, 0},
    {"1",          T_TAP,    "1ABC",  0},
    {"2",          T_TAP,    "2DEF",  0},
    {"3",          T_TAP,    "3GHI",  0},
    {"Melody",     T_CUSTOM, nullptr, 0} },
  // Row 2 (GPIO01)
  { {"Vol+",       T_MEDIA,  nullptr, M_VOL_UP},
    {"4",          T_TAP,    "4JKL",  0},
    {"5",          T_TAP,    "5MNO",  0},
    {"6",          T_TAP,    "6PQR",  0},
    {"Temp+",      T_HID,    nullptr, KEY_F6} },
  // Row 3 (GPIO02)
  { {"Vol-",       T_MEDIA,  nullptr, M_VOL_DOWN},
    {"7",          T_TAP,    "7STU",  0},
    {"8",          T_TAP,    "8VWX",  0},
    {"9",          T_TAP,    "9YZ",   0},
    {"Temp-",      T_HID,    nullptr, KEY_F5} },
  // Row 4 (GPIO03)
  { {"Next",       T_MEDIA,  nullptr, M_NEXT},
    {"STOP",       T_TAP,    "\x01\b", 0},
    {"0",          T_TAP,    "0 ",    0},
    {"Play/Pause", T_MEDIA,  nullptr, M_PLAY_PAUSE},
    {"Reserve",    T_CUSTOM, nullptr, 0} },
  // Row 5 (GPIO04)
  { {"Left",       T_HID,    nullptr, KEY_LEFT_ARROW},
    {"Up",         T_HID,    nullptr, KEY_UP_ARROW},
    {"OK",         T_HID,    nullptr, KEY_RETURN},
    {"Down",       T_HID,    nullptr, KEY_DOWN_ARROW},
    {"Right",      T_HID,    nullptr, KEY_RIGHT_ARROW} },
};

// ============================================================
//  STATE
// ============================================================
struct MultiTap {
  int8_t   key     = -1;     // id = row*5 + col of the pending multi-tap key
  uint8_t  idx     = 0;      // how many extra presses on that key
  uint32_t lastMs  = 0;
  bool     pending = false;
};
static MultiTap mt;

static bool     rawState[5][5]    = {};
static bool     stableState[5][5] = {};
static uint32_t changeMs[5][5]    = {};

static String logBuf;

BleKeyboard bleKeyboard(BLE_NAME, BLE_MFR, 100);
WebServer   server(80);

// ============================================================
//  OUTPUT HELPERS
// ============================================================
static bool bleReady() { return bleKeyboard.isConnected(); }

static void logAppend(const String& s) {
  logBuf += s;
  if (logBuf.length() > LOG_MAX) logBuf.remove(0, logBuf.length() - LOG_MAX);
}

static void logBackspace() {
  if (logBuf.length()) logBuf.remove(logBuf.length() - 1);
}

static void sendMedia(MediaId m) {
  if (!bleReady()) return;
  switch (m) {
    case M_VOL_UP:     bleKeyboard.write(KEY_MEDIA_VOLUME_UP);   break;
    case M_VOL_DOWN:   bleKeyboard.write(KEY_MEDIA_VOLUME_DOWN); break;
    case M_NEXT:       bleKeyboard.write(KEY_MEDIA_NEXT_TRACK);  break;
    case M_PLAY_PAUSE: bleKeyboard.write(KEY_MEDIA_PLAY_PAUSE);  break;
    case M_STOP:       bleKeyboard.write(KEY_MEDIA_STOP);        break;
  }
}

// Sends one finished character (from multi-tap) to BLE, web log and serial.
static void emitChar(char c) {
  if (c == 0x01) {                          // STOP
    sendMedia(M_STOP);
    logAppend("[STOP]");
    Serial.println("[STOP]");
    return;
  }
  if (c == '\b') {                          // DELETE
    if (bleReady()) bleKeyboard.write(KEY_BACKSPACE);
    logBackspace();
    Serial.println("[DEL]");
    return;
  }
  if (bleReady()) bleKeyboard.write((uint8_t)c);
  logAppend(String(c));
  Serial.write(c);
}

// ============================================================
//  MULTI-TAP ENGINE
// ============================================================
static void commitMultiTap() {
  if (!mt.pending) return;
  const KeyDef& k = KEYS[mt.key / 5][mt.key % 5];
  size_t len = strlen(k.seq);
  char c = k.seq[mt.idx % len];
  mt.pending = false;
  mt.key     = -1;
  mt.idx     = 0;
  emitChar(c);
}

// ============================================================
//  KEY PRESS HANDLER (used by matrix AND by web keypad)
// ============================================================
static void runAction(const KeyDef& k) {
  switch (k.type) {
    case T_HID:   if (bleReady()) bleKeyboard.write(k.code); break;
    case T_MEDIA: sendMedia((MediaId)k.code);                 break;
    default:      break;                                      // T_CUSTOM: log only
  }
  String tag = String("[") + k.name + "]";
  logAppend(tag);
  Serial.println(tag);
}

static void onKeyPress(uint8_t r, uint8_t c) {
  const KeyDef& k = KEYS[r][c];
  int8_t id = (int8_t)(r * 5 + c);

  if (k.type == T_TAP) {
    if (mt.pending && mt.key == id && millis() - mt.lastMs <= MULTITAP_TIMEOUT_MS) {
      if (mt.idx < 250) mt.idx++;           // same key again -> next letter
    } else {
      commitMultiTap();                     // different key or timed out
      mt.key     = id;
      mt.idx     = 0;
      mt.pending = true;
    }
    mt.lastMs = millis();
    return;
  }

  commitMultiTap();
  runAction(k);
}

// ============================================================
//  MATRIX SCAN (one row at a time, with debounce)
// ============================================================
static void scanMatrix() {
  for (uint8_t r = 0; r < 5; r++) {
    for (uint8_t i = 0; i < 5; i++) digitalWrite(ROW_PINS[i], i == r ? LOW : HIGH);
    delayMicroseconds(30);

    for (uint8_t c = 0; c < 5; c++) {
      bool pressed = (digitalRead(COL_PINS[c]) == LOW);

      if (pressed != rawState[r][c]) {
        rawState[r][c] = pressed;
        changeMs[r][c] = millis();
      }
      if (pressed != stableState[r][c] && millis() - changeMs[r][c] >= DEBOUNCE_MS) {
        stableState[r][c] = pressed;
        if (pressed) onKeyPress(r, c);
      }
    }
  }
  for (uint8_t i = 0; i < 5; i++) digitalWrite(ROW_PINS[i], HIGH);
}

// ============================================================
//  WEB KEYPAD (WiFi hotspot)
// ============================================================
static const char PAGE[] = R"HTML(
<!DOCTYPE html>
<html>
<head>
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>VanlynOkeY Keypad</title>
<style>
  body{font-family:sans-serif;background:#0b1d3a;color:#fff;text-align:center;margin:0;padding:12px}
  h2{color:#ffd53d;margin:8px 0 14px}
  .grid{display:grid;grid-template-columns:repeat(5,1fr);gap:8px;max-width:420px;margin:auto}
  .grid button{aspect-ratio:1;border-radius:50%;border:2px solid #fff;background:#1e7bff;
               color:#fff;font-weight:bold;font-size:13px;padding:0}
  .grid button.red{background:#e53935}
  #log{margin:16px auto;max-width:420px;min-height:70px;background:#fff;color:#000;
       border-radius:10px;padding:10px;text-align:left;white-space:pre-wrap;word-break:break-word}
  .clr{background:#ffd53d;color:#000;border:none;border-radius:8px;padding:8px 18px;font-weight:bold}
</style>
</head>
<body>
<h2>VanlynOkeY Keypad</h2>
<div class="grid" id="g"></div>
<div id="log"></div>
<button class="clr" onclick="fetch('/clear')">Clear</button>
<script>
  const L = [
    ["BGV","1","2","3","Melody"],
    ["Vol+","4","5","6","Temp+"],
    ["Vol-","7","8","9","Temp-"],
    ["Next","STOP","0","Play/Pause","Reserve"],
    ["&#8592;","&#8593;","OK","&#8595;","&#8594;"]
  ];
  const g = document.getElementById('g');
  L.forEach((row, r) => row.forEach((t, c) => {
    const b = document.createElement('button');
    b.innerHTML = t;
    if (/Vol|Temp/.test(t)) b.className = 'red';
    b.onclick = () => fetch(`/press?r=${r}&c=${c}`);
    g.appendChild(b);
  }));
  async function poll() {
    try { document.getElementById('log').textContent = await (await fetch('/log')).text(); }
    catch (e) {}
  }
  setInterval(poll, 700);
  poll();
</script>
</body>
</html>
)HTML";

static void setupWeb() {
  server.on("/", HTTP_GET, []() {
    server.send(200, "text/html", PAGE);
  });
  server.on("/press", HTTP_GET, []() {
    int r = server.arg("r").toInt();
    int c = server.arg("c").toInt();
    if (r >= 0 && r < 5 && c >= 0 && c < 5) onKeyPress(r, c);
    server.send(200, "text/plain", "ok");
  });
  server.on("/log", HTTP_GET, []() {
    server.send(200, "text/plain", logBuf);
  });
  server.on("/clear", HTTP_GET, []() {
    logBuf = "";
    server.send(200, "text/plain", "ok");
  });
  server.begin();
}

// ============================================================
//  SETUP / LOOP
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(300);

  for (uint8_t i = 0; i < 5; i++) {
    pinMode(ROW_PINS[i], OUTPUT);
    digitalWrite(ROW_PINS[i], HIGH);
  }
  for (uint8_t i = 0; i < 5; i++) pinMode(COL_PINS[i], INPUT_PULLUP);

  bleKeyboard.begin();                       // Bluetooth LE HID

  WiFi.mode(WIFI_AP);                        // WiFi hotspot
  WiFi.softAP(AP_SSID, AP_PASS);
  setupWeb();

  Serial.println("VanlynOkeY Keypad started");
  Serial.print("WiFi hotspot: ");  Serial.println(AP_SSID);
  Serial.print("Web keypad:   http://"); Serial.println(WiFi.softAPIP());
  Serial.println("Bluetooth:    pair with 'VanlynOkeY Keypad'");
}

void loop() {
  server.handleClient();
  scanMatrix();
  if (mt.pending && millis() - mt.lastMs > MULTITAP_TIMEOUT_MS) commitMultiTap();
  delay(1);
}
