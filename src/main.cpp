#include <Arduino.h>
#include <TFT_eSPI.h>

const int SENSOR_PIN = 27;              // MC-38: GPIO27 <-> GND
const unsigned long DEBOUNCE_MS = 50;

TFT_eSPI tft;
int lastReading, stableState;
unsigned long changedAt = 0;

void showState(int state) {
  bool open = (state == HIGH);          // HIGH = magnet away
  uint16_t bg = open ? TFT_RED : TFT_DARKGREEN;
  tft.fillScreen(bg);
  tft.setTextColor(TFT_WHITE, bg);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(open ? "DOOR OPEN" : "DOOR CLOSED", tft.width() / 2, tft.height() / 2, 4);
  Serial.println(open ? "DOOR OPEN" : "DOOR CLOSED");
}

void setup() {
  Serial.begin(115200);
  pinMode(SENSOR_PIN, INPUT_PULLUP);
  tft.init();
  tft.setRotation(1);
  delay(50);
  stableState = lastReading = digitalRead(SENSOR_PIN);
  showState(stableState);
}

void loop() {
  int reading = digitalRead(SENSOR_PIN);
  if (reading != lastReading) {
    lastReading = reading;
    changedAt = millis();
  }
  if (reading != stableState && millis() - changedAt >= DEBOUNCE_MS) {
    stableState = reading;
    showState(stableState);
  }
}
