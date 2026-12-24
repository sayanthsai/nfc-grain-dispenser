#include <Wire.h>
#include <U8g2lib.h>
#include <Keypad.h>
#include <EEPROM.h>
#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <Adafruit_PN532.h>
#include <DFRobotDFPlayerMini.h>
#include <HardwareSerial.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

/* ================= WIFI ================= */
const char* ssid     = "GRAIN_DISPENSER";
const char* password = "CHANGE_ME_1234";

/* ================= ASYNC SERVER ================= */
AsyncWebServer server(80);

/*
  =================================================
  I2C BUS LAYOUT
    Wire  → OLED  SDA=18, SCL=19
    Wire1 → PN532 SDA=21, SCL=22
  =================================================
*/

/* ================= OLED ================= */
#define OLED_SDA 18
#define OLED_SCL 19
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);

/* ================= NFC ================= */
#define NFC_SDA 21
#define NFC_SCL 22
Adafruit_PN532 nfc(-1, -1, &Wire1);

/* ================= DC MOTORS ================= */
#define RICE_MOTOR_PIN  4
#define WHEAT_MOTOR_PIN 23

// ── Timing constants ─────────────────────────────
#define MS_PER_KG            3000   // 3 seconds per kg of motor run time
#define INTER_MOTOR_DELAY    3000   // gap between rice and wheat motors (ms)
#define POST_DISPENSE_WAIT   3000   // silence after motors stop, before thank-you audio
#define THANKYOU_AUDIO_MS    4000   // duration to wait after playing thank-you clip
#define PRE_DISPENSE_DELAY   5000   // delay after dispensing audio, before motors start

unsigned long motorStartTime = 0;
bool motorActive = false;

// Motor phases:
//  0 = pre-dispense delay (5s wait after dispensing audio starts)
//  1 = rice motor running
//  2 = inter-motor gap (both off, only used when dispensing both)
//  3 = wheat motor running
//  4 = silent wait after motors stop (POST_DISPENSE_WAIT)
//  5 = thank-you audio playing wait (THANKYOU_AUDIO_MS)
uint8_t motorPhase = 0;

// ── Item selection ────────────────────────────────
//  1 = Rice only
//  2 = Wheat only
//  3 = Both
uint8_t selectedItem = 3;

// ── Weight selection ──────────────────────────────
int selectedWeight      = 0;   // used for Rice-only or Wheat-only mode
int selectedRiceWeight  = 0;   // used in Both mode — rice kg
int selectedWheatWeight = 0;   // used in Both mode — wheat kg
String weightInput = "";       // keypad digit buffer

// weightSubMode: tracks which item we are currently asking qty for in Both mode
//  0 = asking for Rice qty  (play 008, show rice screen)
//  1 = asking for Wheat qty (play 009, show wheat screen)
uint8_t weightSubMode = 0;

void riceMotorOn()  { digitalWrite(RICE_MOTOR_PIN,  HIGH); }
void riceMotorOff() { digitalWrite(RICE_MOTOR_PIN,  LOW);  }
void wheatMotorOn() { digitalWrite(WHEAT_MOTOR_PIN, HIGH); }
void wheatMotorOff(){ digitalWrite(WHEAT_MOTOR_PIN, LOW);  }
void motorsStop()   { riceMotorOff(); wheatMotorOff(); }

/* ================= DFPLAYER MINI ================= */
HardwareSerial dfSerial(2);
DFRobotDFPlayerMini dfPlayer;

// ── Track assignments ───────────────────────────
//  SD card root must have exactly these 7 files:
//  001 – Welcome          ← power-on only
//  002 – Enter PIN        ← passcode prompt
//  003 – Wrong PIN        ← bad passcode
//  004 – Dispensing       ← plays during 5s pre-dispense delay
//  005 – Thank You        ← plays after dispensing done
//  006 – Select Item      ← "Press 1 for Rice, 2 for Wheat, 3 for Both"
//  007 – Enter Weight     ← "Enter weight in kg (1–10), press # to confirm" (used for Rice-only / Wheat-only)
//  008 – Enter Rice Qty   ← "Enter quantity of Rice in kg, press # to confirm" (Both mode only)
//  009 – Enter Wheat Qty  ← "Enter quantity of Wheat in kg, press # to confirm" (Both mode only)
#define SFX_WELCOME        1
#define SFX_ENTER_PASS     2
#define SFX_WRONG_PASS     3
#define SFX_DISPENSING     4
#define SFX_THANKYOU       5
#define SFX_SELECT_ITEM    6
#define SFX_ENTER_WEIGHT   7
#define SFX_ENTER_RICE_QTY 8
#define SFX_ENTER_WHEAT_QTY 9

void safePlay(uint8_t track) {
  dfPlayer.stop();
  delay(200);
  dfPlayer.play(track);
  Serial.printf("♪ safePlay → track %03d\n", track);
}

void stopAudio() {
  dfPlayer.stop();
}

/* ================= KEYPAD ================= */
const byte ROWS = 4, COLS = 4;
char keys[ROWS][COLS] = {
  {'1','2','3','A'},
  {'4','5','6','B'},
  {'7','8','9','C'},
  {'*','0','#','D'}
};
byte rowPins[ROWS] = {13,12,14,27};
byte colPins[COLS] = {26,25,33,32};
Keypad keypad = Keypad(makeKeymap(keys), rowPins, colPins, ROWS, COLS);

/* ================= EEPROM ================= */
#define EEPROM_SIZE 512

/* ================= SYSTEM ================= */
String enteredPass = "";
const String correctPass = "0000";

enum SystemState { WAIT_CARD, WAIT_PASS, SELECT_ITEM, SELECT_WEIGHT, DISPENSE };
SystemState state = WAIT_CARD;

unsigned long lastCardRead = 0;
const unsigned long DEBOUNCE_DELAY = 1500;

/* ================= DATA STRUCTS ================= */
struct User {
  uint32_t uid;
  int rice;
  int wheat;
  unsigned long lastDispense;
};
User users[10];
int userCount  = 0;
int activeUser = -1;

struct ActivityLog {
  uint32_t uid;
  int riceDispensed;
  int wheatDispensed;
  unsigned long timestamp;
};
ActivityLog activity[20];
int activityCount = 0;

/* ================= OLED SCREENS ================= */
void showWaitCard() {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tf);
  u8g2.drawStr(0, 12, "* GRAIN DISPENSER *");
  u8g2.drawStr(0, 28, "Scan your");
  u8g2.setFont(u8g2_font_10x20_tf);
  u8g2.drawStr(0, 50, "NFC Card");
  char buf[20];
  u8g2.setFont(u8g2_font_6x12_tf);
  sprintf(buf, "Users: %d", userCount);
  u8g2.drawStr(0, 63, buf);
  u8g2.sendBuffer();
}

void showEnterPass(uint32_t uid, int passLen) {
  char uidBuf[16], stars[6] = "____";
  sprintf(uidBuf, "Card: %X", uid);
  for (int i = 0; i < passLen; i++) stars[i] = '*';
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tf);
  u8g2.drawStr(0, 12, "ENTER PASSCODE");
  u8g2.drawHLine(0, 15, 128);
  u8g2.drawStr(0, 30, uidBuf);
  u8g2.setFont(u8g2_font_10x20_tf);
  u8g2.drawStr(0, 55, stars);
  u8g2.sendBuffer();
}

void showSelectItem(int riceKg, int wheatKg) {
  char r[22], w[22];
  sprintf(r, "Rice : %d kg avail", riceKg);
  sprintf(w, "Wheat: %d kg avail", wheatKg);
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tf);
  u8g2.drawStr(0, 12, "SELECT ITEM");
  u8g2.drawHLine(0, 15, 128);
  u8g2.drawStr(0, 26, "1=Rice  2=Wheat  3=Both");
  u8g2.drawStr(0, 40, r);
  u8g2.drawStr(0, 52, w);
  u8g2.drawStr(0, 63, "Press 1 / 2 / 3");
  u8g2.sendBuffer();
}

void showSelectWeight(const char* itemLabel, int maxKg) {
  char maxBuf[22];
  sprintf(maxBuf, "Max: %d kg", maxKg);
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tf);
  u8g2.drawStr(0, 12, "ENTER WEIGHT (kg)");
  u8g2.drawHLine(0, 15, 128);
  u8g2.drawStr(0, 28, itemLabel);
  u8g2.drawStr(0, 40, maxBuf);
  u8g2.drawStr(0, 52, "Type digits + # to OK");
  char typed[16];
  if (weightInput.length() > 0)
    sprintf(typed, "> %s kg", weightInput.c_str());
  else
    sprintf(typed, "> _");
  u8g2.setFont(u8g2_font_10x20_tf);
  u8g2.drawStr(0, 63, typed);
  u8g2.sendBuffer();
}

void showPreDispense(uint8_t item, int riceW, int wheatW) {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tf);
  u8g2.drawStr(0, 12, "PREPARING...");
  u8g2.drawHLine(0, 15, 128);
  if (item == 1) {
    char wb[22]; sprintf(wb, "Rice : %d kg", riceW);
    u8g2.drawStr(0, 32, wb);
  } else if (item == 2) {
    char wb[22]; sprintf(wb, "Wheat: %d kg", wheatW);
    u8g2.drawStr(0, 32, wb);
  } else {
    char rb[22], wb[22];
    sprintf(rb, "Rice : %d kg", riceW);
    sprintf(wb, "Wheat: %d kg", wheatW);
    u8g2.drawStr(0, 30, rb);
    u8g2.drawStr(0, 44, wb);
  }
  u8g2.drawStr(0, 58, "Starting in 5s...");
  u8g2.sendBuffer();
}

void showDispensing(const char* item, int weight, const char* phase) {
  char wBuf[22];
  sprintf(wBuf, "%d kg", weight);
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tf);
  u8g2.drawStr(0, 12, " DISPENSING...");
  u8g2.drawHLine(0, 15, 128);
  u8g2.drawStr(0, 28, item);
  u8g2.drawStr(0, 42, wBuf);
  u8g2.drawStr(0, 56, phase);
  u8g2.sendBuffer();
}

void showComplete(int riceLeft, int wheatLeft) {
  char r[22], w[22];
  sprintf(r, "Rice : %d kg left", riceLeft);
  sprintf(w, "Wheat: %d kg left", wheatLeft);
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tf);
  u8g2.drawStr(0, 12, "DONE! THANK YOU :)");
  u8g2.drawHLine(0, 15, 128);
  u8g2.drawStr(0, 30, "Remaining quota:");
  u8g2.drawStr(0, 44, r);
  u8g2.drawStr(0, 58, w);
  u8g2.sendBuffer();
}

void showError(const char* line1, const char* line2 = "") {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tf);
  u8g2.drawStr(0, 12, "!! NOTICE !!");
  u8g2.drawHLine(0, 15, 128);
  u8g2.drawStr(0, 34, line1);
  if (line2[0]) u8g2.drawStr(0, 50, line2);
  u8g2.sendBuffer();
}

void showNewUser(uint32_t uid) {
  char uidBuf[16];
  sprintf(uidBuf, "ID: %X", uid);
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tf);
  u8g2.drawStr(0, 12, "NEW USER REG.");
  u8g2.drawHLine(0, 15, 128);
  u8g2.drawStr(0, 30, uidBuf);
  u8g2.drawStr(0, 44, "Rice : 10 kg");
  u8g2.drawStr(0, 58, "Wheat: 10 kg");
  u8g2.sendBuffer();
}

/* ================= MISC HELPERS ================= */
uint32_t readCard() {
  uint8_t uid[7], uidLength;
  if (nfc.readPassiveTargetID(PN532_MIFARE_ISO14443A, uid, &uidLength)) {
    uint32_t cardID = 0;
    for (int i = 0; i < uidLength && i < 4; i++)
      cardID = (cardID << 8) | uid[i];
    Serial.printf("NFC Card | UID: %X | Len: %d\n", cardID, uidLength);
    return cardID;
  }
  return 0;
}

int findUser(uint32_t uid) {
  for (int i = 0; i < userCount; i++)
    if (users[i].uid == uid) return i;
  return -1;
}

void logActivity(uint32_t uid, int rice, int wheat) {
  if (activityCount >= 20) activityCount = 0;
  activity[activityCount++] = {uid, rice, wheat, millis()};
}

String formatTime(unsigned long ms) {
  unsigned long s = ms / 1000;
  char buf[16];
  sprintf(buf, "%02lu:%02lu:%02lu", (s / 3600) % 24, (s / 60) % 60, s % 60);
  return String(buf);
}

// Returns max weight allowed for a given item (independent per-item for Both mode)
int maxForRice()  { return min(users[activeUser].rice,  10); }
int maxForWheat() { return min(users[activeUser].wheat, 10); }

int maxAllowedWeight(uint8_t item) {
  if (item == 1) return maxForRice();
  if (item == 2) return maxForWheat();
  // Both: each item has its own independent max; return rice max here (wheat checked separately)
  return maxForRice();
}

/* ================= WEB UI ================= */
void setupWeb() {
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) {
    int totalRice = 0, totalWheat = 0;
    for (int i = 0; i < userCount; i++) {
      totalRice  += users[i].rice;
      totalWheat += users[i].wheat;
    }
    const char* stateStr =
      (state == WAIT_CARD)     ? "AWAITING CARD"   :
      (state == WAIT_PASS)     ? "PASSCODE ENTRY"  :
      (state == SELECT_ITEM)   ? "ITEM SELECTION"  :
      (state == SELECT_WEIGHT) ? "WEIGHT ENTRY"    : "DISPENSING";
    const char* stateDot = (state == DISPENSE) ? "dot-dispensing" : "dot-online";

    String html = R"rawliteral(
<!DOCTYPE html><html lang="en"><head>
<meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<meta http-equiv="refresh" content="15">
<title>Grain Dispenser</title>
<style>
  *{box-sizing:border-box;margin:0;padding:0}
  body{font-family:'Segoe UI',sans-serif;background:#0f172a;color:#e2e8f0;min-height:100vh}
  header{background:linear-gradient(135deg,#1e3a5f,#0f172a);padding:20px 30px;display:flex;align-items:center;gap:16px;border-bottom:1px solid #1e40af}
  .logo{background:#1e40af;color:#fff;font-size:22px;font-weight:900;width:52px;height:52px;border-radius:12px;display:flex;align-items:center;justify-content:center}
  h1{font-size:22px;font-weight:700;color:#fff}h1 span{display:block;font-size:13px;font-weight:400;color:#94a3b8;margin-top:2px}
  .badge{margin-left:auto;display:flex;align-items:center;gap:8px;background:#1e293b;border:1px solid #334155;border-radius:8px;padding:8px 14px;font-size:13px}
  .dot{width:9px;height:9px;border-radius:50%;background:#22c55e;animation:pulse 1.5s infinite}
  .dot-dispensing{background:#f59e0b}.dot-online{background:#22c55e}
  @keyframes pulse{0%,100%{opacity:1}50%{opacity:.4}}
  .cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(200px,1fr));gap:16px;padding:24px 30px 0}
  .card{background:#1e293b;border:1px solid #334155;border-radius:12px;padding:20px}
  .card-label{font-size:12px;text-transform:uppercase;letter-spacing:.05em;color:#64748b;margin-bottom:8px}
  .card-value{font-size:32px;font-weight:800;color:#fff}
  .card-sub{font-size:12px;color:#64748b;margin-top:4px}
  section{margin:24px 30px;background:#1e293b;border:1px solid #334155;border-radius:12px;overflow:hidden}
  .sec-head{display:flex;align-items:center;justify-content:space-between;padding:16px 20px;border-bottom:1px solid #334155;font-size:14px;font-weight:600}
  .sec-sub{font-size:12px;color:#64748b;font-weight:400}
  table{width:100%;border-collapse:collapse}
  th{font-size:11px;text-transform:uppercase;letter-spacing:.05em;color:#64748b;padding:10px 16px;text-align:left;background:#0f172a}
  td{padding:12px 16px;border-top:1px solid #1e293b;font-size:13px;vertical-align:middle}
  tr:hover td{background:#0f172a}
  .bar-wrap{background:#0f172a;border-radius:4px;height:6px;width:120px;overflow:hidden;display:inline-block;vertical-align:middle}
  .bar{height:6px;border-radius:4px;background:#1e40af}
  .bar-wheat{background:#d97706}
  .kg{display:inline-block;width:36px;text-align:right;color:#94a3b8;font-size:12px}
  .st-active{color:#22c55e}.st-low{color:#f59e0b}.st-empty{color:#ef4444}
  .ev{background:#0f172a;border:1px solid #1e293b;border-radius:10px;padding:14px 16px;margin-bottom:10px;display:flex;justify-content:space-between;align-items:flex-start}
  .ev-uid{font-weight:700;color:#60a5fa;font-size:14px}.ev-ts{font-size:11px;color:#64748b}
  .ev-vals{font-size:12px;color:#94a3b8;margin-top:4px;display:flex;gap:16px}
  .ev-label{font-size:10px;font-weight:700;letter-spacing:.05em;color:#22c55e;background:#14532d;padding:3px 8px;border-radius:20px}
  .empty{text-align:center;padding:40px;color:#475569;font-size:13px}
  footer{text-align:center;padding:20px;font-size:12px;color:#475569}
  .refresh-btn{background:#1e40af;border:none;color:#fff;padding:6px 12px;border-radius:6px;cursor:pointer;font-size:12px}
</style></head><body>
<header>
  <div class="logo">PD</div>
  <div><h1>Grain Dispenser <span>NFC and PIN</span></h1></div>
  <div class="badge"><span class=")rawliteral";

    html += stateDot;
    html += R"rawliteral( dot"></span>)rawliteral";
    html += stateStr;
    html += R"rawliteral(</div></header>
<div class="cards">
  <div class="card"><div class="card-label">Registered Users</div>
    <div class="card-value">)rawliteral";
    html += String(userCount);
    html += R"rawliteral(</div><div class="card-sub">/ 10 max capacity</div></div>
  <div class="card"><div class="card-label">Total Rice Quota</div>
    <div class="card-value">)rawliteral";
    html += String(totalRice);
    html += R"rawliteral(</div><div class="card-sub">kilograms remaining</div></div>
  <div class="card"><div class="card-label">Total Wheat Quota</div>
    <div class="card-value">)rawliteral";
    html += String(totalWheat);
    html += R"rawliteral(</div><div class="card-sub">kilograms remaining</div></div>
  <div class="card"><div class="card-label">System State</div>
    <div class="card-value" style="font-size:18px;margin-top:6px">)rawliteral";
    html += stateStr;
    html += R"rawliteral(</div><div class="card-sub">auto-refresh · 15s</div></div>
</div>

<section>
  <div class="sec-head">Registered Users &amp; Quotas
    <span class="sec-sub">)rawliteral";
    html += String(userCount);
    html += R"rawliteral( enrolled</span></div>
  <table><thead><tr>
    <th>#</th><th>Card UID</th><th>Rice Quota</th><th>Wheat Quota</th><th>Status</th><th>Last Dispense</th>
  </tr></thead><tbody>)rawliteral";

    if (userCount == 0) {
      html += "<tr><td colspan='6' class='empty'>NO USERS REGISTERED — SCAN A CARD TO BEGIN</td></tr>";
    } else {
      for (int i = 0; i < userCount; i++) {
        int total = users[i].rice + users[i].wheat;
        const char* cls = (total == 0) ? "st-empty" : (total <= 4 ? "st-low" : "st-active");
        const char* lbl = (total == 0) ? "Empty" : (total <= 4 ? "Low" : "Active");
        int rPct = users[i].rice  * 10;
        int wPct = users[i].wheat * 10;
        html += "<tr><td>" + String(i+1) + "</td>"
                "<td>0x" + String(users[i].uid, HEX) + "</td>"
                "<td><div class='bar-wrap'><div class='bar' style='width:" + String(rPct) + "%'></div></div>"
                " <span class='kg'>" + String(users[i].rice) + " kg</span></td>"
                "<td><div class='bar-wrap'><div class='bar bar-wheat' style='width:" + String(wPct) + "%'></div></div>"
                " <span class='kg'>" + String(users[i].wheat) + " kg</span></td>"
                "<td class='" + String(cls) + "'>" + String(lbl) + "</td>"
                "<td>" + (users[i].lastDispense > 0 ? formatTime(users[i].lastDispense) : "—") + "</td></tr>";
      }
    }

    html += R"rawliteral(</tbody></table></section>

<section>
  <div class="sec-head">Recent Activity <span class="sec-sub">last 10 events</span></div>
  <div style="padding:16px">)rawliteral";

    if (activityCount == 0) {
      html += "<div class='empty'>NO DISPENSE EVENTS RECORDED YET</div>";
    } else {
      int start = activityCount - 1;
      int end   = max(0, activityCount - 10);
      for (int i = start; i >= end; i--) {
        html += "<div class='ev'>"
                "<div><div class='ev-uid'>0x" + String(activity[i].uid, HEX) + "</div>"
                "<div class='ev-ts'>" + formatTime(activity[i].timestamp) + "</div>"
                "<div class='ev-vals'>"
                "<span>Rice &nbsp;" + String(activity[i].riceDispensed) + " kg</span>"
                "<span>Wheat " + String(activity[i].wheatDispensed) + " kg</span>"
                "</div></div>"
                "<span class='ev-label'>DISPENSE COMPLETED</span></div>";
      }
    }

    html += R"rawliteral(</div></section>
<footer>NFC GRAIN DISPENSER &nbsp;•&nbsp; v5.0 &nbsp;•&nbsp; ESP32
  <button class="refresh-btn" onclick="location.reload()">↻ &nbsp;Refresh</button>
</footer>
</body></html>)rawliteral";

    req->send(200, "text/html", html);
  });

  server.on("/api/data", HTTP_GET, [](AsyncWebServerRequest *req) {
    String json = "{\"userCount\":" + String(userCount) + ",\"users\":[";
    for (int i = 0; i < userCount; i++) {
      if (i) json += ",";
      json += "{\"uid\":\"" + String(users[i].uid, HEX) + "\","
              "\"rice\":"  + String(users[i].rice)  + ","
              "\"wheat\":" + String(users[i].wheat) + "}";
    }
    json += "]}";
    req->send(200, "application/json", json);
  });

  server.begin();
}

/* ================= SETUP ================= */
void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  Serial.begin(115200);
  delay(500);
  Serial.println("=================================");
  Serial.println(" NFC GRAIN DISPENSER v5.0");
  Serial.println("=================================");

  pinMode(RICE_MOTOR_PIN,  OUTPUT);
  pinMode(WHEAT_MOTOR_PIN, OUTPUT);
  motorsStop();
  Serial.println("✓ Motors Ready (Rice=4, Wheat=23, both OFF)");

  Wire.begin(OLED_SDA, OLED_SCL);
  u8g2.begin();
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tf);
  u8g2.drawStr(0, 14, "GRAIN DISPENSER");
  u8g2.drawStr(0, 30, "Initialising...");
  u8g2.sendBuffer();
  Serial.println("✓ OLED Ready (SDA=18, SCL=19)");

  Wire1.begin(NFC_SDA, NFC_SCL);
  nfc.begin();
  if (!nfc.getFirmwareVersion()) {
    Serial.println("✗ PN532 NOT FOUND – check wiring");
    showError("PN532 NOT FOUND", "Check wiring!");
    while (1);
  }
  nfc.SAMConfig();
  Serial.println("✓ NFC Ready (SDA=21, SCL=22)");

  dfSerial.begin(9600, SERIAL_8N1, 16, 17);
  delay(300);
  if (dfPlayer.begin(dfSerial)) {
    dfPlayer.volume(25);
    dfPlayer.EQ(DFPLAYER_EQ_NORMAL);
    dfPlayer.outputDevice(DFPLAYER_DEVICE_SD);
    dfPlayer.disableLoop();
    delay(100);
    safePlay(SFX_WELCOME);
    Serial.println("✓ DFPlayer Ready | Playing: Welcome (boot only)");
  } else {
    Serial.println("✗ DFPlayer not found – check SD card & wiring");
  }

  EEPROM.begin(EEPROM_SIZE);

  WiFi.softAP(ssid, password);
  Serial.print("✓ WiFi AP | IP: ");
  Serial.println(WiFi.softAPIP());

  setupWeb();
  Serial.println("✓ Web Server Ready");
  Serial.println("=================================");
  Serial.println("READY – Waiting for card scan");
  Serial.println("=================================\n");

  showWaitCard();
}

/* ================= LOOP ================= */
void loop() {

  /* ════════════════════════════════════════
     STATE 1 – WAIT FOR CARD
  ════════════════════════════════════════ */
  if (state == WAIT_CARD) {
    if (millis() - lastCardRead < DEBOUNCE_DELAY) return;

    uint32_t card = readCard();
    if (card) {
      lastCardRead = millis();
      activeUser   = findUser(card);

      // ── Unknown card → register as new user ──
      if (activeUser == -1) {
        if (userCount >= 10) {
          showError("USER LIMIT", "Max 10 users!");
          delay(2500);
          showWaitCard();
          return;
        }
        users[userCount] = {card, 10, 10, 0};
        activeUser = userCount++;
        Serial.printf("✓ NEW USER  Card: %X  Rice:10kg  Wheat:10kg\n", card);
        showNewUser(card);
        delay(2500);
      }

      // ── Quota check ───────────────────────────
      if (users[activeUser].rice <= 0 && users[activeUser].wheat <= 0) {
        Serial.printf("✗ QUOTA EMPTY  Card: %X\n", card);
        showError("QUOTA EXHAUSTED", "No grain left!");
        delay(2500);
        showWaitCard();
        return;
      }

      // ── Ask for PIN ───────────────────────────
      enteredPass = "";
      state = WAIT_PASS;
      showEnterPass(users[activeUser].uid, 0);
      safePlay(SFX_ENTER_PASS);
      Serial.printf("⌨ PASSCODE REQUIRED  Card: %X\n", card);
    }
  }

  /* ════════════════════════════════════════
     STATE 2 – PASSCODE ENTRY
  ════════════════════════════════════════ */
  if (state == WAIT_PASS) {
    char key = keypad.getKey();
    if (key) {
      enteredPass += key;
      Serial.print("*");
      showEnterPass(users[activeUser].uid, enteredPass.length());

      if (enteredPass.length() == 4) {
        Serial.println();

        if (enteredPass == correctPass) {
          // ── Correct PIN → item selection ──────
          Serial.println("✓ ACCESS GRANTED – Select item");
          state = SELECT_ITEM;
          showSelectItem(users[activeUser].rice, users[activeUser].wheat);
          safePlay(SFX_SELECT_ITEM);  // "Press 1 Rice, 2 Wheat, 3 Both"

        } else {
          // ── Wrong PIN ─────────────────────────
          Serial.println("✗ WRONG PASSCODE");
          showError("WRONG PASSCODE", "Try again.");
          safePlay(SFX_WRONG_PASS);
          delay(2000);
          stopAudio();
          showWaitCard();
          state = WAIT_CARD;
        }
      }
    }
  }

  /* ════════════════════════════════════════
     STATE 3 – ITEM SELECTION
     User presses 1 (Rice), 2 (Wheat), 3 (Both)
  ════════════════════════════════════════ */
  if (state == SELECT_ITEM) {
    char key = keypad.getKey();
    if (key == '1' || key == '2' || key == '3') {
      selectedItem = key - '0';

      // Validate: can user actually get the selected item?
      bool hasRice  = users[activeUser].rice  > 0;
      bool hasWheat = users[activeUser].wheat > 0;

      if (selectedItem == 1 && !hasRice) {
        showError("NO RICE QUOTA", "Choose 2 or 3");
        delay(2000);
        showSelectItem(users[activeUser].rice, users[activeUser].wheat);
        safePlay(SFX_SELECT_ITEM);
        return;
      }
      if (selectedItem == 2 && !hasWheat) {
        showError("NO WHEAT QUOTA", "Choose 1 or 3");
        delay(2000);
        showSelectItem(users[activeUser].rice, users[activeUser].wheat);
        safePlay(SFX_SELECT_ITEM);
        return;
      }
      if (selectedItem == 3 && (!hasRice || !hasWheat)) {
        showError("QUOTA MISSING", "Pick Rice or Wheat");
        delay(2000);
        showSelectItem(users[activeUser].rice, users[activeUser].wheat);
        safePlay(SFX_SELECT_ITEM);
        return;
      }

      const char* itemName = (selectedItem == 1) ? "Rice" :
                             (selectedItem == 2) ? "Wheat" : "Both";
      Serial.printf("✓ Item selected: %s\n", itemName);

      // Move to weight entry
      weightInput = "";
      state = SELECT_WEIGHT;

      if (selectedItem == 3) {
        // Both mode: ask rice quantity first using track 008
        weightSubMode = 0;
        showSelectWeight("Rice quantity:", maxForRice());
        safePlay(SFX_ENTER_RICE_QTY);   // "Enter quantity of Rice, press # to confirm"
        Serial.println("⌨ Both mode – asking Rice qty (track 008)");
      } else if (selectedItem == 1) {
        showSelectWeight("Rice:", maxForRice());
        safePlay(SFX_ENTER_WEIGHT);
      } else {
        showSelectWeight("Wheat:", maxForWheat());
        safePlay(SFX_ENTER_WEIGHT);
      }
    }
  }

  /* ════════════════════════════════════════
     STATE 4 – WEIGHT ENTRY
     - Item 1 (Rice) or 2 (Wheat): single weight entry, # to confirm
     - Item 3 (Both):
         weightSubMode=0 → enter rice qty (track 008) → # → 
         weightSubMode=1 → enter wheat qty (track 009) → # →
         → dispense
     * = backspace,  # = confirm
  ════════════════════════════════════════ */
  if (state == SELECT_WEIGHT) {
    char key = keypad.getKey();
    if (key) {

      if (key >= '0' && key <= '9') {
        if (weightInput.length() < 2) {
          weightInput += key;
          // Refresh display with current sub-item label and max
          if (selectedItem == 3 && weightSubMode == 0)
            showSelectWeight("Rice quantity:", maxForRice());
          else if (selectedItem == 3 && weightSubMode == 1)
            showSelectWeight("Wheat quantity:", maxForWheat());
          else if (selectedItem == 1)
            showSelectWeight("Rice:", maxForRice());
          else
            showSelectWeight("Wheat:", maxForWheat());
          Serial.printf("Weight input: %s\n", weightInput.c_str());
        }

      } else if (key == '#') {
        // ── Confirm ─────────────────────────────────────────────
        if (weightInput.length() == 0) {
          showError("ENTER WEIGHT", "Type digits first");
          delay(1500);
          if (selectedItem == 3 && weightSubMode == 0)      showSelectWeight("Rice quantity:",  maxForRice());
          else if (selectedItem == 3 && weightSubMode == 1) showSelectWeight("Wheat quantity:", maxForWheat());
          else if (selectedItem == 1)                        showSelectWeight("Rice:",           maxForRice());
          else                                               showSelectWeight("Wheat:",          maxForWheat());
          return;
        }

        int w = weightInput.toInt();

        if (selectedItem == 3 && weightSubMode == 0) {
          // ── Both mode: confirming RICE qty ──────────────────
          int maxW = maxForRice();
          if (w < 1 || w > 10) {
            showError("INVALID WEIGHT", "Enter 1 to 10 kg");
            delay(1500); weightInput = "";
            showSelectWeight("Rice quantity:", maxW); return;
          }
          if (w > maxW) {
            char eb[22]; sprintf(eb, "Max allowed: %d kg", maxW);
            showError("EXCEEDS QUOTA", eb);
            delay(1500); weightInput = "";
            showSelectWeight("Rice quantity:", maxW); return;
          }
          selectedRiceWeight = w;
          Serial.printf("✓ Rice qty confirmed: %d kg – now asking Wheat qty\n", selectedRiceWeight);

          // Transition: ask wheat qty using track 009
          weightInput   = "";
          weightSubMode = 1;
          showSelectWeight("Wheat quantity:", maxForWheat());
          safePlay(SFX_ENTER_WHEAT_QTY);   // "Enter quantity of Wheat, press # to confirm"

        } else {
          // ── Single item OR Both-mode confirming WHEAT qty ────
          int maxW = (selectedItem == 3) ? maxForWheat() :
                     (selectedItem == 1) ? maxForRice()  : maxForWheat();

          if (w < 1 || w > 10) {
            showError("INVALID WEIGHT", "Enter 1 to 10 kg");
            delay(1500); weightInput = "";
            if (selectedItem == 3 && weightSubMode == 1) showSelectWeight("Wheat quantity:", maxW);
            else if (selectedItem == 1)                  showSelectWeight("Rice:",  maxW);
            else                                         showSelectWeight("Wheat:", maxW);
            return;
          }
          if (w > maxW) {
            char eb[22]; sprintf(eb, "Max allowed: %d kg", maxW);
            showError("EXCEEDS QUOTA", eb);
            delay(1500); weightInput = "";
            if (selectedItem == 3 && weightSubMode == 1) showSelectWeight("Wheat quantity:", maxW);
            else if (selectedItem == 1)                  showSelectWeight("Rice:",  maxW);
            else                                         showSelectWeight("Wheat:", maxW);
            return;
          }

          // Store confirmed weight
          if (selectedItem == 3) {
            selectedWheatWeight = w;
            Serial.printf("✓ Wheat qty confirmed: %d kg\n", selectedWheatWeight);
            Serial.printf("► Both mode: Rice=%d kg  Wheat=%d kg – starting dispense\n",
                          selectedRiceWeight, selectedWheatWeight);
            showPreDispense(3, selectedRiceWeight, selectedWheatWeight);
          } else if (selectedItem == 1) {
            selectedWeight = w;
            selectedRiceWeight = w;
            Serial.printf("✓ Rice qty confirmed: %d kg\n", selectedWeight);
            showPreDispense(1, selectedWeight, 0);
          } else {
            selectedWeight = w;
            selectedWheatWeight = w;
            Serial.printf("✓ Wheat qty confirmed: %d kg\n", selectedWeight);
            showPreDispense(2, 0, selectedWeight);
          }

          // ── Play dispensing audio then start 5s pre-dispense delay ──
          safePlay(SFX_DISPENSING);
          motorPhase     = 0;
          motorStartTime = millis();
          motorActive    = true;
          state          = DISPENSE;
        }

      } else if (key == '*') {
        // Backspace
        if (weightInput.length() > 0) {
          weightInput.remove(weightInput.length() - 1);
          if (selectedItem == 3 && weightSubMode == 0)      showSelectWeight("Rice quantity:",  maxForRice());
          else if (selectedItem == 3 && weightSubMode == 1) showSelectWeight("Wheat quantity:", maxForWheat());
          else if (selectedItem == 1)                        showSelectWeight("Rice:",           maxForRice());
          else                                               showSelectWeight("Wheat:",          maxForWheat());
        }
      }
    }
  }

  /* ════════════════════════════════════════
     STATE 5 – DISPENSE  (fully non-blocking)

     selectedItem : 1=Rice  2=Wheat  3=Both
     selectedRiceWeight  : kg for rice  motor (Both mode)
     selectedWheatWeight : kg for wheat motor (Both mode)
     selectedWeight      : kg for single-item mode

     Phase 0 : 5s pre-dispense wait (dispensing audio plays)
     Phase 1 : Rice motor ON        (skipped if Wheat-only)
     Phase 2 : Inter-motor gap 3s   (only if Both selected)
     Phase 3 : Wheat motor ON       (skipped if Rice-only)
     Phase 4 : POST_DISPENSE_WAIT silent 3s
     Phase 5 : Thank-You audio wait THANKYOU_AUDIO_MS
  ════════════════════════════════════════ */
  if (state == DISPENSE && motorActive) {
    unsigned long elapsed = millis() - motorStartTime;

    // Compute motor durations per phase
    unsigned long riceDur  = (unsigned long)selectedRiceWeight  * MS_PER_KG;
    unsigned long wheatDur = (unsigned long)selectedWheatWeight * MS_PER_KG;
    // For single-item mode selectedWeight is mirrored into selectedRiceWeight/selectedWheatWeight

    switch (motorPhase) {

      // ── Phase 0: 5-second pre-dispense delay ──
      case 0:
        if (elapsed >= PRE_DISPENSE_DELAY) {
          Serial.println("✓ Pre-dispense delay done – starting motors");
          if (selectedItem == 2) {
            // Wheat only → skip rice, jump straight to phase 3
            wheatMotorOn();
            Serial.printf("✓ Wheat motor ON (%d kg = %lu ms)\n", selectedWheatWeight, wheatDur);
            showDispensing("Wheat", selectedWheatWeight, "Wheat dispensing...");
            motorStartTime = millis();
            motorPhase = 3;
          } else {
            // Rice or Both → start rice motor
            riceMotorOn();
            Serial.printf("✓ Rice motor ON (%d kg = %lu ms)\n", selectedRiceWeight, riceDur);
            showDispensing("Rice", selectedRiceWeight, "Rice dispensing...");
            motorStartTime = millis();
            motorPhase = 1;
          }
        }
        break;

      // ── Phase 1: Rice motor running ───────────
      case 1:
        if (elapsed >= riceDur) {
          riceMotorOff();
          Serial.println("✓ Rice done");
          if (selectedItem == 3) {
            // Both: pause then wheat
            Serial.println("⏳ 3s gap before Wheat...");
            showDispensing("Rice+Wheat", selectedRiceWeight, "Pause 3s...");
            motorStartTime = millis();
            motorPhase = 2;
          } else {
            // Rice only: done
            users[activeUser].rice -= selectedRiceWeight;
            users[activeUser].lastDispense = millis();
            logActivity(users[activeUser].uid, selectedRiceWeight, 0);
            Serial.printf("✓ Rice only done – Rice: %d kg remaining\n", users[activeUser].rice);
            showComplete(users[activeUser].rice, users[activeUser].wheat);
            motorStartTime = millis();
            motorPhase = 4;
          }
        }
        break;

      // ── Phase 2: Inter-motor gap (Both mode) ──
      case 2:
        if (elapsed >= INTER_MOTOR_DELAY) {
          wheatMotorOn();
          Serial.printf("✓ Wheat motor ON (%d kg = %lu ms)\n", selectedWheatWeight, wheatDur);
          showDispensing("Wheat", selectedWheatWeight, "Wheat dispensing...");
          motorStartTime = millis();
          motorPhase = 3;
        }
        break;

      // ── Phase 3: Wheat motor running ──────────
      case 3:
        if (elapsed >= wheatDur) {
          wheatMotorOff();
          Serial.println("✓ Wheat done");
          if (selectedItem == 2) {
            users[activeUser].wheat -= selectedWheatWeight;
            logActivity(users[activeUser].uid, 0, selectedWheatWeight);
            Serial.printf("✓ Wheat only – Wheat: %d kg remaining\n", users[activeUser].wheat);
          } else {
            // Both — deduct each independently
            users[activeUser].rice  -= selectedRiceWeight;
            users[activeUser].wheat -= selectedWheatWeight;
            logActivity(users[activeUser].uid, selectedRiceWeight, selectedWheatWeight);
            Serial.printf("✓ Both done – Rice: %d kg  Wheat: %d kg remaining\n",
                          users[activeUser].rice, users[activeUser].wheat);
          }
          users[activeUser].lastDispense = millis();
          showComplete(users[activeUser].rice, users[activeUser].wheat);
          motorStartTime = millis();
          motorPhase = 4;
        }
        break;

      // ── Phase 4: Silent wait (3s) ─────────────
      case 4:
        if (elapsed >= POST_DISPENSE_WAIT) {
          safePlay(SFX_THANKYOU);
          Serial.println("♪ Playing: Thank You");
          motorStartTime = millis();
          motorPhase = 5;
        }
        break;

      // ── Phase 5: Thank-You audio wait ─────────
      case 5:
        if (elapsed >= THANKYOU_AUDIO_MS) {
          motorActive = false;
          stopAudio();
          Serial.println("✓ Done – back to WAIT_CARD");
          showWaitCard();
          state = WAIT_CARD;
        }
        break;
    }
  }
}

/*
  ════════════════════════════════════════════════════════
  AUDIO FLOW — 9 TRACKS
  ════════════════════════════════════════════════════════
  SD card root must have exactly these 9 files:
    001 – Welcome.mp3        → power-on only
    002 – EnterPIN.mp3       → passcode prompt
    003 – WrongPIN.mp3       → bad passcode
    004 – Dispensing.mp3     → plays during 5s pre-dispense delay
    005 – ThankYou.mp3       → plays after dispensing done
    006 – SelectItem.mp3     → "Press 1 Rice, 2 Wheat, 3 Both"
    007 – EnterWeight.mp3    → "Enter weight 1-10 kg, press # to confirm" (Rice/Wheat-only)
    008 – EnterRiceQty.mp3   → "Enter quantity of Rice kg, press # to confirm" (Both mode)
    009 – EnterWheatQty.mp3  → "Enter quantity of Wheat kg, press # to confirm" (Both mode)

  FULL FLOW after card scan:
    Card scanned              → 002 Enter PIN
    Wrong PIN                 → 003 Wrong PIN → idle
    Correct PIN               → 006 Select Item
    User presses 1 (Rice)     → 007 Enter Weight → enter kg + # → 004 Dispensing → motors → done
    User presses 2 (Wheat)    → 007 Enter Weight → enter kg + # → 004 Dispensing → motors → done
    User presses 3 (Both)     → 008 Enter Rice Qty  → enter rice kg + #
                              → 009 Enter Wheat Qty → enter wheat kg + #
                              → 004 Dispensing → rice motor → gap → wheat motor → done
    Motors done               → 3s silence → 005 Thank You → idle

  ════════════════════════════════════════════════════════
  TIMING CONSTANTS
    MS_PER_KG           3000  ms  (3s per kg of motor run)
    PRE_DISPENSE_DELAY  5000  ms  (gap after dispensing audio, before motors)
    INTER_MOTOR_DELAY   3000  ms  (gap between rice & wheat motors)
    POST_DISPENSE_WAIT  3000  ms  (silence before thank-you audio)
    THANKYOU_AUDIO_MS   4000  ms  (match to your clip length)

  ════════════════════════════════════════════════════════
  WIRING
    OLED  SDA=18  SCL=19
    NFC   SDA=21  SCL=22
    Rice  Motor → GPIO 4
    Wheat Motor → GPIO 23
    DFPlayer TX=16  RX=17
    Keypad rows → 13,12,14,27
    Keypad cols → 26,25,33,32
  ════════════════════════════════════════════════════════
*/
