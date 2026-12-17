#include <Arduino.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>

const int SENSOR_PIN = 27;                  // MC-38: GPIO27 <-> GND
const int BOOT_PIN = 0;                     // hold 3 s to erase settings
const unsigned long DEBOUNCE_MS = 50;
const unsigned long COOLDOWN_MS = 30000;    // minimum gap between alerts
const unsigned long RETRY_MS = 10000;
const int MAX_TRIES = 3;

TFT_eSPI tft;
Preferences prefs;
WebServer server(80);
DNSServer dns;
String ssid, pass, token, userId, lineStatus = "-";
bool setupMode = false;
int lastReading, doorState;
unsigned long changedAt = 0, lastAlert = 0, lastTry = 0, bootDown = 0, lastWifiTry = 0;
bool pending = false, everAlerted = false, readySent = false, wifiShown = false;
int tries = 0, readyTries = 0;

void draw() {
  bool open = (doorState == HIGH);
  uint16_t bg = open ? TFT_RED : TFT_DARKGREEN;
  tft.fillScreen(bg);
  tft.setTextColor(TFT_WHITE, bg);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(open ? "DOOR OPEN" : "DOOR CLOSED", 160, 90, 4);
  tft.drawString(WiFi.status() == WL_CONNECTED ? "WiFi: OK" : "WiFi: connecting...", 160, 160, 4);
  tft.drawString("LINE: " + lineStatus, 160, 200, 4);
}

bool sendLine(const String &text) {
  WiFiClientSecure client;
  client.setInsecure();                     // server certificate is not verified
  HTTPClient http;
  if (!http.begin(client, "https://api.line.me/v2/bot/message/push")) return false;
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", "Bearer " + token);
  String body = "{\"to\":\"" + userId + "\",\"messages\":[{\"type\":\"text\",\"text\":\"" + text + "\"}]}";
  int code = http.POST(body);
  Serial.printf("LINE HTTP %d %s\n", code, code > 0 ? http.getString().c_str() : "");
  http.end();
  lineStatus = (code == 200) ? "SENT" : "ERROR " + String(code);
  draw();
  return code == 200;
}

const char PAGE[] PROGMEM = R"HTML(<!doctype html><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>body{font-family:sans-serif;padding:16px}input{width:100%;box-sizing:border-box;font-size:16px;padding:10px;margin:4px 0 14px}</style>
<h2>ตั้งค่า SoupMala</h2>
<form method="post" action="/save">
ชื่อ Wi-Fi ร้าน (2.4GHz)<input name="ssid" required autocapitalize="off" autocorrect="off">
รหัส Wi-Fi<input name="pass" type="password">
Channel Access Token<input name="token" type="password" required>
User ID (ขึ้นต้นด้วย U)<input name="uid" required autocapitalize="off" autocorrect="off">
<input type="submit" value="บันทึก">
</form>)HTML";

String clean(String s) {                    // remove spaces and line breaks from pasted keys
  s.replace(" ", ""); s.replace("\r", ""); s.replace("\n", "");
  return s;
}

void handleSave() {
  String s = server.arg("ssid"), t = clean(server.arg("token")), u = clean(server.arg("uid"));
  if (s.isEmpty() || t.isEmpty() || !u.startsWith("U") || u.length() != 33) {
    server.send(400, "text/html; charset=utf-8", "<meta charset=utf-8>ข้อมูลไม่ครบ หรือ User ID ไม่ถูกต้อง กดย้อนกลับแล้วลองใหม่");
    return;
  }
  prefs.putString("ssid", s);
  prefs.putString("pass", server.arg("pass"));
  prefs.putString("token", t);
  prefs.putString("uid", u);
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

void setup() {
  Serial.begin(115200);
  pinMode(SENSOR_PIN, INPUT_PULLUP);
  pinMode(BOOT_PIN, INPUT_PULLUP);
  tft.init();
  tft.setRotation(1);
  prefs.begin("door", false);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  token = prefs.getString("token", "");
  userId = prefs.getString("uid", "");
  if (ssid.isEmpty() || token.isEmpty() || userId.isEmpty()) {
    startSetup();
    return;
  }
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid.c_str(), pass.c_str());
  delay(50);
  doorState = lastReading = digitalRead(SENSOR_PIN);
  draw();
}

void loop() {
  unsigned long now = millis();

  if (digitalRead(BOOT_PIN) == LOW) {
    if (!bootDown) bootDown = now;
    else if (now - bootDown > 3000) { prefs.clear(); ESP.restart(); }
  } else bootDown = 0;

  if (setupMode) {
    dns.processNextRequest();
    server.handleClient();
    return;
  }

  int reading = digitalRead(SENSOR_PIN);
  if (reading != lastReading) { lastReading = reading; changedAt = now; }
  if (reading != doorState && millis() - changedAt >= DEBOUNCE_MS) {
    doorState = reading;
    // alert only on CLOSED -> OPEN
    if (doorState == HIGH && (!everAlerted || now - lastAlert >= COOLDOWN_MS)) {
      pending = true; everAlerted = true; lastAlert = now; tries = 0;
    }
    draw();
  }

  bool online = WiFi.status() == WL_CONNECTED;
  if (online != wifiShown) { wifiShown = online; draw(); }
  if (!online) {
    if (now - lastWifiTry > 30000) { lastWifiTry = now; WiFi.reconnect(); }
    return;
  }

  bool canTry = lastTry == 0 || millis() - lastTry >= RETRY_MS;
  if (pending && (tries == 0 || canTry)) {
    lastTry = millis();
    tries++;
    if (sendLine("🚪 มีคนเปิดประตูร้าน SoupMala!") || tries >= MAX_TRIES) pending = false;
  } else if (!readySent && !pending && readyTries < MAX_TRIES && canTry) {
    lastTry = millis();
    readyTries++;
    readySent = sendLine("✅ ระบบแจ้งเตือนประตู SoupMala พร้อมทำงาน");
  }
}
