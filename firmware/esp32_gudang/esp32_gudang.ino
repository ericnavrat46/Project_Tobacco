/*****************************************************************
 *  ESP32 TobaccoGuard – Kontrol Kipas Gudang via MQTT
 *
 *  STARTUP:
 *    1. Self-test LCD, Buzzer (beep 100ms), dan Relay Kipas (300ms)
 *    2. Warm-up koil MQ (20s) -> nilai gas ditahan 0
 *    3. Auto-kalibrasi baseline udara bersih MQ (5s) -> nilai gas ditahan 0
 *
 *  AUTO MODE:
 *    1. Gas >= gas_threshold                -> Buzzer ON, Kipas ON
 *    2. Sensor DHT22 gagal dibaca           -> Kipas OFF (pengamanan)
 *    3. Suhu < min atau Hum < min           -> Kipas OFF
 *    4. Suhu > max atau Hum > max           -> Kipas ON
 *    5. Suhu & Hum dalam rentang optimal    -> Kipas OFF
 *
 *  MANUAL MODE:
 *    Kipas mengikuti perintah ON/OFF dari web UI secara real-time via MQTT
 *****************************************************************/

#include <WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>
#include <ArduinoJson.h>

// =============================================================
// 1. Konfigurasi Wi-Fi, MQTT & Pin Hardware
// =============================================================
const char* WIFI_SSID            = "MUTIARA";
const char* WIFI_PASSWORD        = "M4m4p4p4";
const char* MQTT_BROKER          = "broker.hivemq.com";
const int   MQTT_PORT            = 1883;
const char* TOPIC_GUDANG_SENSOR  = "tobaccoguard/gudang/sensor";
const char* TOPIC_GUDANG_CONTROL = "tobaccoguard/gudang/fan_state";

#define MQ_PIN       34
#define DHTPIN       14
#define BUZZER_PIN   13
#define FAN_PIN      26
#define SDA_PIN      32
#define SCL_PIN      33
#define DHTTYPE      DHT22
#define BUZZER_ON    LOW
#define BUZZER_OFF   HIGH

// =============================================================
// 2. Parameter Kalibrasi Setiap Komponen Gudang
// =============================================================
const float TEMP_OFFSET           = 0.0;   // Koreksi kalibrasi DHT22 (°C) terhadap termometer standar
const float HUM_OFFSET            = 0.0;   // Koreksi kalibrasi DHT22 (%RH) terhadap higrometer standar
const int   GAS_CLEAN_REF         = 400;   // Nilai dasar gas di udara bersih (aman < gas_min 1050)
const unsigned long MQ_WARMUP_MS  = 20000; // Pemanasan awal koil MQ (20 detik)
const unsigned long MQ_CALIB_MS   = 5000;  // Pengambilan baseline udara bersih (5 detik pasca warm-up)

const unsigned long SENSOR_INTERVAL_MS    = 1000;
const unsigned long RECONNECT_INTERVAL_MS = 3000;

WiFiClient espClient;
PubSubClient mqttClient(espClient);
LiquidCrystal_I2C lcd(0x27, 16, 2);
DHT dht(DHTPIN, DHTTYPE);

// =============================================================
// 3. Threshold & State Global
// =============================================================
float thresholdSuhuMin       = 25.0;
float thresholdSuhuMax       = 30.0;
float thresholdKelembapanMin = 40.0;
float thresholdKelembapanMax = 50.0;
int   thresholdGasMin        = 1050;
int   thresholdGas           = 1500;

unsigned long prevSensorMillis     = 0;
unsigned long lastReconnectAttempt = 0;

float lastTempC      = 0.0;
float lastHumidity   = 0.0;
bool  hasFirstDht    = false;
int   lastGasValue   = 0;

long  gasCalibSum    = 0;
int   gasCalibCount  = 0;
int   gasBaseline    = 0;
bool  gasCalibrated  = false;

bool  manualMode     = false;
bool  fanStateManual = false;
bool  autoFanState   = false;

// Relay 5V: Open-Drain (OUTPUT LOW = ON, INPUT Hi-Z = OFF agar aman untuk GPIO 3.3V)
void setFanPin(bool on) {
  if (on) {
    pinMode(FAN_PIN, OUTPUT);
    digitalWrite(FAN_PIN, LOW);
  } else {
    pinMode(FAN_PIN, INPUT);
  }
}

int readGasSmoothed() {
  long total = 0;
  for (int i = 0; i < 10; i++) {
    total += analogRead(MQ_PIN);
    delay(2);
  }
  return (int)(total / 10);
}

// =============================================================
// 4. Koneksi Wi-Fi & MQTT
// =============================================================
void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  Serial.printf("[WiFi] Connecting to %s", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 8000) {
    delay(250);
    Serial.print('.');
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("\n[WiFi] Connected! IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\n[WiFi] Failed - will retry later");
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  StaticJsonDocument<384> doc;
  DeserializationError err = deserializeJson(doc, payload, length);
  if (err) {
    Serial.printf("[JSON] Parse error: %s\n", err.c_str());
    return;
  }

  if (doc.containsKey("suhu_min"))       thresholdSuhuMin       = doc["suhu_min"].as<float>();
  if (doc.containsKey("suhu_max"))       thresholdSuhuMax       = doc["suhu_max"].as<float>();
  if (doc.containsKey("kelembapan_min")) thresholdKelembapanMin = doc["kelembapan_min"].as<float>();
  if (doc.containsKey("kelembapan_max")) thresholdKelembapanMax = doc["kelembapan_max"].as<float>();
  if (doc.containsKey("gas_min"))        thresholdGasMin        = doc["gas_min"].as<int>();
  if (doc.containsKey("gas_threshold"))  thresholdGas           = doc["gas_threshold"].as<int>();

  bool modeChanged = false;
  if (const char* modeCmd = doc["mode"]) {
    bool newManual = (strcasecmp(modeCmd, "MANUAL") == 0);
    if (newManual != manualMode) {
      manualMode = newManual;
      modeChanged = true;
      if (manualMode) autoFanState = false;
      else            fanStateManual = false;
      Serial.printf("[Mode] -> %s\n", manualMode ? "MANUAL" : "AUTO");
    }
  }

  const char* fanCmd = doc["fan"];
  if (fanCmd && manualMode) {
    bool newFan = (strcasecmp(fanCmd, "ON") == 0);
    if (modeChanged || newFan != fanStateManual) {
      fanStateManual = newFan;
      setFanPin(fanStateManual);
      Serial.printf("[Fan MANUAL] -> %s\n", fanStateManual ? "ON" : "OFF");
    }
  }
}

void ensureMQTTConnected() {
  if (WiFi.status() != WL_CONNECTED || mqttClient.connected()) return;

  unsigned long now = millis();
  if (now - lastReconnectAttempt < RECONNECT_INTERVAL_MS) return;
  lastReconnectAttempt = now;

  String clientId = "ESP32-Gudang-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  if (mqttClient.connect(clientId.c_str())) {
    mqttClient.subscribe(TOPIC_GUDANG_CONTROL, 1);
    Serial.printf("[MQTT] Connected & Subscribed: %s\n", TOPIC_GUDANG_CONTROL);
  } else {
    Serial.printf("[MQTT] Gagal konek (rc=%d)\n", mqttClient.state());
  }
}

void publishSensorData(float suhu, float hum, int gas, bool fanOn, bool alarmOn) {
  if (!mqttClient.connected()) return;

  char payload[160];
  snprintf(payload, sizeof(payload),
           "{\"suhu\":%.1f,\"kelembapan\":%.1f,\"gas\":%d,\"status_fan\":%s,\"status_alarm\":%s}",
           isnan(suhu) ? 0.0f : suhu,
           isnan(hum) ? 0.0f : hum,
           gas,
           fanOn ? "true" : "false",
           alarmOn ? "true" : "false");

  mqttClient.publish(TOPIC_GUDANG_SENSOR, payload);
}

// =============================================================
// 5. Kendali Kipas AUTO & Tampilan LCD
// =============================================================
void updateAutoFan(float suhu, float hum, bool gasDanger, bool dhtValid) {
  bool nextFan = false;
  const char* reason = "OPTIMAL_OFF";

  if (gasDanger) {
    nextFan = true;  reason = "GAS_DANGER_FAN_ON";
  } else if (!dhtValid) {
    nextFan = false; reason = "DHT_ERROR_SAFE_OFF";
  } else if (suhu < thresholdSuhuMin || hum < thresholdKelembapanMin) {
    nextFan = false; reason = "LOW_TEMP_OR_HUM_OFF";
  } else if (suhu > thresholdSuhuMax || hum > thresholdKelembapanMax) {
    nextFan = true;  reason = "HIGH_TEMP_OR_HUM_ON";
  }

  if (nextFan != autoFanState) {
    autoFanState = nextFan;
    Serial.printf("[Fan AUTO] %s (%s)\n", autoFanState ? "ON" : "OFF", reason);
  }
  setFanPin(autoFanState);
}

void updateLCD(bool warmingUp, bool calibrating, int remainSec, bool gasDanger, bool dhtValid, bool fanOn) {
  char line1[17], line2[17];

  if (gasDanger) {
    snprintf(line1, sizeof(line1), "!! GAS BAHAYA !!");
    snprintf(line2, sizeof(line2), "G:%-4d F:%s", lastGasValue, fanOn ? "ON" : "OFF");
  } else if (!dhtValid) {
    snprintf(line1, sizeof(line1), "DHT22 GAGAL BACA");
    if (warmingUp)        snprintf(line2, sizeof(line2), "MQ Warm-up: %2ds", remainSec);
    else if (calibrating) snprintf(line2, sizeof(line2), "MQ Kalibrasi:%2ds", remainSec);
    else                  snprintf(line2, sizeof(line2), "F:%s (AMAN)", fanOn ? "ON" : "OFF");
  } else {
    snprintf(line1, sizeof(line1), "T:%.1fC H:%d%%", lastTempC, (int)lastHumidity);
    if (warmingUp)        snprintf(line2, sizeof(line2), "MQ Warm-up: %2ds", remainSec);
    else if (calibrating) snprintf(line2, sizeof(line2), "MQ Kalibrasi:%2ds", remainSec);
    else                  snprintf(line2, sizeof(line2), "G:%-4d F:%s", lastGasValue, fanOn ? "ON" : "OFF");
  }

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(line1);
  lcd.setCursor(0, 1);
  lcd.print(line2);
}

// =============================================================
// 6. Setup (Self-Test Hardware) & Loop Utama
// =============================================================
void setup() {
  Serial.begin(115200);
  delay(400);
  Serial.println("\n=== TobaccoGuard ESP32 Gudang (MQTT) ===");

  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, BUZZER_OFF);
  setFanPin(false);
  pinMode(MQ_PIN, INPUT);

  Wire.begin(SDA_PIN, SCL_PIN);
  lcd.init();
  lcd.backlight();
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("TobaccoGuard IoT");
  lcd.setCursor(0, 1);
  lcd.print("Self-Test HW...");

  // Uji singkat Buzzer (100ms) & Relay Kipas (300ms) saat startup
  digitalWrite(BUZZER_PIN, BUZZER_ON);
  delay(100);
  digitalWrite(BUZZER_PIN, BUZZER_OFF);
  setFanPin(true);
  delay(300);
  setFanPin(false);

  dht.begin();
  connectWiFi();
  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setBufferSize(512);
  mqttClient.setCallback(mqttCallback);
  ensureMQTTConnected();

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("System Ready");
  lcd.setCursor(0, 1);
  lcd.print(WiFi.status() == WL_CONNECTED ? "WiFi+MQTT OK" : "WiFi OFF");
  delay(800);
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) connectWiFi();
  ensureMQTTConnected();
  mqttClient.loop();

  unsigned long now = millis();
  if (now - prevSensorMillis < SENSOR_INTERVAL_MS) {
    delay(10);
    return;
  }
  prevSensorMillis = now;

  // 1. Baca & kalibrasi DHT22 (offset + EMA smoothing ringan)
  float rawTemp = dht.readTemperature();
  float rawHum  = dht.readHumidity();
  bool  dhtValid = (!isnan(rawTemp) && !isnan(rawHum) &&
                    rawTemp >= -40.0f && rawTemp <= 80.0f &&
                    rawHum >= 0.0f && rawHum <= 100.0f);

  if (dhtValid) {
    float calTemp = rawTemp + TEMP_OFFSET;
    float calHum  = constrain(rawHum + HUM_OFFSET, 0.0f, 100.0f);
    if (!hasFirstDht) {
      lastTempC    = calTemp;
      lastHumidity = calHum;
      hasFirstDht  = true;
    } else {
      lastTempC    = 0.6f * calTemp + 0.4f * lastTempC;
      lastHumidity = 0.6f * calHum  + 0.4f * lastHumidity;
    }
  } else {
    Serial.println("[DHT22] Gagal membaca sensor! Kipas OFF (aman).");
  }

  // 2. Siklus MQ: Warm-up (20s -> 0) -> Kalibrasi baseline (5s -> 0) -> Baca terkalibrasi
  bool warmingUp   = (now < MQ_WARMUP_MS);
  bool calibrating = (!warmingUp && !gasCalibrated);
  int  remainSec   = 0;
  int  gasValue    = 0;

  if (warmingUp) {
    remainSec = (int)((MQ_WARMUP_MS - now + 999) / 1000);
  } else if (calibrating) {
    int rawGas = readGasSmoothed();
    gasCalibSum += rawGas;
    gasCalibCount++;
    unsigned long calibEnd = MQ_WARMUP_MS + MQ_CALIB_MS;
    if (now >= calibEnd) {
      gasBaseline   = (int)(gasCalibSum / max(1, gasCalibCount));
      gasCalibrated = true;
      gasValue      = GAS_CLEAN_REF;
      Serial.printf("[MQ CALIB] Selesai! Baseline udara bersih = %d (Ref -> %d)\n",
                    gasBaseline, GAS_CLEAN_REF);
    } else {
      remainSec = (int)((calibEnd - now + 999) / 1000);
    }
  } else {
    int rawGas = readGasSmoothed();
    gasValue = constrain(rawGas - gasBaseline + GAS_CLEAN_REF, 0, 4095);
  }

  lastGasValue = gasValue;
  bool gasDanger = (gasCalibrated && gasValue >= thresholdGas);

  digitalWrite(BUZZER_PIN, gasDanger ? BUZZER_ON : BUZZER_OFF);

  if (!manualMode) updateAutoFan(lastTempC, lastHumidity, gasDanger, dhtValid);
  else             setFanPin(fanStateManual);

  bool fanOnNow = manualMode ? fanStateManual : autoFanState;

  Serial.printf("S:%.1fC H:%.1f%% G:%d%s | Mode:%s Fan:%s\n",
                lastTempC, lastHumidity, gasValue,
                warmingUp ? " (Warmup)" : (calibrating ? " (Calib)" : ""),
                manualMode ? "MAN" : "AUTO",
                fanOnNow ? "ON" : "OFF");

  updateLCD(warmingUp, calibrating, remainSec, gasDanger, dhtValid, fanOnNow);
  publishSensorData(lastTempC, lastHumidity, gasValue, fanOnNow, gasDanger);
}
