#include <Arduino.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include "esp_bt.h"
#include "BluetoothA2DPSource.h"

const int SENSOR_PIN = 27;                  // MC-38: GPIO27 <-> GND
const int BOOT_PIN = 0;                     // short press = test sound, hold 3 s = erase settings
const unsigned long DEBOUNCE_MS = 50;
const unsigned long COOLDOWN_MS = 30000;    // minimum gap between LINE alerts
const unsigned long RETRY_MS = 5000;
const int MAX_TRIES = 3;

TFT_eSPI tft;
Preferences prefs;
WebServer server(80);
DNSServer dns;
BluetoothA2DPSource a2dp;

String ssid, pass, token, userId, spk, lineStatus = "-";
bool setupMode = false;
int lastReading, doorState;
unsigned long changedAt = 0, lastAlert = 0, lastTry = 0, bootDown = 0, lastWifiTry = 0, playStart = 0;
bool pending = false, everAlerted = false, readySent = false, wifiShown = false;
bool speakerOn = false, lastSpkConn = false;
int tries = 0, readyTries = 0;
int lastHttpCode = 0;
bool recovered = false;
RTC_NOINIT_ATTR uint32_t rtcMagic;          // survives a software restart
RTC_NOINIT_ATTR uint32_t rtcPending;
const uint32_t MAGIC = 0xA5A55A5A;

// ---------------- alert sound (generated in code, no files) ----------------
const float SR = 44100.0f;
const uint32_t TOTAL = (uint32_t)(2.1f * 44100.0f);
const float VOL = 0.4f;                     // speaker loudness 0.0 - 1.0
volatile bool playing = false;
volatile uint32_t playPos = 0;

int16_t synth(uint32_t n) {
  float t = n / SR, y = 0;
  y += 0.9f * sinf(2 * PI * 55.0f * t) * expf(-t * 9.0f);              // deep thump
  if (t < 0.5f) {                                                       // rising sweep 400 -> 1900 Hz
    float k = 1500.0f / 0.25f;
    float ph = 2 * PI * (400.0f * t + k * t * t * t / 3.0f);
    float env = fminf(t / 0.03f, 1.0f) * fminf((0.5f - t) / 0.08f, 1.0f);
    y += 0.45f * sinf(ph) * env;
  }
  const float st[3] = {0.55f, 0.78f, 1.01f};                            // three rising pings
  const float fr[3] = {988.0f, 1319.0f, 1976.0f};
  for (int i = 0; i < 3; i++) {
    if (t >= st[i]) {
      float u = t - st[i], e = expf(-u * 7.0f);
      if (e > 0.002f) y += 0.5f * e * (sinf(2 * PI * fr[i] * u) + 0.3f * sinf(4 * PI * fr[i] * u));
    }
  }
  y = tanhf(y * 1.3f);                                                  // soft clip = a bit of grit
  return (int16_t)(y * 28000.0f * VOL);
}

// called by the Bluetooth task: must be fast, never blocks
int32_t getFrames(Frame *frame, int32_t count) {
  for (int32_t i = 0; i < count; i++) {
    int16_t s = 0;
    if (playing) {
      uint32_t p = playPos;
      s = synth(p);
      playPos = p + 1;
      if (p + 1 >= TOTAL) playing = false;
    }
    frame[i].channel1 = s;
    frame[i].channel2 = s;
  }
  return count;
}

void startSound() {
  if (!speakerOn || playing || !a2dp.is_connected()) return;
  playPos = 0;
  playStart = millis();
  playing = true;
}

// ---------------- display ----------------
void draw() {
  bool open = (doorState == HIGH);
  uint16_t bg = open ? TFT_RED : TFT_DARKGREEN;
  tft.fillScreen(bg);
  tft.setTextColor(TFT_WHITE, bg);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(open ? "DOOR OPEN" : "DOOR CLOSED", 160, 50, 4);
  tft.drawString(WiFi.status() == WL_CONNECTED ? "WiFi: OK" : "WiFi: connecting...", 160, 110, 4);
  tft.drawString("LINE: " + lineStatus, 160, 150, 4);
  String sp = spk.isEmpty() ? "SPK: off"
              : !speakerOn ? "SPK: starting..."
              : a2dp.is_connected() ? "SPK: connected" : "SPK: searching...";
  tft.drawString(sp, 160, 190, 4);
  tft.drawString("heap " + String(ESP.getFreeHeap() / 1024) + "k  blk " + String(ESP.getMaxAllocHeap() / 1024) + "k", 160, 226, 2);
}

// ---------------- LINE ----------------
bool sendLine(const String &text) {
  Serial.printf("heap before send: %u\n", ESP.getFreeHeap());
  WiFiClientSecure client;
  client.setInsecure();                     // server certificate is not verified
  client.setTimeout(15);
  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(15000);
  int code = -1;
  if (http.begin(client, "https://api.line.me/v2/bot/message/push")) {
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Authorization", "Bearer " + token);
    String body = "{\"to\":\"" + userId + "\",\"messages\":[{\"type\":\"text\",\"text\":\"" + text + "\"}]}";
    code = http.POST(body);
    Serial.printf("LINE HTTP %d %s\n", code, code > 0 ? http.getString().c_str() : "");
    http.end();
  }
  lastHttpCode = code;
  lineStatus = (code == 200) ? "SENT" : "ERROR " + String(code);
  draw();
  return code == 200;
}

// ---------------- setup page ----------------
const char PAGE[] PROGMEM = R"HTML(<!doctype html><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>body{font-family:sans-serif;padding:16px}input{width:100%;box-sizing:border-box;font-size:16px;padding:10px;margin:4px 0 14px}</style>
<h2>ตั้งค่า SoupMala</h2>
<form method="post" action="/save">
ชื่อ Wi-Fi ร้าน (2.4GHz)<input name="ssid" required autocapitalize="off" autocorrect="off">
รหัส Wi-Fi<input name="pass" type="password">
Channel Access Token<input name="token" type="password" required>
User ID (ขึ้นต้นด้วย U)<input name="uid" required autocapitalize="off" autocorrect="off">
ชื่อลำโพงบลูทูธ (เว้นว่างถ้าไม่ใช้)<input name="spk" autocapitalize="off" autocorrect="off">
<input type="submit" value="บันทึก">
</form>)HTML";

String clean(String s) {
  s.replace(" ", ""); s.replace("\r", ""); s.replace("\n", "");
  return s;
}

void handleSave() {
  String s = server.arg("ssid"), t = clean(server.arg("token")), u = clean(server.arg("uid"));
  String sp = server.arg("spk");
  sp.trim();
  if (s.isEmpty() || t.isEmpty() || !u.startsWith("U") || u.length() != 33) {
    server.send(400, "text/html; charset=utf-8", "<meta charset=utf-8>ข้อมูลไม่ครบ หรือ User ID ไม่ถูกต้อง กดย้อนกลับแล้วลองใหม่");
    return;
  }
  prefs.putString("ssid", s);
  prefs.putString("pass", server.arg("pass"));
  prefs.putString("token", t);
  prefs.putString("uid", u);
  prefs.putString("spk", sp);
  server.send(200, "text/html; charset=utf-8", "<meta charset=utf-8><h2>บันทึกแล้ว บอร์ดกำลังรีสตาร์ท</h2>");
  delay(1500);
  ESP.restart();
}

void startSetup() {
  setupMode = true;
  WiFi.mode(WIFI_AP);
  WiFi.softAP("SoupMala-Setup", "soupmala1");
  dns.start(53, "*", WiFi.softAPIP());
  server.on("/save", HTTP_POST, handleSave);
  server.onNotFound([]() { server.send_P(200, "text/html; charset=utf-8", PAGE); });
  server.begin();
  tft.fillScreen(TFT_BLUE);
  tft.setTextColor(TFT_WHITE, TFT_BLUE);
  tft.setTextDatum(MC_DATUM);
  tft.drawString("SETUP MODE", 160, 40, 4);
  tft.drawString("WiFi: SoupMala-Setup", 160, 100, 4);
  tft.drawString("Pass: soupmala1", 160, 140, 4);
  tft.drawString("Open: 192.168.4.1", 160, 190, 4);
}

void startBt() {
  speakerOn = true;
  a2dp.set_auto_reconnect(true);
  a2dp.set_data_callback_in_frames(getFrames);
  a2dp.set_volume(100);
  a2dp.start(spk.c_str());                  // matches speaker names that start with this text
  draw();
}

// ---------------- main ----------------
void setup() {
  Serial.begin(115200);
  esp_bt_controller_mem_release(ESP_BT_MODE_BLE);   // give unused BLE memory back
  if (rtcMagic == MAGIC && rtcPending == 1) recovered = true;
  rtcMagic = 0; rtcPending = 0;
  pinMode(SENSOR_PIN, INPUT_PULLUP);
  pinMode(BOOT_PIN, INPUT_PULLUP);
  tft.init();
  tft.setRotation(1);
  prefs.begin("door", false);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  token = prefs.getString("token", "");
  userId = prefs.getString("uid", "");
  spk = prefs.getString("spk", "");
  if (ssid.isEmpty() || token.isEmpty() || userId.isEmpty()) {
    startSetup();
    return;
  }
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid.c_str(), pass.c_str());
  delay(50);
  doorState = lastReading = digitalRead(SENSOR_PIN);
  if (recovered) {                           // an alert failed before the restart: send it now, before Bluetooth starts
    pending = true; everAlerted = true; lastAlert = millis(); readySent = true; lineStatus = "resend";
  }
  draw();
}

void loop() {
  unsigned long now = millis();

  // BOOT button: short press = test sound, hold 3 s = erase settings
  if (digitalRead(BOOT_PIN) == LOW) {
    if (!bootDown) bootDown = now;
    else if (now - bootDown > 3000) { prefs.clear(); ESP.restart(); }
  } else if (bootDown) {
    unsigned long held = now - bootDown;
    bootDown = 0;
    if (!setupMode && held >= 50 && held < 1500) startSound();
  }

  if (setupMode) {
    dns.processNextRequest();
    server.handleClient();
    return;
  }

  // door sensor
  int reading = digitalRead(SENSOR_PIN);
  if (reading != lastReading) { lastReading = reading; changedAt = now; }
  if (reading != doorState && millis() - changedAt >= DEBOUNCE_MS) {
    doorState = reading;
    if (doorState == HIGH) {                // CLOSED -> OPEN
      startSound();
      if (!everAlerted || now - lastAlert >= COOLDOWN_MS) {
        pending = true; everAlerted = true; lastAlert = now; tries = 0;
      }
    }
    draw();
  }

  // speaker
  bool btReady = (readySent || readyTries >= MAX_TRIES) && !pending;
  if (!speakerOn && !spk.isEmpty() && (btReady || now > 45000)) startBt();
  bool conn = speakerOn && a2dp.is_connected();
  if (conn != lastSpkConn) { lastSpkConn = conn; draw(); }
  if (playing && now - playStart > 4000) playing = false;   // safety if the speaker dropped mid-sound

  // Wi-Fi
  bool online = WiFi.status() == WL_CONNECTED;
  if (online != wifiShown) { wifiShown = online; draw(); }
  if (!online) {
    if (now - lastWifiTry > 30000) { lastWifiTry = now; WiFi.reconnect(); }
    return;
  }

  // LINE (waits until the sound has finished, so Wi-Fi and Bluetooth don't fight)
  bool canTry = lastTry == 0 || millis() - lastTry >= RETRY_MS;
  if (pending && !playing && (tries == 0 || canTry)) {
    lastTry = millis();
    tries++;
    bool ok = sendLine("🚪 มีคนเปิดประตูร้าน SoupMala!");
    if (ok) pending = false;
    else if (tries >= MAX_TRIES) {
      pending = false;
      // connection/memory failure while Bluetooth is running: restart and resend before Bluetooth starts
      if (lastHttpCode < 0 && speakerOn && !recovered) {
        rtcMagic = MAGIC; rtcPending = 1;
        delay(500);
        ESP.restart();
      }
    }
  } else if (!readySent && !pending && !playing && readyTries < MAX_TRIES && canTry) {
    lastTry = millis();
    readyTries++;
    readySent = sendLine("✅ ระบบแจ้งเตือนประตู SoupMala พร้อมทำงาน");
  }
}
