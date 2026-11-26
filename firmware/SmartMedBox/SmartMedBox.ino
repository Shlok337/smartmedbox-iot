/*
  SmartMedBox v4  -  ESP32 smart medicine box
  Weight-drop pill detection (FSR) + scheduled voice/buzzer reminders + LCD dashboard
  + GSM SMS / call alerts (SIM800L or SIM900A) + WhatsApp (CallMeBot) + WiFi web page & OTA.

  -------------------------------------------------------------------------------
  WIRING (ESP32 DevKit V1)            full guide with pictures-in-words: WIRING.md
  -------------------------------------------------------------------------------
    FSR410 (2 wires)   : one leg -> 3V3, other leg -> GPIO34 and 10k resistor to GND
    16x2 LCD + I2C     : VCC -> VIN(5V), GND, SDA -> GPIO21, SCL -> GPIO22
    DS3231 RTC         : VCC -> 3V3, GND, SDA -> GPIO21, SCL -> GPIO22 (shared with LCD)
    DHT22              : "+" -> 3V3, "-" -> GND, OUT -> GPIO32
    DFPlayer Mini      : VCC -> VIN(5V), GND, RX <- GPIO26 (through 1k), TX -> GPIO27, speaker SPK_1/SPK_2
    GSM SIM800L/900A   : TXD -> GPIO16, RXD <- GPIO17 (SIM800L: through 1k/2k divider), GND -> GND,
                         VCC -> OWN SUPPLY (SIM800L 4.0 V / 2 A, SIM900A 5 V / 2 A). NEVER from the ESP32.
    Push button        : GPIO14 -> button -> GND
    Buzzer (+)         : GPIO25          LED (220R) : GPIO13
    All GNDs must be joined (ESP32, GSM supply, DFPlayer, sensors).

  Arduino IDE: Board "ESP32 Dev Module". Library: "DHT sensor library" + "Adafruit Unified Sensor".
  First upload by USB. Then: Tools > Port > "smartmedbox" (WiFi) or the web page Update button.

  Controls
    Button short press : idle = test reminder, during alarm = silence
    Button hold 3 s    : learn pill levels again (also: hold the button while powering on)
    Serial 115200      : status test relearn report gsm sms call help
    SMS from caretaker : STATUS or REPORT  -> the box replies by SMS
*/

#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <Update.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <time.h>
#include <DHT.h>

// ============================ USER SETTINGS ============================
const char* WIFI_SSID       = "YOUR_WIFI_NAME";
const char* WIFI_PASS       = "YOUR_WIFI_PASSWORD";

const char* CARETAKER_PHONE = "+91XXXXXXXXXX";   // caretaker number: SMS, call and WhatsApp go here
const char* PATIENT         = "Patient";

const bool  USE_GSM         = true;              // GSM module connected?
const bool  CALL_ON_MISS    = true;              // also ring the caretaker when a dose is missed
const int   CALL_RING_SEC   = 20;

const char* CALLMEBOT_KEY   = "YOUR_CALLMEBOT_KEY";   // leave as is to switch WhatsApp off

const char* OTA_HOSTNAME    = "smartmedbox";
const char* OTA_PASSWORD    = "medbox123";       // also web page password (user: admin). Change it.
const char* AP_SSID         = "SmartMedBox";     // own WiFi if the home WiFi is not found
const char* AP_PASS         = "medbox1234";

struct Dose { uint8_t hour; uint8_t minute; };
const Dose DOSES[] = { {10, 0}, {14, 0}, {21, 0} };   // dose times (24 h)
const int NUM_DOSES = sizeof(DOSES) / sizeof(DOSES[0]);

const int ALARM_SEC  = 10;   // alarm sounds 10 s ...
const int REPEAT_MIN = 3;    // ... every 3 minutes ...
const int WINDOW_MIN = 10;   // ... inside a 10 minute window

const int   TOTAL       = 3;     // pills on the sensor at the start
const int   REFILL_AT   = 1;     // refill alert at this many or fewer
const float TEMP_MAX    = 30.0;
const float HUM_MAX     = 65.0;
const int   VOLUME      = 22;    // DFPlayer 0-30
const int   REPORT_HOUR = 21, REPORT_MIN = 30;
// =======================================================================

#define FSR_PIN     34
#define BTN_PIN     14
#define BUZZER_PIN  25
#define LED_PIN     13
#define DHT_PIN     32
#define DFP_RX_PIN  27     // ESP32 receives from DFPlayer TX
#define DFP_TX_PIN  26     // ESP32 sends to DFPlayer RX (through 1k)
#define GSM_RX_PIN  16     // ESP32 receives from GSM TXD
#define GSM_TX_PIN  17     // ESP32 sends to GSM RXD
#define DFP_PLAY_CMD 0x12  // 0x12 = /MP3/000N.mp3 ; use 0x03 if files are in the SD root

const float STABLE_BAND = 25;    // ADC counts
const int   STABLE_NEED = 4;
const unsigned long MSG_MS  = 2500;
const unsigned long PAGE_MS = 3500;

// LCD custom characters (CGRAM 0-7 are also reachable as codes 8-15, which fit in a String)
#define IC_BELL  "\x08"
#define IC_PILL  "\x09"
#define IC_TEMP  "\x0A"
#define IC_DROP  "\x0B"
#define IC_WIFI  "\x0C"
#define IC_SIG   "\x0D"
#define IC_OK    "\x0E"
#define IC_X     "\x0F"
#define CH_DEG   "\xDF"
#define CH_BLOCK '\xFF'

struct Tm { int y, mo, d, h, mi, s; };

DHT dht(DHT_PIN, DHT22);
WebServer server(80);
Preferences prefs;
HardwareSerial gsm(1);

bool webTestReq = false, webReportReq = false, apMode = false;
bool otaStarted = false, lcdOk = false, rtcOk = false;
uint8_t lcdAddr = 0x27;
const uint8_t LCD_BL = 0x08;

bool gsmOk = false, gsmReg = false;
int  gsmCsq = 0;
unsigned long lastGsmPoll = 0;
String gsmLine = "";
bool smsBodyNext = false;
String smsSender = "";

enum State { IDLE, WINDOW };
State state = IDLE;

float level[TOTAL + 1];
int   lastCount = TOTAL;
float lastReading = 0;
int   stableHits = 0;

Tm    now_ = {2000, 1, 1, 0, 0, 0};
int   activeDose = -1;
unsigned long windowStart = 0, nextAlarmAt = 0, alarmEndAt = 0, voice2At = 0;
bool  alarmOn = false, silenced = false, voice2Pending = false;
int   refCount = TOTAL;

int   takenToday = 0, missedToday = 0, lastDay = -1, lastReportDay = -1;
int   lastMinuteFired = -1;
bool  refillSent = false;

float temperature = NAN, humidity = NAN;
unsigned long lastEnv = 0, lastEnvAlert = 0, lastRtcRead = 0, lastWifiTry = 0, lastDbg = 0;
bool  envAlertedOnce = false;

unsigned long msgUntil = 0;
String cache[2] = {"", ""};

// ------------------------------------------------------------------
void logln(const String &s) { Serial.println(s); }

String pollLine() {
  static String sb;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') { if (sb.length()) { String r = sb; sb = ""; r.trim(); return r; } }
    else sb += c;
  }
  return "";
}

// ------------------------------------------------------------------
// LCD: HD44780 + PCF8574 I2C backpack driver (no library)
// ------------------------------------------------------------------
void i2cOut(uint8_t v) { Wire.beginTransmission(lcdAddr); Wire.write(v); Wire.endTransmission(); }
void lcdNibble(uint8_t nib, uint8_t rs) {
  uint8_t d = (nib & 0xF0) | LCD_BL | rs;
  i2cOut(d | 0x04); delayMicroseconds(2);
  i2cOut(d & ~0x04); delayMicroseconds(60);
}
void lcdSend(uint8_t v, uint8_t rs) { lcdNibble(v & 0xF0, rs); lcdNibble((v << 4) & 0xF0, rs); }
void lcdCmd(uint8_t c) { lcdSend(c, 0); if (c <= 3) delay(3); }

void lcdCreateChar(uint8_t slot, const uint8_t *rows) {
  lcdCmd(0x40 | (slot << 3));
  for (int i = 0; i < 8; i++) lcdSend(rows[i], 1);
}

const uint8_t GLYPHS[8][8] = {
  {0x04, 0x0E, 0x0E, 0x0E, 0x1F, 0x00, 0x04, 0x00},   // 0 bell
  {0x0E, 0x11, 0x11, 0x1F, 0x1F, 0x1F, 0x0E, 0x00},   // 1 pill
  {0x04, 0x0A, 0x0A, 0x0E, 0x0E, 0x1F, 0x1F, 0x0E},   // 2 thermometer
  {0x04, 0x04, 0x0A, 0x0A, 0x11, 0x11, 0x0E, 0x00},   // 3 drop
  {0x00, 0x0E, 0x11, 0x04, 0x0A, 0x00, 0x04, 0x00},   // 4 wifi
  {0x01, 0x01, 0x05, 0x05, 0x15, 0x15, 0x15, 0x00},   // 5 signal bars
  {0x00, 0x01, 0x03, 0x16, 0x1C, 0x08, 0x00, 0x00},   // 6 tick
  {0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x00, 0x00},   // 7 cross
};

void lcdInit() {
  delay(60);
  lcdNibble(0x30, 0); delay(6);
  lcdNibble(0x30, 0); delay(6);
  lcdNibble(0x30, 0); delay(2);
  lcdNibble(0x20, 0); delay(2);
  lcdCmd(0x28); lcdCmd(0x0C); lcdCmd(0x06); lcdCmd(0x01);
  delay(3);
  for (int i = 0; i < 8; i++) lcdCreateChar(i, GLYPHS[i]);
  lcdCmd(0x80);
}

void lcdLine(int row, String s) {
  while (s.length() < 16) s += ' ';
  if (s.length() > 16) s = s.substring(0, 16);
  if (s == cache[row]) return;
  cache[row] = s;
  if (!lcdOk) return;
  lcdCmd(0x80 | (row ? 0x40 : 0x00));
  for (int i = 0; i < 16; i++) lcdSend((uint8_t)s[i], 1);
}

String center(String s) {
  int pad = (16 - (int)s.length()) / 2;
  String o = "";
  for (int i = 0; i < pad; i++) o += ' ';
  return o + s;
}

String bar(int filled, int width) {          // progress bar of full blocks and dots
  String b = "";
  for (int i = 0; i < width; i++) b += (i < filled) ? CH_BLOCK : '.';
  return b;
}

void bootStep(int step, int steps, const String &what) {   // splash screen with progress bar
  lcdLine(0, center("SmartMedBox v4"));
  lcdLine(1, bar((step * 10) / steps, 10) + " " + what);
  logln("[boot] " + what);
}

void scanI2C() {
  logln("I2C scan:");
  bool lcdFound = false;
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) {
      String what = (a == 0x68) ? " (DS3231 RTC)" : (a == 0x57) ? " (RTC EEPROM)" : "";
      if (((a >= 0x20 && a <= 0x27) || (a >= 0x38 && a <= 0x3F)) && !lcdFound) {
        lcdAddr = a; lcdFound = true; what = " (LCD backpack - using this)";
      }
      logln("  found 0x" + String(a, HEX) + what);
    }
  }
  lcdOk = lcdFound;
  if (!lcdFound) logln("  NO LCD found: check SDA/SCL, VCC(5V), GND and the contrast screw");
}

// ------------------------------------------------------------------
// RTC DS3231 driver
// ------------------------------------------------------------------
uint8_t bcd2dec(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
uint8_t dec2bcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

bool rtcRead(Tm &t) {
  Wire.beginTransmission(0x68);
  Wire.write((uint8_t)0);
  if (Wire.endTransmission() != 0) return false;
  if (Wire.requestFrom(0x68, 7) != 7) return false;
  t.s  = bcd2dec(Wire.read() & 0x7F);
  t.mi = bcd2dec(Wire.read() & 0x7F);
  t.h  = bcd2dec(Wire.read() & 0x3F);
  Wire.read();
  t.d  = bcd2dec(Wire.read() & 0x3F);
  t.mo = bcd2dec(Wire.read() & 0x1F);
  t.y  = 2000 + bcd2dec(Wire.read());
  return true;
}

int dayOfWeek(int y, int m, int d) {
  static const int tt[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  if (m < 3) y -= 1;
  return (y + y / 4 - y / 100 + y / 400 + tt[m - 1] + d) % 7;
}

void rtcWrite(const Tm &t) {
  Wire.beginTransmission(0x68);
  Wire.write((uint8_t)0);
  Wire.write(dec2bcd(t.s)); Wire.write(dec2bcd(t.mi)); Wire.write(dec2bcd(t.h));
  Wire.write(dec2bcd(dayOfWeek(t.y, t.mo, t.d) + 1));
  Wire.write(dec2bcd(t.d)); Wire.write(dec2bcd(t.mo)); Wire.write(dec2bcd(t.y - 2000));
  Wire.endTransmission();
  Wire.beginTransmission(0x68); Wire.write((uint8_t)0x0F); Wire.write((uint8_t)0x00); Wire.endTransmission();
}

void compileTime(Tm &t) {
  const char *d = __DATE__;
  const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
  char m[4] = {d[0], d[1], d[2], 0};
  const char *p = strstr(months, m);
  t.mo = p ? (int)(p - months) / 3 + 1 : 1;
  t.d = atoi(d + 4); t.y = atoi(d + 7);
  const char *tm = __TIME__;
  t.h = atoi(tm); t.mi = atoi(tm + 3); t.s = atoi(tm + 6);
}

bool syncRtcFromNtp() {
  configTime(19800, 0, "pool.ntp.org", "time.google.com");     // IST
  struct tm t;
  if (!getLocalTime(&t, 8000)) return false;
  Tm n = {t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec};
  rtcWrite(n);
  return true;
}

// ------------------------------------------------------------------
// DFPlayer Mini driver
// ------------------------------------------------------------------
void dfpSend(uint8_t cmd, uint16_t param) {
  uint8_t b[10] = {0x7E, 0xFF, 0x06, cmd, 0x00, (uint8_t)(param >> 8), (uint8_t)(param & 0xFF), 0, 0, 0xEF};
  uint16_t sum = 0;
  for (int i = 1; i < 7; i++) sum += b[i];
  uint16_t cs = 0 - sum;
  b[7] = cs >> 8; b[8] = cs & 0xFF;
  Serial2.write(b, 10);
  delay(30);
}
void dfpPlay(int n) { dfpSend(DFP_PLAY_CMD, n); }
void dfpInit() {
  Serial2.begin(9600, SERIAL_8N1, DFP_RX_PIN, DFP_TX_PIN);
  delay(1000);
  dfpSend(0x0C, 0); delay(1500);
  dfpSend(0x09, 2); delay(300);
  dfpSend(0x06, VOLUME); delay(100);
}

// ------------------------------------------------------------------
// Helpers
// ------------------------------------------------------------------
String two(int v) { return (v < 10 ? "0" : "") + String(v); }
String hhmm(int h, int m) { return two(h) + ":" + two(m); }

void showMsg(const String &a, const String &b) {
  msgUntil = millis() + MSG_MS;
  lcdLine(0, a); lcdLine(1, b);
}

void beep(int times, int ms) {
  for (int i = 0; i < times; i++) {
    digitalWrite(BUZZER_PIN, HIGH); delay(ms);
    digitalWrite(BUZZER_PIN, LOW);  delay(ms);
  }
}

String urlEncode(const String &s) {
  String out = "";
  const char *hex = "0123456789ABCDEF";
  for (unsigned int i = 0; i < s.length(); i++) {
    unsigned char c = (unsigned char)s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
    else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
  }
  return out;
}

String last10(const String &num) {           // compare phone numbers by their last 10 digits
  String d = "";
  for (unsigned int i = 0; i < num.length(); i++) if (isdigit((unsigned char)num[i])) d += num[i];
  return d.length() > 10 ? d.substring(d.length() - 10) : d;
}

// ------------------------------------------------------------------
// GSM (SIM800L / SIM900A) - AT commands on UART1
// ------------------------------------------------------------------
String gsmCmd(const String &cmd, const char *expect, unsigned long timeout) {
  while (gsm.available()) gsm.read();
  gsm.print(cmd); gsm.print("\r");
  String r = "";
  unsigned long s = millis();
  while (millis() - s < timeout) {
    while (gsm.available()) r += (char)gsm.read();
    if (r.indexOf(expect) >= 0 || r.indexOf("ERROR") >= 0) break;
    delay(5);
  }
  return r;
}

bool gsmInit() {
  gsm.begin(9600, SERIAL_8N1, GSM_RX_PIN, GSM_TX_PIN);
  delay(300);
  for (int i = 0; i < 5; i++) {
    if (gsmCmd("AT", "OK", 800).indexOf("OK") >= 0) {
      gsmCmd("ATE0", "OK", 500);                       // no echo
      gsmCmd("AT+CMGF=1", "OK", 1000);                 // SMS text mode
      gsmCmd("AT+CSCS=\"GSM\"", "OK", 1000);
      gsmCmd("AT+CNMI=2,2,0,0,0", "OK", 1000);         // push new SMS straight to the serial port
      gsmCmd("AT+CMGD=1,4", "OK", 5000);               // empty the SIM inbox
      return true;
    }
    delay(500);
  }
  return false;
}

void gsmPoll() {                                       // signal + registration, every 30 s
  if (!gsmOk) return;
  String r = gsmCmd("AT+CSQ", "OK", 1000);
  int p = r.indexOf("+CSQ:");
  if (p >= 0) { gsmCsq = r.substring(p + 5).toInt(); if (gsmCsq == 99) gsmCsq = 0; }
  r = gsmCmd("AT+CREG?", "OK", 1000);
  gsmReg = r.indexOf(",1") >= 0 || r.indexOf(",5") >= 0;
}

bool gsmSendSms(const String &text) {
  if (!gsmOk) return false;
  String msg = text.length() > 159 ? text.substring(0, 159) : text;   // one SMS = 160 characters
  gsmCmd("AT+CMGF=1", "OK", 1000);
  String r = gsmCmd(String("AT+CMGS=\"") + CARETAKER_PHONE + "\"", ">", 3000);
  if (r.indexOf(">") < 0) { logln("GSM: no '>' prompt"); gsm.write(27); return false; }
  gsm.print(msg);
  gsm.write(26);                                       // Ctrl+Z sends
  String res = "";
  unsigned long s = millis();
  while (millis() - s < 20000) {
    while (gsm.available()) res += (char)gsm.read();
    if (res.indexOf("+CMGS") >= 0 || res.indexOf("ERROR") >= 0) break;
    delay(20);
  }
  bool ok = res.indexOf("+CMGS") >= 0;
  logln(String("GSM SMS ") + (ok ? "sent" : "FAILED"));
  return ok;
}

void gsmCall() {
  if (!gsmOk || !gsmReg) return;
  logln("GSM: calling caretaker");
  lcdLine(1, IC_SIG " Calling...");
  gsmCmd(String("ATD") + CARETAKER_PHONE + ";", "OK", 5000);
  unsigned long s = millis();
  while (millis() - s < (unsigned long)CALL_RING_SEC * 1000UL) { server.handleClient(); delay(50); }
  gsmCmd("ATH", "OK", 2000);
}

void handleSmsCommand(const String &sender, String body);

void gsmReadIncoming() {                              // "+CMT: "<number>",...  then the SMS text
  while (gsmOk && gsm.available()) {
    char c = gsm.read();
    if (c == '\r') continue;
    if (c != '\n') { gsmLine += c; continue; }
    String line = gsmLine; gsmLine = "";
    line.trim();
    if (!line.length()) continue;
    if (smsBodyNext) { smsBodyNext = false; handleSmsCommand(smsSender, line); continue; }
    if (line.startsWith("+CMT:")) {
      int a = line.indexOf('"'), b = line.indexOf('"', a + 1);
      smsSender = (a >= 0 && b > a) ? line.substring(a + 1, b) : "";
      smsBodyNext = true;
    } else if (line == "RING") {
      gsmCmd("ATH", "OK", 1000);                      // reject incoming calls
    }
  }
}

// ------------------------------------------------------------------
// WiFi, OTA, web page
// ------------------------------------------------------------------
bool ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (apMode) return false;
  WiFi.reconnect();
  unsigned long s = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - s < 5000) delay(100);
  return WiFi.status() == WL_CONNECTED;
}

void startOta() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() {
    digitalWrite(BUZZER_PIN, LOW); digitalWrite(LED_PIN, LOW);
    lcdLine(0, "OTA UPDATE"); lcdLine(1, "Do not power off");
  });
  ArduinoOTA.onProgress([](unsigned int p, unsigned int t) {
    int pct = (p * 100) / t;
    lcdLine(1, bar(pct / 10, 10) + " " + String(pct) + "%");
  });
  ArduinoOTA.onEnd([]() { lcdLine(0, "Update done"); lcdLine(1, "Restarting..."); });
  ArduinoOTA.onError([](ota_error_t e) { lcdLine(0, "OTA FAILED"); lcdLine(1, "Error " + String((int)e)); });
  ArduinoOTA.begin();
  otaStarted = true;
  logln("OTA ready: " + String(OTA_HOSTNAME) + " at " + WiFi.localIP().toString());
}

String statusText();

bool authOk() {
  if (!server.authenticate("admin", OTA_PASSWORD)) { server.requestAuthentication(); return false; }
  return true;
}

String webPage() {
  String h = "<html><head><meta name='viewport' content='width=device-width,initial-scale=1'>";
  h += "<meta http-equiv='refresh' content='5'><title>SmartMedBox</title></head>";
  h += "<body style='font-family:sans-serif;max-width:600px;margin:20px'><h2>SmartMedBox</h2><p>";
  h += statusText();
  h += "</p><p><a href='/test'>Test reminder</a> | <a href='/report'>Send report</a> | "
       "<a href='/update'>Firmware update</a> | <a href='/wifi'>WiFi setup</a></p></body></html>";
  return h;
}

void redirectHome() { server.sendHeader("Location", "/"); server.send(303); }

void startWeb() {
  server.on("/", HTTP_GET, []() { if (authOk()) server.send(200, "text/html", webPage()); });
  server.on("/test", HTTP_GET, []() { if (!authOk()) return; webTestReq = true; redirectHome(); });
  server.on("/report", HTTP_GET, []() { if (!authOk()) return; webReportReq = true; redirectHome(); });
  server.on("/wifi", HTTP_GET, []() {
    if (!authOk()) return;
    server.send(200, "text/html",
      "<html><head><meta name='viewport' content='width=device-width,initial-scale=1'></head>"
      "<body style='font-family:sans-serif;margin:20px'><h3>WiFi setup</h3>"
      "<form method='POST' action='/wifi'>WiFi name<br><input name='ssid' style='width:100%'><br><br>"
      "Password<br><input name='pass' type='password' style='width:100%'><br><br>"
      "<input type='submit' value='Save and restart'></form></body></html>");
  });
  server.on("/wifi", HTTP_POST, []() {
    if (!authOk()) return;
    String ssid = server.arg("ssid"), pass = server.arg("pass");
    if (ssid.length() == 0) { server.send(400, "text/plain", "WiFi name is empty"); return; }
    prefs.putString("ssid", ssid); prefs.putString("pass", pass);
    server.send(200, "text/plain", "Saved. Restarting - watch the LCD for the new IP address.");
    delay(1000); ESP.restart();
  });
  server.on("/update", HTTP_GET, []() {
    if (!authOk()) return;
    server.send(200, "text/html",
      "<html><body style='font-family:sans-serif;margin:20px'><h3>Firmware update</h3>"
      "<form method='POST' action='/update' enctype='multipart/form-data'>"
      "<input type='file' name='update' accept='.bin'><br><br><input type='submit' value='Upload'></form></body></html>");
  });
  server.on("/update", HTTP_POST, []() {
    if (!authOk()) return;
    bool bad = Update.hasError();
    server.sendHeader("Connection", "close");
    server.send(200, "text/plain", bad ? "Update FAILED" : "Update OK - restarting");
    delay(800);
    if (!bad) ESP.restart();
  }, []() {
    if (!server.authenticate("admin", OTA_PASSWORD)) return;
    HTTPUpload &up = server.upload();
    if (up.status == UPLOAD_FILE_START) { lcdLine(0, "WEB UPDATE"); lcdLine(1, "Uploading..."); Update.begin(UPDATE_SIZE_UNKNOWN); }
    else if (up.status == UPLOAD_FILE_WRITE) Update.write(up.buf, up.currentSize);
    else if (up.status == UPLOAD_FILE_END) Update.end(true);
  });
  server.begin();
}

// ------------------------------------------------------------------
// Alerts: GSM SMS first, WhatsApp as a second channel
// ------------------------------------------------------------------
bool sendWhatsApp(const String &text) {
  if (String(CALLMEBOT_KEY).startsWith("YOUR_")) return false;
  if (!ensureWifi()) { logln("WiFi down - WhatsApp not sent"); return false; }
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = String("https://api.callmebot.com/whatsapp.php?phone=") + urlEncode(CARETAKER_PHONE) +
               "&text=" + urlEncode(text) + "&apikey=" + CALLMEBOT_KEY;
  http.setTimeout(8000);
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  http.end();
  logln("WhatsApp HTTP " + String(code));
  return code == 200;
}

void notify(const String &msg) {
  logln("ALERT: " + msg);
  lcdLine(1, IC_SIG " Sending alert");
  bool sms = gsmSendSms(msg);
  bool wa = sendWhatsApp(msg);
  if (!sms && !wa) logln("No alert channel worked (check GSM signal / WiFi / CallMeBot key)");
}

String progressText() {
  String s = String("Today: taken ") + takenToday + "/" + NUM_DOSES + ", missed " + missedToday +
             ". Pills left " + lastCount + "/" + TOTAL;
  if (!isnan(temperature)) s += String(". Temp ") + (int)temperature + "C, hum " + (int)humidity + "%";
  return s;
}

String statusText() {
  return String("Time ") + hhmm(now_.h, now_.mi) + " | " + progressText() +
         " | WiFi " + (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String(apMode ? "own hotspot" : "down")) +
         " | GSM " + (gsmOk ? (gsmReg ? "ok, signal " + String(gsmCsq) + "/31" : String("no network")) : String("off")) +
         " | state " + (state == WINDOW ? "REMINDER" : "idle");
}

void sendDailyReport() { notify(String("SmartMedBox daily report for ") + PATIENT + ". " + progressText()); }

void handleSmsCommand(const String &sender, String body) {
  body.trim(); body.toUpperCase();
  logln("SMS from " + sender + ": " + body);
  if (last10(sender) != last10(CARETAKER_PHONE)) { logln("  ignored (not the caretaker)"); return; }
  if (body == "STATUS" || body == "REPORT") gsmSendSms(String("SmartMedBox: ") + progressText());
  else gsmSendSms("SmartMedBox commands: STATUS, REPORT");
}

// ------------------------------------------------------------------
// FSR reading and pill counting
// ------------------------------------------------------------------
float readFsr() {
  long sum = 0;
  for (int i = 0; i < 30; i++) { sum += analogRead(FSR_PIN); delay(2); }
  return sum / 30.0;
}

float waitStable() {
  float prev = readFsr();
  int hits = 0;
  unsigned long start = millis();
  while (hits < STABLE_NEED && millis() - start < 6000) {
    float v = readFsr();
    if (fabs(v - prev) < STABLE_BAND) hits++; else hits = 0;
    prev = v;
  }
  return prev;
}

int countFromReading(float v) {
  int best = 0;
  float bestDiff = fabs(v - level[0]);
  for (int n = 1; n <= TOTAL; n++) {
    float d = fabs(v - level[n]);
    if (d < bestDiff) { bestDiff = d; best = n; }
  }
  return best;
}

void waitPress(const String &a, const String &b) {
  lcdLine(0, a); lcdLine(1, b);
  logln(a + " - press the button (or type ok)");
  while (digitalRead(BTN_PIN) == HIGH) {
    if (pollLine().equalsIgnoreCase("ok")) return;
    if (otaStarted) ArduinoOTA.handle();
    delay(10);
  }
  delay(40);
  while (digitalRead(BTN_PIN) == LOW) delay(10);
}

void learnLevels() {
  while (true) {
    waitPress("Setup 1/" + String(TOTAL + 1) + ": EMPTY", "tray, press btn");
    lcdLine(0, "Hold still..."); lcdLine(1, "");
    level[0] = waitStable(); beep(1, 100);
    for (int n = 1; n <= TOTAL; n++) {
      waitPress("Setup " + String(n + 1) + "/" + String(TOTAL + 1) + ": " + String(n) + IC_PILL, "place, press btn");
      lcdLine(0, "Hold still..."); lcdLine(1, "");
      level[n] = waitStable(); beep(1, 100);
      logln("Level " + String(n) + " = " + String(level[n]));
    }
    bool ok = true;
    for (int n = 1; n <= TOTAL; n++) if (level[n] - level[n - 1] < 2 * STABLE_BAND) ok = false;
    if (ok) break;
    lcdLine(0, IC_X " Levels too close"); lcdLine(1, "Use heavier pills");
    beep(3, 200); delay(2500);
  }
  for (int n = 0; n <= TOTAL; n++) prefs.putFloat(("lv" + String(n)).c_str(), level[n]);
  prefs.putBool("learned", true);
  lastCount = TOTAL;
  refillSent = false;
  showMsg(IC_OK " Setup saved", "");
  logln("Levels saved");
}

bool loadLevels() {
  if (!prefs.getBool("learned", false)) return false;
  for (int n = 0; n <= TOTAL; n++) level[n] = prefs.getFloat(("lv" + String(n)).c_str(), 0);
  return true;
}

// ------------------------------------------------------------------
// Reminder window
// ------------------------------------------------------------------
void stopAlarm() { alarmOn = false; voice2Pending = false; digitalWrite(BUZZER_PIN, LOW); }

void startWindow(int idx) {
  if (lastCount == 0) {
    showMsg(IC_X " BOX IS EMPTY", "Please refill");
    notify(String("SmartMedBox: box is EMPTY at ") + hhmm(DOSES[idx].hour, DOSES[idx].minute) + ". Please refill.");
    missedToday++;
    return;
  }
  state = WINDOW;
  activeDose = idx;
  windowStart = millis();
  nextAlarmAt = windowStart;
  refCount = lastCount;
  silenced = false;
  alarmOn = false;
  digitalWrite(LED_PIN, HIGH);
  logln("Reminder window started for dose " + String(idx + 1));
}

void startAlarm() {
  alarmOn = true;
  alarmEndAt = millis() + (unsigned long)ALARM_SEC * 1000UL;
  nextAlarmAt += (unsigned long)REPEAT_MIN * 60000UL;
  dfpPlay(1);
  voice2At = millis() + 5000;
  voice2Pending = true;
  logln("ALARM: time to take medicine");
}

void finishDose(bool taken) {
  stopAlarm();
  digitalWrite(LED_PIN, LOW);
  String t = hhmm(DOSES[activeDose].hour, DOSES[activeDose].minute);
  state = IDLE;
  activeDose = -1;
  if (taken) {
    takenToday++;
    showMsg(IC_OK " PILL TAKEN", "Drink water " IC_DROP);
    dfpPlay(2);
    notify(String("SmartMedBox: ") + PATIENT + " TOOK the " + t + " pill. " + progressText());
  } else {
    missedToday++;
    showMsg(IC_X " PILL NOT TAKEN", "Caretaker told");
    beep(3, 300);
    notify(String("SmartMedBox ALERT: ") + PATIENT + " did NOT take the " + t + " pill. " + progressText());
    if (CALL_ON_MISS) gsmCall();
  }
}

void onCountChange(int newCount) {
  if (newCount < lastCount) {
    lastCount = newCount;
    showMsg(IC_PILL " PILL REMOVED", "Left: " + String(newCount) + "/" + String(TOTAL));
    beep(2, 120);
    logln("Pill removed, left " + String(newCount));
    if (state == WINDOW && newCount < refCount) { delay(1200); finishDose(true); }
    if (newCount <= REFILL_AT && !refillSent) {
      refillSent = true;
      notify(String("SmartMedBox: only ") + newCount + " pill(s) left. Please refill soon.");
    }
  } else if (newCount > lastCount) {
    lastCount = newCount;
    showMsg(IC_X " PILL NOT TAKEN", "Pill put back");
    beep(1, 400);
    logln("Pill put back, now " + String(newCount));
    if (newCount > REFILL_AT) refillSent = false;
  }
}

// ------------------------------------------------------------------
// Button: 0 none, 1 short, 2 long (3 s)
// ------------------------------------------------------------------
int readButton() {
  static bool down = false;
  static unsigned long t0 = 0;
  bool pressed = (digitalRead(BTN_PIN) == LOW);
  if (pressed && !down) { down = true; t0 = millis(); }
  if (pressed && down && millis() - t0 >= 3000) lcdLine(1, "Release: setup");
  if (!pressed && down) {
    down = false;
    unsigned long d = millis() - t0;
    if (d >= 3000) return 2;
    if (d >= 40) return 1;
  }
  return 0;
}

// ------------------------------------------------------------------
// Environment, commands
// ------------------------------------------------------------------
void checkEnvironment() {
  if (lastEnv != 0 && millis() - lastEnv < 10000) return;
  lastEnv = millis();
  float t = dht.readTemperature(), h = dht.readHumidity();
  if (!isnan(t)) temperature = t;
  if (!isnan(h)) humidity = h;
  bool bad = (!isnan(t) && t > TEMP_MAX) || (!isnan(h) && h > HUM_MAX);
  if (bad && (!envAlertedOnce || millis() - lastEnvAlert > 3600000UL)) {
    envAlertedOnce = true;
    lastEnvAlert = millis();
    showMsg(IC_TEMP " STORAGE ALERT", String((int)t) + CH_DEG "C  " + String((int)h) + "%");
    notify(String("SmartMedBox: medicine storage unsafe. Temp ") + String(t, 1) + " C, humidity " +
           String(h, 0) + " %. Please move the box.");
  }
  if (!bad) envAlertedOnce = false;
}

void processCommand(String c) {
  c.toLowerCase();
  if (c == "status")       logln(statusText());
  else if (c == "test")    { if (state == IDLE) startWindow(0); else logln("Already in a reminder"); }
  else if (c == "relearn") { learnLevels(); stableHits = 0; }
  else if (c == "report")  sendDailyReport();
  else if (c == "gsm")     { gsmPoll(); logln(String("GSM ") + (gsmOk ? "found" : "NOT found") + ", network " + (gsmReg ? "yes" : "no") + ", signal " + gsmCsq + "/31"); }
  else if (c == "sms")     gsmSendSms("SmartMedBox test SMS. " + progressText());
  else if (c == "call")    gsmCall();
  else if (c.startsWith("at")) { c.toUpperCase(); logln(gsmCmd(c, "OK", 3000)); }   // raw AT command for testing
  else if (c == "help")    logln("Commands: status, test, relearn, report, gsm, sms, call, AT..., help");
  else if (c.length())     logln("Unknown command. Type help");
}

// ------------------------------------------------------------------
// LCD dashboard
//   Row 0 (always):  12:45:07  [wifi][gsm] 3[pill]
//   Row 1 (rotates): next dose countdown / temperature & humidity / today taken-missed / pills left
//   During a reminder: blinking TAKE MEDICINE + time-left bar
// ------------------------------------------------------------------
int minutesToNextDose(int &idx) {
  int nowMin = now_.h * 60 + now_.mi;
  int best = 100000;
  idx = 0;
  for (int i = 0; i < NUM_DOSES; i++) {
    int m = DOSES[i].hour * 60 + DOSES[i].minute - nowMin;
    if (m <= 0) m += 1440;                             // already passed today -> tomorrow
    if (m < best) { best = m; idx = i; }
  }
  return best;
}

void updateScreen() {
  if (millis() < msgUntil) return;
  unsigned long ms = millis();

  if (state == WINDOW) {
    unsigned long el = ms - windowStart;
    int leftSec = (int)((unsigned long)WINDOW_MIN * 60UL - el / 1000UL);
    if (leftSec < 0) leftSec = 0;
    if ((ms / 600) % 2 == 0) lcdLine(0, IC_BELL " TAKE MEDICINE " IC_BELL);
    else lcdLine(0, center("Dose " + String(activeDose + 1) + " " + hhmm(DOSES[activeDose].hour, DOSES[activeDose].minute)));
    int filled = (leftSec * 10) / (WINDOW_MIN * 60);
    lcdLine(1, bar(filled, 10) + " " + String(leftSec / 60) + ":" + two(leftSec % 60));
    return;
  }

  char t[9];
  snprintf(t, sizeof(t), "%02d:%02d:%02d", now_.h, now_.mi, now_.s);
  String top = String(t) + "  ";
  top += (WiFi.status() == WL_CONNECTED) ? IC_WIFI : (apMode ? "A" : " ");
  top += (gsmOk && gsmReg) ? IC_SIG : (gsmOk ? "?" : " ");
  top += " " + String(lastCount) + IC_PILL;
  lcdLine(0, top);

  int page = (ms / PAGE_MS) % 4;
  if (page == 0) {
    int idx, m = minutesToNextDose(idx);
    lcdLine(1, IC_BELL "Next " + hhmm(DOSES[idx].hour, DOSES[idx].minute) + " " + String(m / 60) + "h" + two(m % 60));
  } else if (page == 1) {
    if (isnan(temperature)) lcdLine(1, IC_TEMP " sensor wait..");
    else lcdLine(1, IC_TEMP + String(temperature, 1) + CH_DEG "C  " IC_DROP + String((int)humidity) + "%");
  } else if (page == 2) {
    lcdLine(1, "Today " IC_OK + String(takenToday) + " " IC_X + String(missedToday) + " of " + String(NUM_DOSES));
  } else {
    String p = "Pills ";
    for (int i = 0; i < TOTAL; i++) p += (i < lastCount) ? IC_PILL : ".";
    lcdLine(1, p + " " + String(lastCount) + "/" + String(TOTAL));
  }
}

// ------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(300);
  pinMode(BTN_PIN, INPUT_PULLUP);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  digitalWrite(LED_PIN, LOW);
  analogReadResolution(12);
  analogSetPinAttenuation(FSR_PIN, ADC_11db);
  logln("\nSmartMedBox v4 starting");

  const int STEPS = 6;
  Wire.begin(21, 22);
  Wire.setClock(100000);
  scanI2C();
  if (lcdOk) lcdInit();
  else logln("LCD not detected: no text will be shown. Check SDA/SCL wires.");
  bootStep(1, STEPS, "LCD");

  dht.begin();
  bootStep(2, STEPS, "Voice");
  dfpInit();

  bootStep(3, STEPS, "GSM");
  if (USE_GSM) {
    gsmOk = gsmInit();
    logln(gsmOk ? "GSM module found" : "GSM module NOT found (check TX/RX swap, power, GND)");
    if (gsmOk) gsmPoll();
  }

  bootStep(4, STEPS, "WiFi");
  prefs.begin("medbox", false);
  String wifiName = prefs.getString("ssid", WIFI_SSID);
  String wifiPass = prefs.getString("pass", WIFI_PASS);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(OTA_HOSTNAME);
  WiFi.begin(wifiName.c_str(), wifiPass.c_str());
  unsigned long s = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - s < 12000) delay(200);

  bool synced = false;
  if (WiFi.status() == WL_CONNECTED) {
    logln("WiFi connected, IP " + WiFi.localIP().toString());
    showMsg(IC_WIFI " WiFi connected", WiFi.localIP().toString());
    delay(3000);
    synced = syncRtcFromNtp();
    startOta();
  } else {
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(AP_SSID, AP_PASS);
    apMode = true;
    logln("Home WiFi not found. Own WiFi '" + String(AP_SSID) + "' started, open http://192.168.4.1/");
    showMsg("WiFi: " + String(AP_SSID), "192.168.4.1");
    delay(4000);
  }
  startWeb();

  bootStep(5, STEPS, "Clock");
  rtcOk = rtcRead(now_);
  if (!rtcOk) { logln("RTC not found (check SDA/SCL, VCC, GND)"); showMsg(IC_X " RTC not found", "check wiring"); delay(1500); }
  else if (!synced && now_.y < 2025) { Tm c; compileTime(c); rtcWrite(c); rtcRead(now_); logln("RTC set from compile time"); }

  bootStep(6, STEPS, "Pills");
  bool relearn = (digitalRead(BTN_PIN) == LOW);
  if (relearn || !loadLevels()) {
    while (digitalRead(BTN_PIN) == LOW) delay(10);
    learnLevels();
  } else {
    lastCount = countFromReading(waitStable());
  }
  showMsg(IC_OK " Ready", "Pills left " + String(lastCount) + "/" + String(TOTAL));
  beep(1, 150);
  logln("Ready. Type help for commands.");
  logln(statusText());
}

void loop() {
  unsigned long ms = millis();

  server.handleClient();
  if (otaStarted) ArduinoOTA.handle();
  else if (WiFi.status() == WL_CONNECTED) startOta();
  if (webTestReq) { webTestReq = false; if (state == IDLE) startWindow(0); }
  if (webReportReq) { webReportReq = false; sendDailyReport(); }
  if (!apMode && WiFi.status() != WL_CONNECTED && ms - lastWifiTry > 30000) { lastWifiTry = ms; WiFi.reconnect(); }

  gsmReadIncoming();
  if (gsmOk && ms - lastGsmPoll > 30000) { lastGsmPoll = ms; gsmPoll(); }

  String line = pollLine();
  if (line.length()) processCommand(line);

  if (ms - lastRtcRead > 250) { lastRtcRead = ms; Tm t; if (rtcRead(t)) now_ = t; }
  if (now_.d != lastDay) { lastDay = now_.d; takenToday = 0; missedToday = 0; }

  int minuteKey = now_.d * 1440 + now_.h * 60 + now_.mi;
  if (state == IDLE && minuteKey != lastMinuteFired) {
    for (int i = 0; i < NUM_DOSES; i++) {
      if (DOSES[i].hour == now_.h && DOSES[i].minute == now_.mi) { lastMinuteFired = minuteKey; startWindow(i); break; }
    }
  }

  float v = readFsr();
  if (fabs(v - lastReading) < STABLE_BAND) stableHits++; else stableHits = 0;
  lastReading = v;
  if (stableHits >= STABLE_NEED) { int c = countFromReading(v); if (c != lastCount) onCountChange(c); }
  if (ms - lastDbg > 5000) { lastDbg = ms; logln("FSR=" + String((int)v) + " count=" + String(lastCount)); }

  if (state == WINDOW) {
    unsigned long el = ms - windowStart;
    if (!alarmOn && el < (unsigned long)WINDOW_MIN * 60000UL && ms >= nextAlarmAt && !silenced) startAlarm();
    if (alarmOn) {
      digitalWrite(BUZZER_PIN, ((ms / 250) % 2 == 0) ? HIGH : LOW);
      if (voice2Pending && ms >= voice2At) { voice2Pending = false; dfpPlay(1); }
      if (ms >= alarmEndAt) stopAlarm();
    }
    if (el >= (unsigned long)WINDOW_MIN * 60000UL) finishDose(false);
  }

  int b = readButton();
  if (b == 1) {
    if (state == WINDOW) { silenced = true; stopAlarm(); showMsg(IC_BELL " Alarm silenced", "Take the pill"); }
    else startWindow(0);
  } else if (b == 2) {
    if (state == WINDOW) { stopAlarm(); digitalWrite(LED_PIN, LOW); state = IDLE; }
    learnLevels();
    stableHits = 0;
  }

  checkEnvironment();
  if (now_.h == REPORT_HOUR && now_.mi == REPORT_MIN && lastReportDay != now_.d) { lastReportDay = now_.d; sendDailyReport(); }
  updateScreen();
}
