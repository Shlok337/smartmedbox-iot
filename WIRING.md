# SmartMedBox v4 – Wiring, GSM guide and first run

## 1. Full pin map (ESP32 DevKit V1)

| Part | Part pin | Connect to |
|---|---|---|
| **FSR410** (2 wires, no polarity) | leg 1 | 3V3 |
| | leg 2 | GPIO34 **and** a 10 kΩ resistor to GND |
| **16x2 LCD + I2C backpack** | VCC | **VIN (5 V)** |
| | GND / SDA / SCL | GND / GPIO21 / GPIO22 |
| **DS3231 RTC** | VCC / GND | 3V3 / GND |
| | SDA / SCL | GPIO21 / GPIO22 (same wires as the LCD) |
| **DHT22** | + / OUT / − | 3V3 / GPIO32 / GND |
| **DFPlayer Mini** | VCC / GND | VIN (5 V) / GND |
| | RX | GPIO26 through a **1 kΩ** resistor |
| | TX | GPIO27 |
| | SPK_1 / SPK_2 | speaker wires (never to the ESP32) |
| **GSM module** | see section 2 | |
| Push button | one leg / other leg | GPIO14 / GND |
| Buzzer (active) | + / − | GPIO25 / GND |
| LED | long leg via 220 Ω / short leg | GPIO13 / GND |

All pins used are safe for booting. **Do not use GPIO 0, 2, 5, 12, 15** for anything: wires on those pins can stop the
ESP32 from starting (the `load:0x3fff0030` problem you saw before).

## 2. GSM module (SIM800L / SIM900A) – step by step

Check the name printed on your board. "SIM900L" does not exist: it is either the small red **SIM800L** or the bigger **SIM900A** board.

| GSM pin | Connect to | Why |
|---|---|---|
| **TXD** (TX) | ESP32 **GPIO16** | the module talks, the ESP32 listens |
| **RXD** (RX) | ESP32 **GPIO17** | the ESP32 talks, the module listens (TX always goes to RX) |
| | SIM800L only: 1 kΩ in series, plus 2 kΩ from the RXD pin to GND | keeps the signal below 3 V |
| **GND** | ESP32 GND **and** the GSM power supply GND | without a shared ground nothing works |
| **VCC** SIM800L | **4.0 V, 2 A**: LM2596 buck converter set to 4.0 V, or one 18650 Li-ion cell | |
| **VCC** SIM900A | its own **5 V / 2 A** adapter (DC jack) | |
| **Antenna** | screw it on | no antenna = no network |

**Power rules (most GSM problems are power problems):**
- **Never** take GSM power from the ESP32 3V3 or 5V pin. The module pulls **2 A** bursts when it transmits, and the ESP32 will reset.
- Put a **1000 µF / 10 V capacitor** (+ a 100 nF one) right across the module's VCC and GND.
- Short, thick VCC/GND wires.

**SIM card:** must support **2G**. Airtel and Vi SIMs usually work. **Jio does not work** (4G only). Remove the SIM PIN
lock first (put the SIM in a phone, turn off "SIM PIN").

**The module's LED tells you its state:**

| Blink | Meaning |
|---|---|
| about once every 1 s | searching for the network |
| once every 3 s | **registered, ready** |
| fast, or LED off and module restarts | power problem (see the rules above) |

## 3. First run (USB)

1. Arduino IDE → Board **ESP32 Dev Module**, Port = your COM port. Library: **DHT sensor library** (+ Adafruit Unified Sensor).
2. Open `firmware/SmartMedBox/SmartMedBox.ino`. Edit the **USER SETTINGS** block: WiFi name/password, phone number,
   dose times. Set `USE_GSM = false` if the GSM module is not connected yet.
3. Upload. Open the Serial Monitor at **115200**.
4. The LCD shows a start-up progress bar (LCD → Voice → GSM → WiFi → Clock → Pills).
5. First time only: the LCD walks you through setup: empty tray → 1 pill → 2 pills → 3 pills (press the button after each).
6. Type these in the Serial Monitor to test:

| Command | What it checks |
|---|---|
| `status` | everything at once |
| `gsm` | GSM found? network? signal (10–31 is good) |
| `sms` | sends a test SMS to the caretaker |
| `call` | rings the caretaker for 20 s |
| `AT+CSQ`, `AT+CREG?` | raw GSM commands |
| `test` | starts a reminder right now |
| `report` | sends the progress report |

**If `gsm` says NOT found:** swap the TX/RX wires, check the shared GND, check the GSM power supply (LED must blink).

## 4. LCD dashboard

```
 Row 0 (always)   12:45:07  📶📡 3💊        time, WiFi icon, GSM icon, pills left
 Row 1 (changes every 3.5 s):
   🔔Next 14:00 1h15                        next dose and countdown
   🌡27.4°C  💧58%                          storage temperature / humidity
   Today ✔2 ✘0 of 3                         doses taken / missed today
   Pills 💊💊. 2/3                          pills left as icons
 During a reminder:
   🔔 TAKE MEDICINE 🔔  (blinks with "Dose 2 14:00")
   ██████████.. 7:42                        time left bar
 Events: ✔ PILL TAKEN / ✘ PILL NOT TAKEN / 💊 PILL REMOVED / 🌡 STORAGE ALERT
```
(The real LCD shows small pixel icons drawn by the firmware; emojis here are only for illustration.)
In the top row, `A` instead of the WiFi icon = the box is running its own hotspot; `?` instead of the GSM icon = module found but no network.

## 5. Alerts

| Event | SMS (GSM) | WhatsApp (if key set) | Call |
|---|---|---|---|
| Pill taken | ✔ | ✔ | |
| Dose missed | ✔ | ✔ | ✔ (if `CALL_ON_MISS`) |
| Refill needed / box empty | ✔ | ✔ | |
| Storage too hot / humid | ✔ | ✔ | |
| Daily report 21:30 | ✔ | ✔ | |

The caretaker can also **send an SMS** `STATUS` or `REPORT` to the box's SIM number and gets the progress back.
SMS from other numbers is ignored. Incoming calls are rejected.
