# SmartMedBox v4: IoT Medicine Reminder & Pill Tracker (ESP32 + GSM)

**Why:** elderly patients often forget doses or take them twice, and family members have no way to know.
SmartMedBox reminds the patient at each dose time, **checks by weight whether the pill was actually taken**,
and informs the caretaker by **SMS, phone call and WhatsApp**, even where there is no WiFi.

## Features
- **Dose reminders** at set times (DS3231 RTC, synced from the internet when WiFi is available): buzzer, LED and a voice message (DFPlayer Mini). Repeats every 3 min inside a 10 min window.
- **Pill detection by weight:** an FSR force sensor under the tray. At setup the box *learns* the reading for 0, 1, 2, 3 pills, so it can tell **taken / not taken / put back**.
- **GSM alerts (SIM800L / SIM900A):** SMS for every event, a **phone call** to the caretaker when a dose is missed; the caretaker can text `STATUS` or `REPORT` to the box and get a reply. SMS from other numbers is ignored.
- **WhatsApp** (CallMeBot) as a second channel over WiFi.
- **LCD dashboard** with 8 custom pixel icons (bell, pill, thermometer, drop, WiFi, signal, tick, cross): clock and status always on top; rotating pages for next-dose countdown, temperature / humidity, today's taken / missed doses and pills left; blinking alarm with a time-left bar.
- **Storage check:** DHT22 alerts if the medicine gets too hot (>30 °C) or humid (>65 %). Refill and daily-report messages.
- **WiFi web page** (password protected): live status, test reminder, report, WiFi setup and **firmware update from the browser (OTA)**. If the home WiFi is missing, the box starts its own hotspot.
- LCD, RTC, DFPlayer and GSM drivers are written directly in the sketch (raw I2C / UART / AT commands).

## Wiring (ESP32 DevKit V1), full guide in [WIRING.md](WIRING.md)
| Part | ESP32 pin |
|---|---|
| FSR (to 3V3, with 10 kΩ to GND) | GPIO34 (ADC) |
| 16x2 LCD (I2C backpack) + DS3231 RTC | SDA 21, SCL 22 |
| DHT22 | GPIO32 |
| DFPlayer Mini RX (via 1 kΩ) / TX | GPIO26 / GPIO27 |
| GSM TXD / RXD | GPIO16 / GPIO17 (UART1). **Own 2 A power supply**, shared GND |
| Push button (to GND) | GPIO14 |
| Buzzer / LED (220 Ω) | GPIO25 / GPIO13 |

## Setup
1. Arduino IDE → Board **ESP32 Dev Module**. Install **DHT sensor library** (Adafruit) and **Adafruit Unified Sensor**.
2. Edit the *USER SETTINGS* block: WiFi, caretaker phone number, dose times, CallMeBot key (optional), and change the default passwords. Set `USE_GSM = false` if no GSM module is connected.
3. SD card: `MP3/0001.mp3` ("time to take your medicine"), `MP3/0002.mp3` ("pill taken").
4. Upload by USB once; later updates can go over WiFi. `firmware/LCD_Test` checks the LCD on its own.

Serial commands (115200): `status`, `test`, `relearn`, `report`, `gsm`, `sms`, `call`, `AT...`, `help`.
