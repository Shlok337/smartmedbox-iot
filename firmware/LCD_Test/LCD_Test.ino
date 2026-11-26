/*
  LCD_Test - checks the 16x2 I2C LCD on its own. No library needed.
  Wiring: LCD VCC -> VIN (5V), GND -> GND, SDA -> GPIO21, SCL -> GPIO22
  Open Serial Monitor at 115200.

  What you should see:
    1) all 32 squares filled with black blocks for 3 seconds  (if you only see
       the backlight, turn the blue contrast screw on the backpack)
    2) "Hello Shlok" and a counter
*/
#include <Wire.h>

uint8_t addr = 0;
const uint8_t BL = 0x08;

void out(uint8_t v) { Wire.beginTransmission(addr); Wire.write(v); Wire.endTransmission(); }
void nib(uint8_t n, uint8_t rs) {
  uint8_t d = (n & 0xF0) | BL | rs;
  out(d | 0x04); delayMicroseconds(2);
  out(d & ~0x04); delayMicroseconds(60);
}
void sendByte(uint8_t v, uint8_t rs) { nib(v & 0xF0, rs); nib((v << 4) & 0xF0, rs); }
void cmd(uint8_t c) { sendByte(c, 0); if (c <= 3) delay(3); }
void lcdInit() {
  delay(60);
  nib(0x30, 0); delay(6);
  nib(0x30, 0); delay(6);
  nib(0x30, 0); delay(2);
  nib(0x20, 0); delay(2);
  cmd(0x28); cmd(0x0C); cmd(0x06); cmd(0x01); delay(3);
}
void printAt(int row, int col, const char *s) {
  cmd(0x80 | (row ? 0x40 : 0x00) | col);
  while (*s) sendByte((uint8_t)*s++, 1);
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Wire.begin(21, 22);
  Wire.setClock(100000);

  Serial.println("I2C scan:");
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) {
      Serial.print("  found 0x"); Serial.println(a, HEX);
      if (!addr && ((a >= 0x20 && a <= 0x27) || (a >= 0x38 && a <= 0x3F))) addr = a;
    }
  }
  if (!addr) {
    Serial.println("NO LCD FOUND. Check SDA (GPIO21), SCL (GPIO22), VCC (VIN), GND, and the soldering of the I2C module.");
    return;
  }
  Serial.print("Using LCD address 0x"); Serial.println(addr, HEX);
  lcdInit();
  for (int r = 0; r < 2; r++) { cmd(0x80 | (r ? 0x40 : 0)); for (int i = 0; i < 16; i++) sendByte(0xFF, 1); }
  delay(3000);
  cmd(0x01);
  printAt(0, 0, "Hello Shlok");
}

void loop() {
  if (!addr) { delay(1000); return; }
  static int n = 0;
  char b[17];
  snprintf(b, sizeof(b), "LCD OK  %5d", n++);
  printAt(1, 0, b);
  delay(1000);
}
