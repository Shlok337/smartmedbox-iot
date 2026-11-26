/*
  SmartMedBox v3  -  WiFi (OTA + web page + browser upload) + Bluetooth + WhatsApp/SMS alerts

  Hardware:
    ESP32 DevKit V1
    FSR (2-wire): pin1 -> 3V3, pin2 -> GPIO34 and 10k resistor to GND
    16x2 LCD with I2C backpack, DS3231 RTC : SDA GPIO21, SCL GPIO22 (shared)
    DHT22 OUT -> GPIO32
    DFPlayer Mini: RX (via 1k) <- GPIO26, TX -> GPIO27, speaker on SPK_1/SPK_2
    Push button -> GPIO14 (other leg GND)
    Buzzer (+)  -> GPIO25
    LED (via 220R) -> GPIO13

  Libraries to install: "DHT sensor library" (Adafruit) + "Adafruit Unified Sensor".
  Everything else (LCD, RTC, DFPlayer, OTA, Bluetooth, WiFi) is built into this
  sketch or the ESP32 core, so no other library is needed.

  Arduino IDE: Tools > Board > ESP32 Dev Module
               Tools > Partition Scheme > "Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)"
  First upload must be by USB. After that, pick the network port
  "smartmedbox" under Tools > Port and upload over WiFi.
  Keep the OTA part in every future version, or OTA stops working.

  SD card (FAT32): create a folder named MP3 containing
    0001.mp3 = "Time to take your medicine"
    0002.mp3 = "Pill taken. Please drink a glass of water"

  Sketch too big? ("text section exceeds available space")
    - keep USE_BT 0 (Bluetooth off), or
    - Tools > Partition Scheme > Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS) and set USE_BT 1

  Connecting the box to WiFi without editing the code:
    Phone/laptop -> join WiFi "SmartMedBox" (password medbox1234) -> open
    http://192.168.4.1/wifi -> type your WiFi name and password -> Save.
    (login: admin / OTA_PASSWORD). The box restarts and shows its new IP on the LCD.

  WiFi control (after the first USB upload):
    1) Arduino IDE: Tools > Port > network port "smartmedbox" (same WiFi as the laptop)
    2) Browser: open  http://<ip shown on the LCD>/   user: admin   password: OTA_PASSWORD
       The page shows the live status, has Test/Report buttons and an Update page where
       you upload a .bin (Arduino IDE: Sketch > Export Compiled Binary).
    3) If the home WiFi is not found, the box starts its own WiFi "SmartMedBox"
       (password medbox1234). Connect to it and open http://192.168.4.1/
  ESP32 supports 2.4 GHz WiFi only (not 5 GHz).

  Alarm behaviour: at each scheduled time the alarm sounds for ALARM_SEC seconds,
  and repeats every REPEAT_MIN minutes until WINDOW_MIN minutes have passed.
  Weight drop inside the window = PILL TAKEN. No drop = PILL NOT TAKEN.

  Commands (Serial Monitor 115200, or Bluetooth terminal app "SmartMedBox"):
    status  test  relearn  report  help      (type  ok  during relearn instead of the button)
*/

#include <Wire.h>
#define USE_BT 0          // 0 = Bluetooth off (sketch fits the default partition)
                          // 1 = Bluetooth on: needs Partition Scheme "Minimal SPIFFS (1.9MB APP with OTA)"

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <Update.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#if USE_BT
#include <BluetoothSerial.h>
#endif
#include <time.h>
#include <DHT.h>

// ============================ USER SETTINGS ============================
const char* WIFI_SSID = "YOUR_WIFI_NAME";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";

const char* CARETAKER_PHONE = "+91XXXXXXXXXX";   // caretaker number, used for WhatsApp and SMS
const char* PATIENT         = "Patient";

// WhatsApp (free, CallMeBot). Leave as is to switch WhatsApp off.
const char* CALLMEBOT_KEY   = "YOUR_CALLMEBOT_KEY";

// SMS through Twilio. Leave empty ("") to switch SMS off.
const char* TWILIO_SID      = "";
const char* TWILIO_TOKEN    = "";
const char* TWILIO_FROM     = "";                // your Twilio number, e.g. +1xxxxxxxxxx

const char* OTA_HOSTNAME    = "smartmedbox";
const char* OTA_PASSWORD    = "medbox123";       // also the web page password (user: admin). Change it.
const char* AP_SSID         = "SmartMedBox";     // own WiFi used if the home WiFi is not found
const char* AP_PASS         = "medbox1234";

struct Dose { uint8_t hour; uint8_t minute; };
const Dose DOSES[] = { {10, 0}, {14, 0}, {21, 0} };   // edit times here (24 h)
const int NUM_DOSES = sizeof(DOSES) / sizeof(DOSES[0]);

const int ALARM_SEC  = 10;   // alarm sounds this many seconds each time
const int REPEAT_MIN = 3;    // and repeats every 3 minutes
const int WINDOW_MIN = 10;   // total time allowed to take the pill

const int   TOTAL      = 3;      // pills on the sensor at the start
const int   REFILL_AT  = 1;      // refill alert when this many or fewer are left
const float TEMP_MAX   = 30.0;
const float HUM_MAX    = 65.0;
const int   VOLUME     = 22;     // 0-30
const int   REPORT_HOUR = 21, REPORT_MIN = 30;   // daily progress report time
// =======================================================================

#define FSR_PIN     34
#define BTN_PIN     14
#define BUZZER_PIN  25
#define LED_PIN     13
#define DHT_PIN     32
#define DFP_RX_PIN  27   // ESP32 receives from DFPlayer TX
#define DFP_TX_PIN  26   // ESP32 sends to DFPlayer RX (through 1k)
#define DFP_PLAY_CMD 0x12   // 0x12 = play /MP3/000N.mp3 ; use 0x03 if your files are in the root

const float STABLE_BAND = 25;    // ADC counts
const int   STABLE_NEED = 4;
const unsigned long MSG_MS = 2500;

struct Tm { int y, mo, d, h, mi, s; };

DHT dht(DHT_PIN, DHT22);
#if USE_BT
BluetoothSerial SerialBT;
#endif
WebServer server(80);
Preferences prefs;
bool webTestReq = false, webReportReq = false, apMode = false;

bool btOn = false, otaStarted = false, lcdOk = false, rtcOk = false;
uint8_t lcdAddr = 0x27;
const uint8_t LCD_BL = 0x08;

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
// Logging (USB serial + Bluetooth)
// ------------------------------------------------------------------
void logln(const String &s) {
  Serial.println(s);
#if USE_BT
  if (btOn && SerialBT.hasClient()) SerialBT.println(s);
#endif
}

String pollLine() {
  static String sb, bb;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') { if (sb.length()) { String r = sb; sb = ""; r.trim(); return r; } }
    else sb += c;
  }
#if USE_BT
  if (btOn) {
    while (SerialBT.available()) {
      char c = SerialBT.read();
      if (c == '\n' || c == '\r') { if (bb.length()) { String r = bb; bb = ""; r.trim(); return r; } }
      else bb += c;
    }
  }
#endif
  return "";
}

// ------------------------------------------------------------------
// LCD: built-in driver for HD44780 + PCF8574 I2C backpack (no library)
// ------------------------------------------------------------------
void i2cOut(uint8_t v) {
  Wire.beginTransmission(lcdAddr);
  Wire.write(v);
  Wire.endTransmission();
}
void lcdNibble(uint8_t nib, uint8_t rs) {
  uint8_t d = (nib & 0xF0) | LCD_BL | rs;
  i2cOut(d | 0x04);
  delayMicroseconds(2);
  i2cOut(d & ~0x04);
  delayMicroseconds(60);
}
void lcdSend(uint8_t v, uint8_t rs) {
  lcdNibble(v & 0xF0, rs);
  lcdNibble((v << 4) & 0xF0, rs);
}
void lcdCmd(uint8_t c) { lcdSend(c, 0); if (c <= 3) delay(3); }
void lcdInit() {
  delay(60);
  lcdNibble(0x30, 0); delay(6);
  lcdNibble(0x30, 0); delay(6);
  lcdNibble(0x30, 0); delay(2);
  lcdNibble(0x20, 0); delay(2);
  lcdCmd(0x28);   // 4-bit, 2 lines
  lcdCmd(0x0C);   // display on, no cursor
  lcdCmd(0x06);   // entry mode
  lcdCmd(0x01);   // clear
  delay(3);
}
void lcdBlocks() {                  // fills the screen with black blocks for 2.5 s (contrast check)
  if (!lcdOk) return;
  for (int r = 0; r < 2; r++) {
    lcdCmd(0x80 | (r ? 0x40 : 0x00));
    for (int i = 0; i < 16; i++) lcdSend(0xFF, 1);
  }
  delay(2500);
  lcdCmd(0x01);
  cache[0] = ""; cache[1] = "";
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

void scanI2C() {
  logln("I2C scan:");
  bool lcdFound = false;
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) {
      String what = (a == 0x68) ? " (DS3231 RTC)" : (a == 0x57) ? " (RTC EEPROM)" : "";
      if ((a >= 0x20 && a <= 0x27) || (a >= 0x38 && a <= 0x3F)) {
        if (!lcdFound) { lcdAddr = a; lcdFound = true; what = " (LCD backpack - using this)"; }
      }
      logln("  found 0x" + String(a, HEX) + what);
    }
  }
  lcdOk = lcdFound;
  if (!lcdFound) logln("  NO LCD found: check SDA/SCL, VCC(5V), GND, and that the I2C module is soldered on");
}

// ------------------------------------------------------------------
// RTC DS3231: built-in driver (no library)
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
  Wire.read();                                 // weekday register, not used
  t.d  = bcd2dec(Wire.read() & 0x3F);
  t.mo = bcd2dec(Wire.read() & 0x1F);
  t.y  = 2000 + bcd2dec(Wire.read());
  return true;
}

int dayOfWeek(int y, int m, int d) {           // 0 = Sunday
  static const int tt[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  if (m < 3) y -= 1;
  return (y + y / 4 - y / 100 + y / 400 + tt[m - 1] + d) % 7;
}

void rtcWrite(const Tm &t) {
  Wire.beginTransmission(0x68);
  Wire.write((uint8_t)0);
  Wire.write(dec2bcd(t.s));
  Wire.write(dec2bcd(t.mi));
  Wire.write(dec2bcd(t.h));
  Wire.write(dec2bcd(dayOfWeek(t.y, t.mo, t.d) + 1));
  Wire.write(dec2bcd(t.d));
  Wire.write(dec2bcd(t.mo));
  Wire.write(dec2bcd(t.y - 2000));
  Wire.endTransmission();
  Wire.beginTransmission(0x68);                // clear the oscillator-stop flag
  Wire.write((uint8_t)0x0F);
  Wire.write((uint8_t)0x00);
  Wire.endTransmission();
}

void compileTime(Tm &t) {
  const char *d = __DATE__;                    // "Oct 24 2026"
  const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
  char m[4] = {d[0], d[1], d[2], 0};
  const char *p = strstr(months, m);
  t.mo = p ? (int)(p - months) / 3 + 1 : 1;
  t.d  = atoi(d + 4);
  t.y  = atoi(d + 7);
  const char *tm = __TIME__;                   // "18:07:49"
  t.h = atoi(tm); t.mi = atoi(tm + 3); t.s = atoi(tm + 6);
}

bool syncRtcFromNtp() {
  configTime(19800, 0, "pool.ntp.org", "time.google.com");   // IST = UTC+5:30
  struct tm t;
  if (!getLocalTime(&t, 8000)) return false;
  Tm n = {t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec};
  rtcWrite(n);
  return true;
}

// ------------------------------------------------------------------
// DFPlayer Mini: built-in driver (no library)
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
  dfpSend(0x0C, 0); delay(1500);               // reset
  dfpSend(0x09, 2); delay(300);                // select SD card
  dfpSend(0x06, VOLUME); delay(100);           // volume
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
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
    else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
  }
  return out;
}

// ------------------------------------------------------------------
// WiFi, OTA
// ------------------------------------------------------------------
bool ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) return true;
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
    lcdLine(1, "Progress " + String((p * 100) / t) + "%");
  });
  ArduinoOTA.onEnd([]() { lcdLine(0, "Update done"); lcdLine(1, "Restarting..."); });
  ArduinoOTA.onError([](ota_error_t e) { lcdLine(0, "OTA FAILED"); lcdLine(1, "Error " + String((int)e)); });
  ArduinoOTA.begin();
  otaStarted = true;
  logln("OTA ready: " + String(OTA_HOSTNAME) + " at " + WiFi.localIP().toString());
}

// ------------------------------------------------------------------
// Web page (status + browser firmware upload)
// ------------------------------------------------------------------
String statusText();
void startWeb();

bool authOk() {
  if (!server.authenticate("admin", OTA_PASSWORD)) { server.requestAuthentication(); return false; }
  return true;
}

String webPage() {
  String h = "<html><head><meta name='viewport' content='width=device-width,initial-scale=1'>";
  h += "<meta http-equiv='refresh' content='5'><title>SmartMedBox</title></head>";
  h += "<body style='font-family:sans-serif;max-width:600px;margin:20px'><h2>SmartMedBox</h2><p>";
  h += statusText();
  h += "</p><p><a href='/test'>Test reminder</a> | <a href='/report'>Send report</a> | <a href='/update'>Firmware update</a> | <a href='/wifi'>WiFi setup</a></p></body></html>";
  return h;
}

void startWeb() {
  server.on("/", HTTP_GET, []() { if (!authOk()) return; server.send(200, "text/html", webPage()); });
  server.on("/test", HTTP_GET, []() {
    if (!authOk()) return;
    webTestReq = true;
    server.sendHeader("Location", "/");
    server.send(303);
  });
  server.on("/report", HTTP_GET, []() {
    if (!authOk()) return;
    webReportReq = true;
    server.sendHeader("Location", "/");
    server.send(303);
  });
  server.on("/wifi", HTTP_GET, []() {
    if (!authOk()) return;
    server.send(200, "text/html",
      "<html><head><meta name='viewport' content='width=device-width,initial-scale=1'></head>"
      "<body style='font-family:sans-serif;margin:20px'><h3>WiFi setup</h3>"
      "<form method='POST' action='/wifi'>"
      "WiFi name<br><input name='ssid' style='width:100%'><br><br>"
      "Password<br><input name='pass' type='password' style='width:100%'><br><br>"
      "<input type='submit' value='Save and restart'></form></body></html>");
  });
  server.on("/wifi", HTTP_POST, []() {
    if (!authOk()) return;
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");
    if (ssid.length() == 0) { server.send(400, "text/plain", "WiFi name is empty"); return; }
    prefs.putString("ssid", ssid);
    prefs.putString("pass", pass);
    server.send(200, "text/plain", "Saved. Restarting - watch the LCD for the new IP address.");
    delay(1000);
    ESP.restart();
  });
  server.on("/update", HTTP_GET, []() {
    if (!authOk()) return;
    server.send(200, "text/html",
      "<html><body style='font-family:sans-serif;margin:20px'><h3>Firmware update</h3>"
      "<form method='POST' action='/update' enctype='multipart/form-data'>"
      "<input type='file' name='update' accept='.bin'><br><br>"
      "<input type='submit' value='Upload'></form></body></html>");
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
    if (up.status == UPLOAD_FILE_START) {
      lcdLine(0, "WEB UPDATE"); lcdLine(1, "Uploading...");
      Update.begin(UPDATE_SIZE_UNKNOWN);
    } else if (up.status == UPLOAD_FILE_WRITE) {
      Update.write(up.buf, up.currentSize);
    } else if (up.status == UPLOAD_FILE_END) {
      Update.end(true);
    }
  });
  server.begin();
}

// ------------------------------------------------------------------
// Alerts: WhatsApp (CallMeBot) and SMS (Twilio)
// ------------------------------------------------------------------
bool sendWhatsApp(const String &text) {
  if (String(CALLMEBOT_KEY).startsWith("YOUR_")) { logln("WhatsApp off (no key)"); return false; }
  if (!ensureWifi()) { logln("WiFi down - WhatsApp not sent"); return false; }
  WiFiClientSecure client;
  client.setInsecure();                        // demo: skips certificate check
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

bool sendSms(const String &text) {
  if (strlen(TWILIO_SID) == 0) { logln("SMS off (no Twilio account)"); return false; }
  if (!ensureWifi()) { logln("WiFi down - SMS not sent"); return false; }
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = String("https://api.twilio.com/2010-04-01/Accounts/") + TWILIO_SID + "/Messages.json";
  http.setTimeout(8000);
  if (!http.begin(client, url)) return false;
  http.setAuthorization(TWILIO_SID, TWILIO_TOKEN);
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  String body = String("To=") + urlEncode(CARETAKER_PHONE) + "&From=" + urlEncode(TWILIO_FROM) +
                "&Body=" + urlEncode(text);
  int code = http.POST(body);
  http.end();
  logln("SMS HTTP " + String(code));
  return code >= 200 && code < 300;
}

void notify(const String &msg) {
  logln("ALERT: " + msg);
  lcdLine(1, "Sending alert...");
  sendWhatsApp(msg);
  sendSms(msg);
}

String progressText() {
  String s = String("Today: taken ") + String(takenToday) + "/" + String(NUM_DOSES) +
             ", missed " + String(missedToday) + ". Pills left " + String(lastCount) + "/" + String(TOTAL);
  if (!isnan(temperature)) s += String(". Temp ") + String((int)temperature) + "C, humidity " + String((int)humidity) + "%";
  return s;
}

String statusText() {
  return String("Time ") + hhmm(now_.h, now_.mi) + " | " + progressText() +
         " | WiFi " + (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("down")) +
         " | state " + (state == WINDOW ? "REMINDER" : "idle");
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
    String l = pollLine();
    if (l.equalsIgnoreCase("ok")) return;
    if (otaStarted) ArduinoOTA.handle();
    delay(10);
  }
  delay(40);
  while (digitalRead(BTN_PIN) == LOW) delay(10);
}

void learnLevels() {
  while (true) {
    waitPress("Empty tray", "Press button");
    lcdLine(0, "Hold still..."); lcdLine(1, "");
    level[0] = waitStable(); beep(1, 100);
    for (int n = 1; n <= TOTAL; n++) {
      waitPress("Place " + String(n) + (n == 1 ? " pill" : " pills"), "Press button");
      lcdLine(0, "Hold still..."); lcdLine(1, "");
      level[n] = waitStable(); beep(1, 100);
      logln("Level " + String(n) + " = " + String(level[n]));
    }
    bool ok = true;
    for (int n = 1; n <= TOTAL; n++)
      if (level[n] - level[n - 1] < 2 * STABLE_BAND) ok = false;
    if (ok) break;
    lcdLine(0, "Levels too close"); lcdLine(1, "Use heavier pills");
    beep(3, 200); delay(2500);
  }
  for (int n = 0; n <= TOTAL; n++) prefs.putFloat(("lv" + String(n)).c_str(), level[n]);
  prefs.putBool("learned", true);
  lastCount = TOTAL;
  refillSent = false;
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
void stopAlarm() {
  alarmOn = false;
  voice2Pending = false;
  digitalWrite(BUZZER_PIN, LOW);
}

void startWindow(int idx) {
  if (lastCount == 0) {
    showMsg("BOX IS EMPTY", "Please refill");
    notify(String("SmartMedBox: box is EMPTY at ") + hhmm(DOSES[idx].hour, DOSES[idx].minute) +
           ". Please refill the medicine.");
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
  if (taken) {
    takenToday++;
    showMsg("PILL TAKEN", "Drink water");
    dfpPlay(2);
    notify(String("SmartMedBox: ") + PATIENT + " TOOK the " + t + " pill. " + progressText());
  } else {
    missedToday++;
    showMsg("PILL NOT TAKEN", "Not removed");
    beep(3, 300);
    notify(String("SmartMedBox ALERT: ") + PATIENT + " did NOT take the " + t + " pill. " + progressText());
  }
  activeDose = -1;
}

void onCountChange(int newCount) {
  if (newCount < lastCount) {
    lastCount = newCount;
    showMsg("PILL REMOVED", "Left: " + String(newCount) + "/" + String(TOTAL));
    beep(2, 120);
    logln("Pill removed, left " + String(newCount));
    if (state == WINDOW && newCount < refCount) { delay(1200); finishDose(true); }
    if (newCount <= REFILL_AT && !refillSent) {
      refillSent = true;
      notify(String("SmartMedBox: only ") + String(newCount) + " pill(s) left. Please refill soon.");
    }
  } else if (newCount > lastCount) {
    lastCount = newCount;
    showMsg("PILL NOT TAKEN", "Pill put back");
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
  if (!pressed && down) {
    down = false;
    unsigned long d = millis() - t0;
    if (d >= 3000) return 2;
    if (d >= 40) return 1;
  }
  return 0;
}

// ------------------------------------------------------------------
// Environment, daily report, commands
// ------------------------------------------------------------------
void checkEnvironment() {
  if (lastEnv != 0 && millis() - lastEnv < 10000) return;
  lastEnv = millis();
  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (!isnan(t)) temperature = t;
  if (!isnan(h)) humidity = h;
  bool bad = (!isnan(t) && t > TEMP_MAX) || (!isnan(h) && h > HUM_MAX);
  if (bad && (!envAlertedOnce || millis() - lastEnvAlert > 3600000UL)) {
    envAlertedOnce = true;
    lastEnvAlert = millis();
    showMsg("STORAGE ALERT", String((int)t) + "C " + String((int)h) + "%");
    notify(String("SmartMedBox: medicine storage unsafe. Temp ") + String(t, 1) +
           " C, humidity " + String(h, 0) + " %. Please move the box.");
  }
  if (!bad) envAlertedOnce = false;
}

void sendDailyReport() {
  notify(String("SmartMedBox daily report for ") + PATIENT + ". " + progressText());
}

void processCommand(String c) {
  c.toLowerCase();
  if (c == "status")        logln(statusText());
  else if (c == "test")     { if (state == IDLE) startWindow(0); else logln("Already in a reminder"); }
  else if (c == "relearn")  { learnLevels(); stableHits = 0; }
  else if (c == "report")   sendDailyReport();
  else if (c == "help")     logln("Commands: status, test, relearn, report, help");
  else if (c.length())      logln("Unknown command. Type help");
}

// ------------------------------------------------------------------
// Screen
// ------------------------------------------------------------------
void updateScreen() {
  if (millis() < msgUntil) return;
  char b[12];
  snprintf(b, sizeof(b), "%02d:%02d:%02d", now_.h, now_.mi, now_.s);
  if (state == WINDOW) {
    int left = WINDOW_MIN - (int)((millis() - windowStart) / 60000UL);
    if (left < 0) left = 0;
    lcdLine(0, "TAKE MEDICINE!");
    lcdLine(1, "Dose" + String(activeDose + 1) + " " +
               hhmm(DOSES[activeDose].hour, DOSES[activeDose].minute) + " " + String(left) + "m");
  } else {
    int nextIdx = 0, nowMin = now_.h * 60 + now_.mi;
    for (int i = 0; i < NUM_DOSES; i++)
      if (DOSES[i].hour * 60 + DOSES[i].minute > nowMin) { nextIdx = i; break; }
    lcdLine(0, String(b) + " Left" + String(lastCount) + "/" + String(TOTAL));
    String env = isnan(temperature) ? String("--C --%") :
                 String((int)temperature) + "C " + String((int)humidity) + "%";
    lcdLine(1, env + " N" + hhmm(DOSES[nextIdx].hour, DOSES[nextIdx].minute));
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

  Wire.begin(21, 22);
  Wire.setClock(100000);
  scanI2C();
  if (lcdOk) { lcdInit(); lcdBlocks(); }
  else logln("LCD not detected: no text will be shown. Check SDA/SCL wires.");
  lcdLine(0, "SmartMedBox v3");
  lcdLine(1, "Starting...");

  dht.begin();
  dfpInit();

#if USE_BT
  SerialBT.begin("SmartMedBox");
  btOn = true;
#endif

  prefs.begin("medbox", false);
  String wifiName = prefs.getString("ssid", WIFI_SSID);       // saved from the /wifi page, else code value
  String wifiPass = prefs.getString("pass", WIFI_PASS);
  lcdLine(0, "WiFi connecting"); lcdLine(1, wifiName);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(OTA_HOSTNAME);
  WiFi.begin(wifiName.c_str(), wifiPass.c_str());
  unsigned long s = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - s < 12000) delay(200);

  bool synced = false;
  if (WiFi.status() == WL_CONNECTED) {
    logln("WiFi connected, IP " + WiFi.localIP().toString());
    lcdLine(0, "WiFi connected"); lcdLine(1, WiFi.localIP().toString());
    delay(3000);
    lcdLine(1, "Syncing time...");
    synced = syncRtcFromNtp();
    startOta();
  } else {
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(AP_SSID, AP_PASS);
    apMode = true;
    logln("Home WiFi not found. Own WiFi '" + String(AP_SSID) + "' started, open http://192.168.4.1/");
    lcdLine(0, String("WiFi: ") + AP_SSID); lcdLine(1, "192.168.4.1");
    delay(4000);
  }
  startWeb();
  rtcOk = rtcRead(now_);
  if (!rtcOk) { logln("RTC not found (check SDA/SCL, VCC, GND)"); lcdLine(1, "RTC not found!"); delay(1500); }
  else if (!synced && now_.y < 2025) {
    Tm c; compileTime(c); rtcWrite(c); rtcRead(now_);
    logln("RTC set from compile time (no WiFi)");
  }

  bool relearn = (digitalRead(BTN_PIN) == LOW);          // hold button at power-on
  if (relearn || !loadLevels()) {
    while (digitalRead(BTN_PIN) == LOW) delay(10);
    learnLevels();
  } else {
    lcdLine(0, "Reading tray..."); lcdLine(1, "");
    lastCount = countFromReading(waitStable());
  }
  showMsg("Ready", "Left: " + String(lastCount) + "/" + String(TOTAL));
  beep(1, 150);
  logln("Ready. Type help for commands.");
}

void loop() {
  unsigned long ms = millis();

  server.handleClient();
  if (otaStarted) ArduinoOTA.handle();
  else if (WiFi.status() == WL_CONNECTED) startOta();
  if (webTestReq) { webTestReq = false; if (state == IDLE) startWindow(0); }
  if (webReportReq) { webReportReq = false; sendDailyReport(); }
  if (WiFi.status() != WL_CONNECTED && ms - lastWifiTry > 30000) { lastWifiTry = ms; WiFi.reconnect(); }

  String line = pollLine();
  if (line.length()) processCommand(line);

  // clock
  if (ms - lastRtcRead > 250) {
    lastRtcRead = ms;
    Tm t;
    if (rtcRead(t)) now_ = t;
  }
  if (now_.d != lastDay) { lastDay = now_.d; takenToday = 0; missedToday = 0; }

  // start a reminder window at its scheduled minute (once)
  int minuteKey = now_.d * 1440 + now_.h * 60 + now_.mi;
  if (state == IDLE && minuteKey != lastMinuteFired) {
    for (int i = 0; i < NUM_DOSES; i++) {
      if (DOSES[i].hour == now_.h && DOSES[i].minute == now_.mi) {
        lastMinuteFired = minuteKey;
        startWindow(i);
        break;
      }
    }
  }

  // FSR
  float v = readFsr();
  if (fabs(v - lastReading) < STABLE_BAND) stableHits++; else stableHits = 0;
  lastReading = v;
  if (stableHits >= STABLE_NEED) {
    int c = countFromReading(v);
    if (c != lastCount) onCountChange(c);
  }
  if (ms - lastDbg > 2000) { lastDbg = ms; logln("FSR=" + String((int)v) + " count=" + String(lastCount)); }

  // reminder window behaviour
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

  // button
  int b = readButton();
  if (b == 1) {
    if (state == WINDOW) { silenced = true; stopAlarm(); showMsg("Alarm silenced", "Take the pill"); }
    else startWindow(0);                                   // test reminder
  } else if (b == 2) {
    if (state == WINDOW) { stopAlarm(); digitalWrite(LED_PIN, LOW); state = IDLE; }
    learnLevels();
    stableHits = 0;
  }

  checkEnvironment();
  if (now_.h == REPORT_HOUR && now_.mi == REPORT_MIN && lastReportDay != now_.d) {
    lastReportDay = now_.d;
    sendDailyReport();
  }
  updateScreen();
}
