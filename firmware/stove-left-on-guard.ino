/*
 * 瓦斯爐忘關守護 Stove Left-On Guard
 * ESP32 Arduino firmware — alert only, NEVER auto shutoff gas.
 *
 * Sensors:
 *   - DS18B20 (OneWire, GPIO 4) : stove / pot surface temperature approx.
 *     (or thermocouple module mapped to the same readTemperatureC() stub)
 *   - HC-SR501 PIR (GPIO 27)    : kitchen presence (motion)
 *   - MQ-series gas sensor (GPIO 34, ADC) : relative gas concentration
 *   - Buzzer (GPIO 26), status LED (GPIO 2)
 *
 * Safety: this device only alerts (buzzer + MQTT). It does NOT close any
 * gas valve and must not be presented as doing so. It does not replace a
 * certified gas leak alarm or gas-company inspection.
 *
 * Libraries: WiFi (built-in), PubSubClient, OneWire, DallasTemperature.
 * Board: ESP32 Dev Module. Serial: 115200.
 */

#include <WiFi.h>
#include <PubSubClient.h>
#include <OneWire.h>
#include <DallasTemperature.h>

// ---------- User config (placeholders only — never commit real secrets) ----------
const char* WIFI_SSID     = "YOUR_WIFI_SSID";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
const char* MQTT_HOST     = "broker.emqx.io";   // change to your broker
const uint16_t MQTT_PORT  = 1883;
const char* DEVICE_ID     = "stove-guard-01";

const char* TOPIC_TELEMETRY = "home/kitchen/stove_guard/telemetry";
const char* TOPIC_ALERT     = "home/kitchen/stove_guard/alert";
const char* TOPIC_STATUS    = "home/kitchen/stove_guard/status";

// ---------- Pins ----------
constexpr int PIN_DS18B20 = 4;
constexpr int PIN_PIR     = 27;
constexpr int PIN_MQ_ADC  = 34;   // ADC1, input only
constexpr int PIN_BUZZER  = 26;
constexpr int PIN_LED     = 2;

// ---------- Thresholds (tune on site; MQ values are uncalibrated) ----------
constexpr float TEMP_HOT_C       = 80.0f;    // stove considered "on / hot"
constexpr float TEMP_DANGER_C    = 220.0f;   // overheating warning
constexpr int   GAS_WARN_PPM     = 800;      // relative, uncalibrated
constexpr int   GAS_DANGER_PPM   = 1400;     // relative, uncalibrated
constexpr uint32_t AWAY_LIMIT_MS = 180UL * 1000UL;  // absence timeout
constexpr uint32_t PUBLISH_MS    = 5000;
constexpr int RISK_ALERT         = 60;
constexpr int RISK_EMERGENCY     = 85;

OneWire oneWire(PIN_DS18B20);
DallasTemperature ds18b20(&oneWire);
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

uint32_t awaySinceMs = 0;      // 0 = not currently away-while-hot
uint32_t lastPublishMs = 0;
uint32_t lastMotionMs = 0;
String lastAlertKey = "";

float readTemperatureC() {
  ds18b20.requestTemperatures();
  float t = ds18b20.getTempCByIndex(0);
  if (t == DEVICE_DISCONNECTED_C || t < -20.0f || t > 400.0f) return NAN;
  return t;
  // Thermocouple alternative (MAX6675 / MAX31855): return its Celsius here.
  // DS18B20 max is 125 C — mount it to sense pot-wall / nearby surface
  // temperature as an approximation, never directly in flame.
}

int readGasPpmApprox() {
  // MQ sensors need warm-up + calibration in clean air and known gas.
  // This linear map is a relative trend indicator only, NOT a certified ppm.
  int raw = analogRead(PIN_MQ_ADC);            // 0..4095
  long ppm = map(raw, 400, 3200, 200, 2000);
  return (int)constrain(ppm, 0, 5000);
}

bool kitchenPresent() {
  if (digitalRead(PIN_PIR) == HIGH) lastMotionMs = millis();
  // PIR sees motion, not stillness: treat recent motion (60 s) as present.
  return (millis() - lastMotionMs) < 60000UL;
}

int riskScore(float tempC, int gasPpm, bool present, uint32_t awayMs,
              int &fTemp, int &fAway, int &fGas) {
  fTemp = (int)constrain((tempC - 60.0f) / 200.0f, 0.0f, 1.0f) * 40;
  fAway = (!present && tempC > TEMP_HOT_C)
              ? (int)(constrain((float)awayMs / (float)AWAY_LIMIT_MS, 0.0f, 1.0f) * 40)
              : 0;
  fGas  = (int)constrain((gasPpm - 300) / 1400.0f, 0.0f, 1.0f) * 35;
  return constrain(fTemp + fAway + fGas, 0, 100);
}

void beep(int times, int onMs, int offMs) {
  for (int i = 0; i < times; i++) {
    digitalWrite(PIN_BUZZER, HIGH); delay(onMs);
    digitalWrite(PIN_BUZZER, LOW);  delay(offMs);
  }
}

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("WiFi connecting");
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(400); Serial.print(".");
  }
  Serial.println(WiFi.status() == WL_CONNECTED ? " OK" : " FAILED (offline alert still works)");
}

void connectMqtt() {
  if (mqtt.connected() || WiFi.status() != WL_CONNECTED) return;
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  String clientId = String(DEVICE_ID) + "-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  if (mqtt.connect(clientId.c_str(), nullptr, nullptr,
                   TOPIC_STATUS, 1, true, "{\"online\":false}")) {
    mqtt.publish(TOPIC_STATUS, "{\"online\":true}", true);
    Serial.println("MQTT connected");
  } else {
    Serial.printf("MQTT failed rc=%d\n", mqtt.state());
  }
}

void publishAlert(const char* level, const char* code, const char* message,
                  float tempC, int gasPpm, uint32_t awaySec, int risk) {
  String key = String(level) + ":" + code;
  if (key == lastAlertKey) return;   // de-duplicate repeated alerts
  lastAlertKey = key;
  char payload[384];
  snprintf(payload, sizeof(payload),
    "{\"device\":\"%s\",\"level\":\"%s\",\"code\":\"%s\",\"message\":\"%s\","
    "\"temp_c\":%.1f,\"gas_ppm_approx\":%d,\"away_sec\":%lu,\"risk_score\":%d,"
    "\"auto_shutoff\":false,\"ts_ms\":%lu}",
    DEVICE_ID, level, code, message, tempC, gasPpm,
    (unsigned long)awaySec, risk, (unsigned long)millis());
  Serial.println(payload);
  if (mqtt.connected()) mqtt.publish(TOPIC_ALERT, payload, true);
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_PIR, INPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_LED, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  analogReadResolution(12);
  ds18b20.begin();
  lastMotionMs = millis();  // assume present at boot; PIR needs warm-up ~30-60 s
  connectWiFi();
  connectMqtt();
  beep(1, 120, 0);
  Serial.println("Stove Left-On Guard ready (alert only, no auto shutoff)");
}

void loop() {
  connectWiFi();
  connectMqtt();
  mqtt.loop();

  float tempC = readTemperatureC();
  bool tempOk = !isnan(tempC);
  if (!tempOk) tempC = 0.0f;
  int gasPpm = readGasPpmApprox();
  bool present = kitchenPresent();
  uint32_t now = millis();

  bool hotAndAway = tempOk && tempC > TEMP_HOT_C && !present;
  if (hotAndAway) {
    if (awaySinceMs == 0) awaySinceMs = now;
  } else {
    awaySinceMs = 0;
  }
  uint32_t awayMs = awaySinceMs ? (now - awaySinceMs) : 0;
  uint32_t awaySec = awayMs / 1000;

  int fTemp, fAway, fGas;
  int risk = riskScore(tempC, gasPpm, present, awayMs, fTemp, fAway, fGas);

  // ---- Local alerting first (works even offline) ----
  digitalWrite(PIN_LED, risk >= RISK_ALERT ? HIGH : LOW);
  if (gasPpm > GAS_DANGER_PPM) {
    publishAlert("danger", "gas_high",
      "Gas concentration abnormal. Do not switch electrics; ventilate, leave, call 119 / gas company. Alert only - no auto shutoff.",
      tempC, gasPpm, awaySec, risk);
    beep(4, 180, 120);
  } else if (hotAndAway && awayMs >= AWAY_LIMIT_MS) {
    publishAlert("danger", "absence_timeout",
      "Stove hot and kitchen empty over limit. Return and turn off manually. Alert only - no auto shutoff.",
      tempC, gasPpm, awaySec, risk);
    beep(3, 220, 140);
  } else if (tempOk && tempC > TEMP_DANGER_C) {
    publishAlert("warn", "overheat",
      "Stove temperature above warning threshold. Check for dry pot / overheated oil.",
      tempC, gasPpm, awaySec, risk);
    beep(2, 150, 150);
  } else if (risk >= RISK_EMERGENCY) {
    publishAlert("danger", "risk_emergency", "AI risk score emergency level.",
                 tempC, gasPpm, awaySec, risk);
    beep(3, 180, 120);
  } else if (risk < RISK_ALERT) {
    lastAlertKey = "";  // re-arm alerts after returning to normal
  }

  // ---- Telemetry ----
  if (now - lastPublishMs >= PUBLISH_MS) {
    lastPublishMs = now;
    char payload[448];
    snprintf(payload, sizeof(payload),
      "{\"device\":\"%s\",\"temp_c\":%.1f,\"temp_ok\":%s,"
      "\"gas_ppm_approx\":%d,\"pir_present\":%s,\"away_sec\":%lu,"
      "\"risk_score\":%d,\"risk_factors\":{\"temp\":%d,\"away\":%d,\"gas\":%d},"
      "\"stove_hot\":%s,\"auto_shutoff\":false,\"ts_ms\":%lu}",
      DEVICE_ID, tempC, tempOk ? "true" : "false", gasPpm,
      present ? "true" : "false", (unsigned long)awaySec, risk,
      fTemp, fAway, fGas,
      (tempOk && tempC > TEMP_HOT_C) ? "true" : "false",
      (unsigned long)now);
    Serial.println(payload);
    if (mqtt.connected()) mqtt.publish(TOPIC_TELEMETRY, payload, true);
  }

  delay(500);
}
