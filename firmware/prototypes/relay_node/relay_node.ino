/**
 * ============================================================================
 * Relay Node  —  bench prototype of the ground-floor pump switch
 * ============================================================================
 * One relay, one manual toggle switch, and the AquaMind debug protocol so the
 * relay can be driven from tools/debug-hub (WiFi/LAN or USB serial):
 *   - every flip of the toggle switch, in either direction, toggles the pump,
 *     so the switch and the app never fight over who is "right"
 *   - cmd pump {on:true|false} / cmd toggle from the hub
 *   - always boots with the pump OFF (a power cut must never restart it)
 *   - switches itself off after maxRunS seconds, with or without WiFi
 *   - WiFi never blocks the loop: the switch works with the router down
 *
 * BENCH ONLY: no mains on the relay contacts. Drive an LED or nothing.
 *
 * Wiring (ESP32-C3 Super Mini):
 *   GPIO4 -> relay module IN   (+10k GPIO4->GND so it stays off while booting)
 *   GPIO5 -> toggle switch -> GND   (internal pull-up, no resistor needed)
 *   GPIO8    onboard LED, mirrors the relay
 * Avoid GPIO2/8/9 for inputs: they decide the boot mode.
 * Pins for ESP32-S3, classic ESP32 and ESP8266 are below.
 *
 * Messages (line-delimited JSON, same contract as net_node / debug-hub):
 *   telemetry data: relay, source, onForS, maxRunS, switchClosed, switchFlips,
 *                   wifi, rssi, uptimeMs, heapFree
 *   source = what last changed the relay: boot | switch | app | timer
 *
 * Libraries: ArduinoJson (already in firmware/libraries.txt).
 *
 * FLASH (from firmware/):
 *   cp prototypes/relay_node/secrets.example.h prototypes/relay_node/secrets.h   # then edit
 *   arduino-cli compile --fqbn esp32:esp32:nologo_esp32c3_super_mini prototypes/relay_node
 *   arduino-cli upload  --fqbn esp32:esp32:nologo_esp32c3_super_mini -p <port> prototypes/relay_node
 * ============================================================================
 */

#if defined(ESP32)
  #include <WiFi.h>
#else
  #include <ESP8266WiFi.h>
#endif
#include <WiFiUdp.h>
#include <ArduinoJson.h>

#if __has_include("secrets.h")
  #include "secrets.h"
#else
  #include "secrets.example.h"
#endif

// ---------------------------------------------------------------------------
// Configuration (edit these)
// ---------------------------------------------------------------------------
#define DEVICE_ID     "pump-01"
#define DEVICE_ROLE   "pump"
#define DEVICE_NAME   "Pump Node 01"
#define FW_VERSION    "relay-0.1.0"

#define TCP_PORT        3333
#define DISCOVERY_PORT  3334
#define DISCOVERY_MAGIC "AQUAMIND_HUB"

// Most opto-isolated relay boards switch on when IN is pulled LOW. Set this to
// 1 for those; then use a 10k pull-UP on the relay pin instead of a pull-down.
#define RELAY_ACTIVE_LOW 0

#if defined(CONFIG_IDF_TARGET_ESP32C3)
  #define RELAY_PIN  4
  #define SWITCH_PIN 5
  #define LED_PIN    8      // blue onboard LED, lit when LOW
  #define LED_ACTIVE_LOW 1
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
  #define RELAY_PIN  4
  #define SWITCH_PIN 5
  #define LED_PIN    -1     // the S3 Super Mini's LED is an RGB pixel; skipped
  #define LED_ACTIVE_LOW 0
#elif defined(ESP32)
  #define RELAY_PIN  26     // classic ESP32: GPIO4/5 are boot-strap pins there
  #define SWITCH_PIN 27
  #define LED_PIN    2
  #define LED_ACTIVE_LOW 0
#else
  #define RELAY_PIN  14     // D5
  #define SWITCH_PIN 12     // D6
  #define LED_PIN    2      // onboard LED, lit when LOW
  #define LED_ACTIVE_LOW 1
#endif

#define DEBOUNCE_MS      50
#define MAX_RUN_S_MIN    10
#define MAX_RUN_S_MAX    14400   // 4 h hard ceiling, whatever setConfig says

// ---------------------------------------------------------------------------
WiFiServer server(TCP_PORT);
WiFiClient client;
WiFiUDP udp;

// Runtime config (mutable via setConfig, lost on reboot)
uint32_t sampleMs = 2000;
uint32_t maxRunS = 45 * 60;

// Relay state
bool relayOn = false;
const char* source = "boot";
unsigned long onSinceMs = 0;

// Switch debounce
int swStable = HIGH, swLastRaw = HIGH;
unsigned long swChangedAt = 0;
uint32_t switchFlips = 0;

bool netStarted = false, wasConnected = false;
unsigned long lastSample = 0, lastAnnounce = 0, startMs = 0;
String rxBuf, serialBuf;

// ---------------------------------------------------------------------------
// Messaging — every frame goes to the hub's TCP link (if any) and USB serial
// ---------------------------------------------------------------------------
void emit(JsonDocument& doc) {
  if (client && client.connected()) { serializeJson(doc, client); client.print('\n'); }
  serializeJson(doc, Serial); Serial.print('\n');
}

void sendAnnounce() {
  JsonDocument d;
  d["type"] = "announce"; d["id"] = DEVICE_ID; d["role"] = DEVICE_ROLE;
  d["name"] = DEVICE_NAME; d["fw"] = FW_VERSION; d["tcpPort"] = TCP_PORT;
  JsonArray caps = d["caps"].to<JsonArray>();
  caps.add("relay"); caps.add("switch");
  emit(d);
}

void sendConfig() {
  JsonDocument d;
  d["type"] = "config"; d["id"] = DEVICE_ID;
  JsonObject c = d["config"].to<JsonObject>();
  c["deviceId"] = DEVICE_ID; c["sampleMs"] = sampleMs; c["maxRunS"] = maxRunS;
  emit(d);
}

void sendAck(const char* cmd, bool ok, const char* msg) {
  JsonDocument d;
  d["type"] = "ack"; d["id"] = DEVICE_ID; d["cmd"] = cmd; d["ok"] = ok; d["msg"] = msg;
  emit(d);
}

void sendLog(const char* level, const char* msg) {
  JsonDocument d;
  d["type"] = "log"; d["id"] = DEVICE_ID; d["level"] = level; d["msg"] = msg; d["ts"] = millis();
  emit(d);
}

void sendTelemetry() {
  JsonDocument d;
  d["type"] = "telemetry"; d["id"] = DEVICE_ID; d["ts"] = millis();
  JsonObject t = d["data"].to<JsonObject>();
  t["relay"] = relayOn;
  t["source"] = source;
  t["onForS"] = relayOn ? (millis() - onSinceMs) / 1000 : 0;
  t["maxRunS"] = maxRunS;
  t["switchClosed"] = swStable == LOW;
  t["switchFlips"] = switchFlips;
  t["wifi"] = WiFi.status() == WL_CONNECTED;
  if (WiFi.status() == WL_CONNECTED) t["rssi"] = WiFi.RSSI();
  t["uptimeMs"] = millis() - startMs;
  t["heapFree"] = ESP.getFreeHeap();
  emit(d);
}

// ---------------------------------------------------------------------------
// Relay
// ---------------------------------------------------------------------------
void writeOutputs() {
  digitalWrite(RELAY_PIN, (relayOn != RELAY_ACTIVE_LOW) ? HIGH : LOW);
  if (LED_PIN >= 0) digitalWrite(LED_PIN, (relayOn != LED_ACTIVE_LOW) ? HIGH : LOW);
}

// The one place the relay changes. `why` is reported as the telemetry source.
void setRelay(bool on, const char* why) {
  if (on == relayOn) return;
  relayOn = on;
  source = why;
  if (on) onSinceMs = millis();
  writeOutputs();
  char buf[40]; snprintf(buf, sizeof(buf), "pump %s (%s)", on ? "ON" : "OFF", why);
  sendLog("info", buf);
  sendTelemetry();                                  // don't wait for the next sample
}

void pollSwitch(unsigned long now) {
  int raw = digitalRead(SWITCH_PIN);
  if (raw != swLastRaw) { swLastRaw = raw; swChangedAt = now; return; }
  if (raw != swStable && now - swChangedAt >= DEBOUNCE_MS) {
    swStable = raw;
    switchFlips++;
    setRelay(!relayOn, "switch");
  }
}

void enforceMaxRun(unsigned long now) {
  if (relayOn && now - onSinceMs >= maxRunS * 1000UL) setRelay(false, "timer");
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------
void handleMessage(const String& line) {
  JsonDocument d;
  if (deserializeJson(d, line)) return;             // ignore malformed / human input
  const char* type = d["type"] | "";

  if (!strcmp(type, "ping"))           sendAnnounce();
  else if (!strcmp(type, "getConfig")) sendConfig();
  else if (!strcmp(type, "setConfig")) {
    if (d["config"]["sampleMs"].is<uint32_t>()) {
      uint32_t ms = d["config"]["sampleMs"];
      sampleMs = ms < 500 ? 500 : ms;
    }
    if (d["config"]["maxRunS"].is<uint32_t>())
      maxRunS = constrain(d["config"]["maxRunS"].as<uint32_t>(), MAX_RUN_S_MIN, MAX_RUN_S_MAX);
    sendAck("setConfig", true, "applied"); sendConfig();
  }
  else if (!strcmp(type, "cmd")) {
    const char* c = d["cmd"] | "";
    if (!strcmp(c, "pump")) {
      if (!d["args"]["on"].is<bool>()) { sendAck(c, false, "args.on must be true/false"); return; }
      setRelay(d["args"]["on"].as<bool>(), "app");
      sendAck(c, true, relayOn ? "on" : "off");
    } else if (!strcmp(c, "toggle")) {
      setRelay(!relayOn, "app");
      sendAck(c, true, relayOn ? "on" : "off");
    } else if (!strcmp(c, "reboot")) {
      setRelay(false, "app");
      sendAck(c, true, "rebooting"); delay(200); ESP.restart();
    } else sendAck(c, false, "unknown cmd");
  }
}

// Collect newline-terminated lines from a stream without blocking.
void readLines(Stream& in, String& buf) {
  while (in.available()) {
    char ch = in.read();
    if (ch == '\n') { handleMessage(buf); buf = ""; }
    else if (ch != '\r' && buf.length() < 512) buf += ch;
  }
}

// ---------------------------------------------------------------------------
// WiFi — started once, never waited on
// ---------------------------------------------------------------------------
void serviceWifi(unsigned long now) {
  bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !wasConnected) {
    Serial.printf("[relay_node] WiFi up, IP %s  TCP %d\n", WiFi.localIP().toString().c_str(), TCP_PORT);
    if (!netStarted) { server.begin(); udp.begin(DISCOVERY_PORT); netStarted = true; }
  } else if (!connected && wasConnected) {
    Serial.println("[relay_node] WiFi lost, retrying in the background");
  }
  wasConnected = connected;
  if (!connected) return;

  // Accept a single hub connection.
  if (!client || !client.connected()) {
    WiFiClient c = server.accept();
    if (c) { client = c; client.setNoDelay(true); sendAnnounce(); sendConfig(); sendTelemetry(); }
  }
  if (client && client.connected()) readLines(client, rxBuf);

  // UDP announce broadcast so the hub auto-discovers us.
  if (now - lastAnnounce >= 3000) {
    lastAnnounce = now;
    JsonDocument d;
    d["magic"] = DISCOVERY_MAGIC; d["id"] = DEVICE_ID; d["role"] = DEVICE_ROLE;
    d["name"] = DEVICE_NAME; d["fw"] = FW_VERSION; d["tcpPort"] = TCP_PORT;
    udp.beginPacket(IPAddress(255, 255, 255, 255), DISCOVERY_PORT);
    serializeJson(d, udp);
    udp.endPacket();
  }
}

// ---------------------------------------------------------------------------
void setup() {
  // Relay off before anything else, including Serial.
  pinMode(RELAY_PIN, OUTPUT);
  if (LED_PIN >= 0) pinMode(LED_PIN, OUTPUT);
  writeOutputs();

  pinMode(SWITCH_PIN, INPUT_PULLUP);
  delay(5);
  // Wherever the switch sits at boot is "no change"; only flips count.
  swStable = swLastRaw = digitalRead(SWITCH_PIN);

  Serial.begin(115200);
  startMs = millis();
  Serial.printf("\n[relay_node] %s (%s) relay=GPIO%d switch=GPIO%d, pump OFF\n",
                DEVICE_NAME, DEVICE_ID, RELAY_PIN, SWITCH_PIN);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
}

void loop() {
  unsigned long now = millis();
  pollSwitch(now);
  enforceMaxRun(now);
  readLines(Serial, serialBuf);
  serviceWifi(now);

  if (now - lastSample >= sampleMs) { lastSample = now; sendTelemetry(); }
  delay(2);
}
