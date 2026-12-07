/*
 * smart_bedroom_esp32.ino — STM32 UART -> ESP32-S3 -> NETPIE Shadow (+ LINE alert, plan A)
 * ----------------------------------------------------------------------------------
 * Based on the team's bridge sketch (UART reader + MQTT reconnect kept as-is).
 * Added:
 *   - parse each UART line into humidity / light / sound (BedroomData.h)
 *   - validity flags, draft score/roomStatus/advice (person 1 owns final formula)
 *   - AlertEngine (person 2): alertState / alertEventId / alertMsg
 *   - deviceId / seq, publish every 5 s to @shadow/data/update
 *   - field names follow the team spec exactly (lightLux = relative 0..100)
 *   - credentials moved to secrets.h (never commit it)
 *
 * NETPIE Trigger (on this device): SHADOW.UPDATED
 *   condition: $NEW.alertEventId != null && $NEW.alertEventId != $PREV.alertEventId
 *   action: line_push, context msg = $CUR.alertMessage
 *
 * Files in this sketch folder: smart_bedroom_esp32.ino, AlertEngine.h, BedroomData.h, secrets.h
 * Library: PubSubClient.  Board: ESP32S3 Dev Module.
 */
#include <WiFi.h>
#include <PubSubClient.h>
#include "secrets.h"
#include "BedroomData.h"
#include "AlertEngine.h"

#define STM_RX_PIN 18
#define STM_TX_PIN 17

#define DEVICE_ID          "bedroom-01"
#define PUBLISH_PERIOD_MS  5000
#define STALE_UART_MS      15000   // no UART line for 15 s -> all sensors invalid
// Newline inside alertMsg. "\n" = real line break (try first).
// If LINE shows nothing or broken text, change to " | ".
#define ALERT_NEWLINE      "\n"

using namespace bedroom;

WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);
AlertEngine alerts;
CalibConfig calib;     // adjust lightRawDark/Bright, soundP2PQuiet/Loud after testing

// UART line buffer: max 255 bytes per line
char uartBuffer[256];
size_t uartLength = 0;
bool discardLine = false;

Reading lastReading;
bool hasReading = false;
unsigned long lastLineMs = 0;
unsigned long uartSequence = 0;

char bootId[24];
unsigned long seq = 0;
unsigned long lastWifiRetry = 0;
unsigned long lastMqttRetry = 0;
unsigned long lastPublish = 0;

// make text safe for JSON
String escapeJson(const char *input) {
  String output;
  output.reserve(strlen(input) * 2);
  for (size_t i = 0; input[i]; i++) {
    unsigned char c = input[i];
    if (c == '"' || c == '\\') { output += '\\'; output += (char)c; }
    else if (c == '\n') output += "\\n";
    else if (c < 0x20) { char e[7]; snprintf(e, sizeof(e), "\\u%04x", (unsigned)c); output += e; }
    else output += (char)c;
  }
  return output;
}

// read byte by byte, no blocking
void readSTM32() {
  while (Serial1.available() > 0) {
    char c = (char)Serial1.read();
    if (c == '\r' || c == '\n') {
      if (!discardLine && uartLength > 0) {
        uartBuffer[uartLength] = '\0';
        Reading r;
        if (parseLine(uartBuffer, r)) {
          lastReading = r;
          hasReading = true;
          lastLineMs = millis();
          uartSequence++;
          Serial.print("STM32: ");
          Serial.println(uartBuffer);
        } else {
          Serial.print("STM32 (ignored, no sensor keys): ");
          Serial.println(uartBuffer);
        }
      }
      uartLength = 0;
      discardLine = false;
      continue;
    }
    if (discardLine) continue;
    if (c == '\0' || uartLength >= sizeof(uartBuffer) - 1) {
      discardLine = true;
      uartLength = 0;
      Serial.println("UART: invalid/too long; discard this line");
    } else {
      uartBuffer[uartLength++] = c;
    }
  }
}

static void addNum(String &p, const char *key, float v, int decimals) {
  p += ",\""; p += key; p += "\":"; p += String(v, decimals);
}
static void addBool(String &p, const char *key, bool v) {
  p += ",\""; p += key; p += "\":"; p += v ? "true" : "false";
}
static void addStr(String &p, const char *key, const char *v) {
  p += ",\""; p += key; p += "\":\""; p += escapeJson(v); p += "\"";
}

void publishRoom() {
  unsigned long now = millis();
  bool fresh = hasReading && (now - lastLineMs) <= STALE_UART_MS;
  RoomData d = buildRoomData(lastReading, fresh, calib);

  AlertInput in = { d.humidityPct, d.humidityValid,
                    d.lightIndex,  d.lightValid,
                    d.soundIndex,  d.soundValid,
                    /*trackingActive*/ true };
  AlertOutput a = alerts.update(in, now);
  seq++;

  String payload;
  payload.reserve(2600);
  payload = "{\"data\":{\"deviceId\":\"" DEVICE_ID "\"";
  // ---- fields in the team Schema (exact names) ----
  addStr(payload, "bootId", bootId);
  addNum(payload, "seq", seq, 0);
  addNum(payload, "humidityPct", d.humidityPct, 0);
  addBool(payload, "humidityValid", d.humidityValid);
  addNum(payload, "lightLux", d.lightIndex, 0);        // relative 0..100 (KY-018 is not real lux)
  addBool(payload, "lightValid", d.lightValid);
  addNum(payload, "soundIndex", d.soundIndex, 0);      // 0..100
  addBool(payload, "soundValid", d.soundValid);
  addNum(payload, "score", (float)d.score, 0);
  addBool(payload, "scoreValid", d.scoreValid);
  addStr(payload, "roomStatus", d.roomStatus);
  addStr(payload, "advice", d.advice);
  addStr(payload, "alertState", a.alertState);
  // ---- alert fields (already in the team Schema) ----
  addStr(payload, "alertEventId", a.alertEventId);     // LINE trigger watches this
  addStr(payload, "alertMessage", a.alertMsg);         // LINE message text (Schema name)
  // ---- optional: add tempC / noiseCount (number) to the Schema to keep them ----
  if (d.temperatureValid) addNum(payload, "tempC", d.temperatureC, 1);
  addNum(payload, "noiseCount", (float)d.noiseCount, 0);
  payload += "}}";

  bool ok = mqtt.beginPublish("@shadow/data/update", payload.length(), false);
  if (ok) {
    size_t written = mqtt.write((const uint8_t *)payload.c_str(), payload.length());
    ok = (written == payload.length()) && (mqtt.endPublish() == 1);
  }

  Serial.printf("[%lu] %s hum=%.0f%s light=%.0f%s sound=%.0f%s score=%d%s alert=%s %s\n",
                seq, ok ? "pub ok" : "PUB FAIL",
                d.humidityPct, d.humidityValid ? "" : "(x)",
                d.lightIndex, d.lightValid ? "" : "(x)",
                d.soundIndex, d.soundValid ? "" : "(x)",
                d.score, d.scoreValid ? "" : "(x)", a.alertState, a.alertEventId);
  if (a.newEvent) {
    Serial.println("---- NEW LINE EVENT ----");
    Serial.println(a.alertMsg);
    Serial.println("------------------------");
  }
  if (!ok) {
    wifiClient.stop();   // reconnect on next loop
    Serial.println("Publish failed; will reconnect");
  }
}

void setup() {
  Serial.begin(115200);
  Serial1.setRxBufferSize(4096);
  Serial1.begin(115200, SERIAL_8N1, STM_RX_PIN, STM_TX_PIN);
  delay(1000);
  Serial.println("\n--- Smart Bedroom: STM32 UART -> ESP32 -> NETPIE (+LINE alert) ---");

  snprintf(bootId, sizeof(bootId), "boot-%08lx", (unsigned long)esp_random());
  AlertConfig cfg;
  cfg.newline  = ALERT_NEWLINE;
  cfg.lightFmt = "%.0f/100";
  cfg.lightOn  = 20;  cfg.lightOff = 15;   // lightIndex 0..100 (not lux)
  alerts.begin(DEVICE_ID, bootId, cfg);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  mqtt.setServer("mqtt.netpie.io", 1883);
}

void loop() {
  readSTM32();   // always read UART, even without Wi-Fi
  unsigned long now = millis();

  if (WiFi.status() != WL_CONNECTED) {
    if (now - lastWifiRetry >= 10000) {
      lastWifiRetry = now;
      Serial.println("Retrying Wi-Fi...");
      WiFi.reconnect();
    }
    delay(1);
    return;
  }

  if (!mqtt.connected()) {
    if (now - lastMqttRetry >= 5000) {
      lastMqttRetry = now;
      Serial.print("Wi-Fi IP: ");
      Serial.println(WiFi.localIP());
      if (mqtt.connect(NETPIE_CLIENT_ID, NETPIE_TOKEN, NETPIE_SECRET)) Serial.println("NETPIE connected!");
      else { Serial.print("MQTT failed, state = "); Serial.println(mqtt.state()); }
      readSTM32();
    }
    delay(1);
    return;
  }

  mqtt.loop();

  now = millis();
  if (now - lastPublish >= PUBLISH_PERIOD_MS) {
    lastPublish = now;
    publishRoom();
  }
  delay(1);
}
