# SmartMedBox: IoT Medicine Reminder & Pill Tracker (ESP32)

**Why:** elderly patients often forget doses or take them twice, and family members have no way to know.
SmartMedBox reminds the patient at each dose time, **checks by weight whether the pill was actually taken**,
and messages the caretaker on WhatsApp / SMS.

## Features
- **Dose reminders** at fixed times (DS3231 RTC, synced from the internet when WiFi is available): buzzer, LED and a voice message from the DFPlayer Mini. Repeats every 3 min inside a 10 min window.
- **Pill detection by weight:** an FSR force sensor under the tray. At setup the box *learns* the reading for 0, 1, 2, 3 pills, so it can count pills and tell **taken / not taken / put back**.
- **Caretaker alerts** over WhatsApp (CallMeBot) and SMS (Twilio): dose taken, dose missed, refill needed, box empty, daily report.
- **Storage check:** DHT22 alerts if the medicine gets too hot (>30 °C) or humid (>65 %).
- **WiFi web page** (password protected): live status, test reminder, report, WiFi setup and **firmware update from the browser (OTA)**. If the home WiFi is missing, the box starts its own hotspot.
- LCD, RTC and DFPlayer drivers are written directly in the sketch (raw I2C / UART commands, no libraries).

## Wiring (ESP32 DevKit V1)
| Part | ESP32 pin |
|---|---|
| FSR (to 3V3, with 10 kΩ to GND) | GPIO34 (ADC) |
| 16x2 LCD (I2C backpack) + DS3231 RTC | SDA 21, SCL 22 |
| DHT22 | GPIO32 |
| DFPlayer Mini RX (via 1 kΩ) / TX | GPIO26 / GPIO27 |
| Push button (to GND) | GPIO14 |
| Buzzer / LED (220 Ω) | GPIO25 / GPIO13 |

## Setup
1. Arduino IDE → Board **ESP32 Dev Module**, Partition Scheme **Minimal SPIFFS (1.9MB APP with OTA)**.
2. Install **DHT sensor library** (Adafruit) and **Adafruit Unified Sensor**.
3. Edit the *USER SETTINGS* block: WiFi, caretaker phone, CallMeBot key / Twilio details (optional), dose times, and change the default passwords.
4. SD card: `MP3/0001.mp3` ("time to take your medicine"), `MP3/0002.mp3` ("pill taken").
5. Upload by USB once; later updates can go over WiFi.

Serial / Bluetooth commands: `status`, `test`, `relearn`, `report`, `help`.
