/*
  ===================================================================================
  TobaccoGuard IoT - Firmware Conveyor & Leaf Sorter (Wemos D1 Mini / ESP8266)
  Komunikasi Utama: MQTT (broker.hivemq.com:1883) + HTTP GET Fallback
  ===================================================================================
  Konfigurasi:
  - WiFi SSID        : MUTIARA
  - WiFi Password    : M4m4p4p4
  - MQTT Broker      : broker.hivemq.com (Port 1883)
  - MQTT Sub Topic   : tobaccoguard/conveyor/result (hasil AI dari Flask)
  - MQTT Pub Topic   : tobaccoguard/conveyor/status (status siklus konveyor)
  - HTTP Fallback    : http://192.168.18.6:5000/api/conveyor/latest
  - IR Sensor Pin    : D7 (GPIO 13)
  - Stepper Step Pin : D5 (GPIO 14)
  - Stepper Dir Pin  : D6 (GPIO 12)
  - Servo 1 (Binder) : D1 (GPIO 5)
  - Servo 2 (Filler) : D2 (GPIO 4)
  ===================================================================================
*/

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Servo.h>

Servo servoBinder;
Servo servoFiller;
WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);

// --- KONFIGURASI JARINGAN, MQTT & SERVER FLASK ---
const char* WIFI_SSID             = "MUTIARA";
const char* WIFI_PASSWORD         = "M4m4p4p4";
const char* MQTT_BROKER           = "broker.hivemq.com";
const int   MQTT_PORT             = 1883;
const char* TOPIC_CONVEYOR_RESULT = "tobaccoguard/conveyor/result";
const char* TOPIC_CONVEYOR_STATUS = "tobaccoguard/conveyor/status";
const char* SERVER_URL            = "http://192.168.18.6:5000/api/conveyor/latest";

// --- KONFIGURASI PIN HARDWARE ---
const int irPin     = D7;
const int servo1Pin = D1; // Servo 1 -> BINDER (MG996R)
const int servo2Pin = D2; // Servo 2 -> FILLER (MG90S)
const int stepPin   = D5;
const int dirPin    = D6;

const int BINDER_DIAM   = 0;
const int BINDER_DORONG = 180;
const int FILLER_DIAM   = 0;
const int FILLER_DORONG = 180;

void writeServoBinder270(int sudut) {
  int sudutAman = constrain(sudut, 0, 270);
  int pulsaUs = map(sudutAman, 0, 270, 500, 2500);
  servoBinder.writeMicroseconds(pulsaUs);
}

void writeServoFiller270(int sudut) {
  int sudutAman = constrain(sudut, 0, 270);
  int pulsaUs = map(sudutAman, 0, 270, 2500, 500);
  servoFiller.writeMicroseconds(pulsaUs);
}

const int kecepatanKonveyor = 50;
int statusSensorSebelumnya  = HIGH;
unsigned long timerMulai    = 0;
unsigned long leafCounter   = 0;
int statusMesin             = 0;

String kategoriSaatIni   = "wrapper";
float  confidenceSaatIni = 0.0;
long   lastProcessedId   = -1;

// Buffer hasil real-time dari MQTT
volatile bool hasMqttResult = false;
long   pendingMqttId        = -1;
String pendingMqttKategori  = "wrapper";
float  pendingMqttConf      = 0.0;

unsigned long lastHttpPollMillis    = 0;
unsigned long lastMqttAttemptMillis = 0;

void connectToWiFi();
void ensureMQTTConnected();
void mqttCallback(char* topic, byte* payload, unsigned int length);
void publishConveyorStatus(const char* eventName);
bool fetchLatestHttpFallback();
void syncInitialLeafId();

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println("\n[TobaccoGuard] Sistem Conveyor MQTT + HTTP Aktif! (115200 baud)");

  pinMode(irPin, INPUT);
  pinMode(stepPin, OUTPUT);
  pinMode(dirPin, OUTPUT);
  digitalWrite(dirPin, LOW);

  servoBinder.attach(servo1Pin, 500, 2500);
  servoFiller.attach(servo2Pin, 500, 2500);
  writeServoBinder270(BINDER_DIAM);
  writeServoFiller270(FILLER_DIAM);

  connectToWiFi();
  mqttClient.setServer(MQTT_BROKER, MQTT_PORT);
  mqttClient.setBufferSize(512);
  mqttClient.setCallback(mqttCallback);
  ensureMQTTConnected();
}

void loop() {
  if (WiFi.status() != WL_CONNECTED && millis() % 10000 < 50) {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }

  // Jalankan loop MQTT (non-blocking) tanpa mengganggu pulsa stepper
  if (mqttClient.connected()) {
    mqttClient.loop();
  }

  int statusSensorSekarang = digitalRead(irPin);

  // ==============================================================
  // 1. DETEKSI DAUN BARU MASUK
  // ==============================================================
  if (statusMesin == 0 && statusSensorSekarang == LOW && statusSensorSebelumnya == HIGH) {
    statusSensorSebelumnya = LOW;
    statusMesin = 1;
    timerMulai = millis();
    lastHttpPollMillis = 0;
    kategoriSaatIni = "wrapper";
    leafCounter++;

    Serial.printf("\n[CONVEYOR] Daun #%lu terdeteksi! Konveyor BERHENTI untuk pemindaian...\n", leafCounter);
    publishConveyorStatus("leaf_detected");
  }

  // ==============================================================
  // 2. RESET SENSOR
  // ==============================================================
  if (statusMesin == 0 && statusSensorSekarang == HIGH) {
    statusSensorSebelumnya = HIGH;
  }

  // ==============================================================
  // 3. STATE MACHINE KONVEYOR
  // ==============================================================

  // FASE 1: Konveyor BERHENTI - tunggu hasil dari MQTT (utama) atau HTTP fallback (maks 6.5s)
  if (statusMesin == 1) {
    // Reconnect MQTT hanya saat konveyor berhenti agar stepper tidak tersendat
    if (!mqttClient.connected()) {
      ensureMQTTConnected();
    }

    unsigned long elapsed = millis() - timerMulai;
    bool gotNewResult = false;

    // Setelah 1.2 detik (beri waktu kamera stabil & capture), cek hasil MQTT
    if (elapsed >= 1200 && hasMqttResult && pendingMqttId > 0 && pendingMqttId != lastProcessedId) {
      lastProcessedId   = pendingMqttId;
      kategoriSaatIni   = pendingMqttKategori;
      confidenceSaatIni = pendingMqttConf;
      hasMqttResult     = false;
      gotNewResult      = true;
      Serial.printf("[MQTT] Hasil BARU #%ld: %s (%.1f%%)\n",
                    lastProcessedId, kategoriSaatIni.c_str(), confidenceSaatIni * 100.0);
    }

    // Fallback HTTP GET jika lewat 2.2 detik belum ada paket MQTT masuk
    if (!gotNewResult && elapsed >= 2200 && (lastHttpPollMillis == 0 || millis() - lastHttpPollMillis >= 500)) {
      lastHttpPollMillis = millis();
      gotNewResult = fetchLatestHttpFallback();
    }

    if (gotNewResult || elapsed >= 6500) {
      if (!gotNewResult) {
        kategoriSaatIni = "wrapper";
        Serial.println("[CONVEYOR] Timeout menunggu hasil baru -> Default aman: wrapper");
      }
      timerMulai = millis();

      if (kategoriSaatIni == "binder") {
        writeServoBinder270(BINDER_DORONG);
        statusMesin = 2;
        Serial.println("[SERVO] Binder terdeteksi -> Servo 1 (D1) ke 180 duluan, konveyor tunggu 1000ms...");
      } else if (kategoriSaatIni == "filler") {
        writeServoFiller270(FILLER_DORONG);
        statusMesin = 2;
        Serial.println("[SERVO] Filler terdeteksi -> Servo 2 (D2) ke 180 duluan, konveyor tunggu 1500ms...");
      } else {
        statusMesin = 2;
        Serial.println("[SERVO] Wrapper -> Lolos (Kedua servo diam).");
      }
    }
  }

  // FASE 2: Konveyor BERHENTI menunggu servo siap
  else if (statusMesin == 2) {
    unsigned long durasiFase2 = 100UL;
    if (kategoriSaatIni == "binder")      durasiFase2 = 1000UL;
    else if (kategoriSaatIni == "filler") durasiFase2 = 1500UL;

    if (millis() - timerMulai >= durasiFase2) {
      timerMulai = millis();
      if (kategoriSaatIni == "binder" || kategoriSaatIni == "filler") {
        statusMesin = 3;
        Serial.printf("[CONVEYOR] Servo %s siap -> Konveyor JALAN membawa daun.\n", kategoriSaatIni.c_str());
      } else {
        statusMesin = 4;
        Serial.println("[CONVEYOR] Wrapper lolos -> Cooldown 2000ms agar daun lewati sensor IR.");
      }
    }
  }

  // FASE 3: Tahan posisi 180 (Konveyor JALAN) lalu kembali ke 0
  else if (statusMesin == 3) {
    unsigned long durasiTahan = (kategoriSaatIni == "binder") ? 2000UL : 4000UL;
    if (millis() - timerMulai >= durasiTahan) {
      statusMesin = 4;
      if (kategoriSaatIni == "binder")      writeServoBinder270(BINDER_DIAM);
      else if (kategoriSaatIni == "filler") writeServoFiller270(FILLER_DIAM);
      timerMulai = millis();
      Serial.println("[SERVO] Servo kembali ke 0.");
    }
  }

  // FASE 4: Cooldown
  else if (statusMesin == 4) {
    unsigned long cooldown = (kategoriSaatIni != "binder" && kategoriSaatIni != "filler") ? 2000UL : 500UL;
    if (millis() - timerMulai >= cooldown) {
      statusMesin = 0;
      publishConveyorStatus("sorted");
      Serial.println("[CONVEYOR] Siklus selesai. Siap menerima daun berikutnya.\n");
    }
  }

  // ==============================================================
  // 4. PENGGERAK KONVEYOR (STEPPER MOTOR)
  // ==============================================================
  bool konveyorJalan = (statusMesin == 0) || (statusMesin == 3) || (statusMesin == 4);
  if (konveyorJalan) {
    for (int i = 0; i < 5; i++) {
      digitalWrite(stepPin, HIGH);
      delayMicroseconds(kecepatanKonveyor);
      digitalWrite(stepPin, LOW);
      delayMicroseconds(kecepatanKonveyor);
    }
  }
}

// ==============================================================
// 5. MQTT CALLBACK, PUBLISH STATUS & HTTP FALLBACK
// ==============================================================
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  StaticJsonDocument<512> doc;
  DeserializationError err = deserializeJson(doc, payload, length);
  if (err) {
    Serial.printf("[MQTT] JSON error: %s\n", err.c_str());
    return;
  }

  if (doc.containsKey("id") && doc.containsKey("hasil_klasifikasi")) {
    long incomingId = doc["id"].as<long>();
    if (incomingId > 0 && incomingId != lastProcessedId) {
      pendingMqttId = incomingId;
      pendingMqttKategori = doc["hasil_klasifikasi"].as<String>();
      pendingMqttKategori.toLowerCase();
      pendingMqttConf = doc.containsKey("confidence_score") ? doc["confidence_score"].as<float>() : 0.0f;
      hasMqttResult = true;
      Serial.printf("[MQTT RX] Masuk hasil #%ld: %s (%.1f%%)\n",
                    pendingMqttId, pendingMqttKategori.c_str(), pendingMqttConf * 100.0);
    }
  }
}

void ensureMQTTConnected() {
  if (WiFi.status() != WL_CONNECTED || mqttClient.connected()) return;
  unsigned long now = millis();
  if (lastMqttAttemptMillis != 0 && now - lastMqttAttemptMillis < 5000) return;
  lastMqttAttemptMillis = now;

  String clientId = "Wemos-Conveyor-" + String(ESP.getChipId(), HEX);
  if (mqttClient.connect(clientId.c_str())) {
    mqttClient.subscribe(TOPIC_CONVEYOR_RESULT, 1);
    Serial.printf("[MQTT] Terhubung! Subscribed: %s\n", TOPIC_CONVEYOR_RESULT);
  } else {
    Serial.printf("[MQTT] Gagal konek (rc=%d), HTTP fallback tetap siap.\n", mqttClient.state());
  }
}

void publishConveyorStatus(const char* eventName) {
  if (!mqttClient.connected()) return;
  char payload[160];
  snprintf(payload, sizeof(payload),
           "{\"event\":\"%s\",\"leaf\":%lu,\"kategori\":\"%s\",\"confidence\":%.2f}",
           eventName, leafCounter, kategoriSaatIni.c_str(), confidenceSaatIni);
  mqttClient.publish(TOPIC_CONVEYOR_STATUS, payload);
}

bool fetchLatestHttpFallback() {
  if (WiFi.status() != WL_CONNECTED) return false;

  bool isNew = false;
  WiFiClient client;
  HTTPClient http;
  if (http.begin(client, SERVER_URL)) {
    int httpCode = http.GET();
    if (httpCode == HTTP_CODE_OK) {
      StaticJsonDocument<2048> doc;
      if (!deserializeJson(doc, http.getString()) &&
          !doc["data"].isNull() && doc["data"].containsKey("id") && doc["data"].containsKey("hasil_klasifikasi")) {
        long currentId = doc["data"]["id"].as<long>();
        if (currentId > 0 && currentId != lastProcessedId) {
          lastProcessedId = currentId;
          kategoriSaatIni = doc["data"]["hasil_klasifikasi"].as<String>();
          kategoriSaatIni.toLowerCase();
          confidenceSaatIni = doc["data"].containsKey("confidence_score")
                                ? doc["data"]["confidence_score"].as<float>() : 0.0f;
          hasMqttResult = false;
          Serial.printf("[HTTP Fallback] Hasil BARU #%ld: %s (%.1f%%)\n",
                        currentId, kategoriSaatIni.c_str(), confidenceSaatIni * 100.0);
          isNew = true;
        }
      }
    }
    http.end();
  }
  return isNew;
}

void syncInitialLeafId() {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClient client;
  HTTPClient http;
  if (http.begin(client, SERVER_URL)) {
    if (http.GET() == HTTP_CODE_OK) {
      StaticJsonDocument<2048> doc;
      if (!deserializeJson(doc, http.getString()) && !doc["data"].isNull() && doc["data"].containsKey("id")) {
        lastProcessedId = doc["data"]["id"].as<long>();
        Serial.printf("[SYNC] ID awal disinkronkan: %ld\n", lastProcessedId);
      }
    }
    http.end();
  }
}

// =============================================================
// 6. KONEKSI KE JARINGAN WIFI
// =============================================================
void connectToWiFi() {
  Serial.printf("\n[WiFi] Menghubungkan ke %s", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 25) {
    delay(300);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n[WiFi] Terhubung!");
    Serial.print("[WiFi] IP Wemos: ");
    Serial.println(WiFi.localIP());
    Serial.printf("[MQTT] Broker: %s:%d\n", MQTT_BROKER, MQTT_PORT);
    Serial.printf("[HTTP Fallback] Target: %s\n", SERVER_URL);
    syncInitialLeafId();
  } else {
    Serial.println("\n[WiFi] Koneksi gagal! Periksa nama/password WiFi.");
  }
}
