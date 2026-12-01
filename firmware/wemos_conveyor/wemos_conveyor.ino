/*
  ===================================================================================
  TobaccoGuard IoT - Firmware Conveyor & Leaf Sorter (Wemos D1 Mini / ESP8266) - HTTP
  ===================================================================================
  Konfigurasi:
  - WiFi SSID        : MUTIARA
  - WiFi Password    : M4m4p4p4
  - Server Flask     : http://192.168.18.7:5000/api/conveyor/latest
  - IR Sensor Pin    : D7 (GPIO 13)
  - Stepper Step Pin : D5 (GPIO 14)
  - Stepper Dir Pin  : D6 (GPIO 12)
  - Servo 1 (Binder) : D1 (GPIO 5)
  - Servo 2 (Filler) : D2 (GPIO 4)
  ===================================================================================
*/

#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <ArduinoJson.h>
#include <Servo.h>

Servo servoBinder;
Servo servoFiller;

// --- KONFIGURASI JARINGAN & SERVER FLASK ---
const char* WIFI_SSID     = "NIKI";
const char* WIFI_PASSWORD = "friend110";
const char* SERVER_URL    = "http://172.28.81.119:5000/api/conveyor/latest";

// --- KONFIGURASI PIN HARDWARE ---
const int irPin       = D7;
const int servo1Pin   = D1; // Servo 1 -> BINDER (MG996R)
const int servo2Pin   = D2; // Servo 2 -> FILLER (MG90S)
const int stepPin     = D5;
const int dirPin      = D6;

// Posisi sudut masing-masing servo (0 -> 180 -> 0)
const int BINDER_DIAM   = 0;    // Posisi awal servo binder
const int BINDER_DORONG = 180;  // Posisi dorong servo binder
const int FILLER_DIAM   = 0;    // Posisi awal servo filler
const int FILLER_DORONG = 180;  // Posisi dorong servo filler

// Helper servo binder: berlawanan arah jarum jam (0=500us -> 180=~1833us)
void writeServoBinder270(int sudut) {
  int sudutAman = constrain(sudut, 0, 270);
  int pulsaUs = map(sudutAman, 0, 270, 500, 2500);
  servoBinder.writeMicroseconds(pulsaUs);
}

// Helper servo filler: searah jarum jam (0=2500us -> 180=~1167us)
void writeServoFiller270(int sudut) {
  int sudutAman = constrain(sudut, 0, 270);
  int pulsaUs = map(sudutAman, 0, 270, 2500, 500);
  servoFiller.writeMicroseconds(pulsaUs);
}

// Kecepatan putaran konveyor (microsecond per pulse)
const int kecepatanKonveyor = 50;

// Memori Sensor IR
int statusSensorSebelumnya = HIGH;

// Variabel Penghitung Waktu
unsigned long timerMulai = 0;
unsigned long leafCounter = 0;

// Status mesin konveyor
int statusMesin = 0;

// Variabel hasil klasifikasi yang sedang diproses (default aman: wrapper / diam)
String kategoriSaatIni = "wrapper";
float confidenceSaatIni = 0.0;

// Prototipe fungsi
void connectToWiFi();
void classifyAndSendLeaf();

void setup() {
  Serial.begin(115200); // Pastikan Serial Monitor disetel ke 115200 baud
  delay(100);
  Serial.println("\n[TobaccoGuard] Sistem Conveyor Aktif! (115200 baud)");

  pinMode(irPin, INPUT);
  pinMode(stepPin, OUTPUT);
  pinMode(dirPin, OUTPUT);

  digitalWrite(dirPin, LOW);

  servoBinder.attach(servo1Pin, 500, 2500);
  servoFiller.attach(servo2Pin, 500, 2500);
  writeServoBinder270(BINDER_DIAM);
  writeServoFiller270(FILLER_DIAM);

  // Hubungkan ke WiFi
  connectToWiFi();
}

void loop() {
  // Pastikan WiFi tetap terhubung tanpa memblokir pergerakan motor
  if (WiFi.status() != WL_CONNECTED && millis() % 10000 < 50) {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }

  int statusSensorSekarang = digitalRead(irPin);

  // ==============================================================
  // 1. DETEKSI DAUN BARU MASUK
  // ==============================================================
  if (statusMesin == 0 && statusSensorSekarang == LOW && statusSensorSebelumnya == HIGH) {
    statusSensorSebelumnya = LOW; // Kunci sensor
    statusMesin = 1;              // Konveyor BERHENTI (Tunggu pemindaian)
    timerMulai = millis();        // Mulai stopwatch
    leafCounter++;

    Serial.printf("\n[CONVEYOR] Daun #%lu terdeteksi! Konveyor BERHENTI untuk pemindaian...\n", leafCounter);
  }

  // ==============================================================
  // 2. RESET SENSOR (Membuka Kunci saat kosong dan mesin normal)
  // ==============================================================
  if (statusMesin == 0 && statusSensorSekarang == HIGH) {
    statusSensorSebelumnya = HIGH;
  }

  // ==============================================================
  // 3. LOGIKA URUTAN MESIN (STATE MACHINE)
  // ==============================================================

  // FASE 1: Konveyor BERHENTI (6 Detik) - beri waktu webcam scan + AI inference + simpan DB
  // Timeline: 0-800ms (kamera stabil) -> 800-1800ms (web scan+inference) -> 6000ms (Wemos baca /latest)
  if (statusMesin == 1) {
    if (millis() - timerMulai >= 6000) {
      classifyAndSendLeaf();              // Ambil hasil deteksi webcam terbaru dari Flask
      timerMulai = millis();

      if (kategoriSaatIni == "binder") {
        // Binder: servo bergerak ke 180 duluan sebelum konveyor jalan
        writeServoBinder270(BINDER_DORONG);
        statusMesin = 2;
        Serial.println("[SERVO] Binder terdeteksi -> Servo 1 (D1) ke 180 duluan, konveyor tunggu 1000ms...");
      } else if (kategoriSaatIni == "filler") {
        // Filler: servo bergerak ke 180 duluan sebelum konveyor jalan (sama seperti binder)
        writeServoFiller270(FILLER_DORONG);
        statusMesin = 2;
        Serial.println("[SERVO] Filler terdeteksi -> Servo 2 (D2) ke 180 duluan, konveyor tunggu 1500ms...");
      } else {
        // Wrapper / unknown: kedua servo diam, konveyor langsung lanjut
        statusMesin = 2;
        Serial.println("[SERVO] Wrapper -> Lolos (Kedua servo diam).");
      }
    }
  }

  // FASE 2: Konveyor BERHENTI menunggu servo siap
  // - Binder: 1000ms (1 detik)
  // - Filler: 1500ms (1,5 detik)
  // - Wrapper: 100ms (transisi singkat agar tidak tersendat)
  else if (statusMesin == 2) {
    unsigned long durasiFase2;
    if (kategoriSaatIni == "binder") {
      durasiFase2 = 1000UL;
    } else if (kategoriSaatIni == "filler") {
      durasiFase2 = 1500UL;
    } else {
      durasiFase2 = 100UL;  // Wrapper: transisi singkat lalu langsung jalan normal
    }

    if (millis() - timerMulai >= durasiFase2) {
      timerMulai = millis();

      if (kategoriSaatIni == "binder") {
        statusMesin = 3;
        Serial.println("[CONVEYOR] Servo Binder sudah di 180 -> Konveyor JALAN membawa daun ke palang.");
      } else if (kategoriSaatIni == "filler") {
        statusMesin = 3;
        Serial.println("[CONVEYOR] Servo Filler sudah di 180 -> Konveyor JALAN membawa daun ke palang.");
      } else {
        // Wrapper: masuk ke Fase 4 (cooldown 500ms, konveyor JALAN)
        // agar daun wrapper sempat melewati sensor IR sebelum sensor aktif kembali
        statusMesin = 4;
        Serial.println("[CONVEYOR] Wrapper lolos -> Cooldown 500ms agar daun lewati sensor IR.");
      }
    }
  }

  // FASE 3: Tahan Posisi 180 (Konveyor JALAN) lalu Kembali ke 0
  // Binder ditahan 2000ms, Filler ditahan 1000ms
  else if (statusMesin == 3) {
    unsigned long durasiTahan = (kategoriSaatIni == "binder") ? 2000UL : 4000UL;
    if (millis() - timerMulai >= durasiTahan) {
      statusMesin = 4;
      if (kategoriSaatIni == "binder") {
        writeServoBinder270(BINDER_DIAM);
      } else if (kategoriSaatIni == "filler") {
        writeServoFiller270(FILLER_DIAM);
      }
      timerMulai = millis();
      Serial.println("[SERVO] Servo kembali ke 0.");
    }
  }

  // FASE 4: Cooldown (Konveyor TETAP JALAN, sensor IR tidak dicek)
  // Wrapper: 2000ms agar daun sempat melewati sensor IR
  // Binder/Filler: 500ms (servo kembali ke posisi diam)
  else if (statusMesin == 4) {
    unsigned long cooldown = (kategoriSaatIni != "binder" && kategoriSaatIni != "filler") ? 2000UL : 500UL;
    if (millis() - timerMulai >= cooldown) {
      statusMesin = 0;                    // Kembali ke mode normal
      Serial.println("[CONVEYOR] Siklus selesai. Siap menerima daun berikutnya.\n");
    }
  }

  // ==============================================================
  // 4. PENGGERAK KONVEYOR (STEPPER MOTOR)
  // Konveyor BERHENTI di status 1 dan status 2 (servo gerak duluan).
  // Sisanya JALAN TERUS.
  // ==============================================================
  bool konveyorJalan = (statusMesin == 0) ||
                       (statusMesin == 3) ||
                       (statusMesin == 4);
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
// 5. AMBIL HASIL KLASIFIKASI WEBCAM TERBARU DARI FLASK (GET)
// ==============================================================
void classifyAndSendLeaf() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[WARN] WiFi belum terkoneksi, gagal mengambil hasil dari Flask.");
    return;
  }

  WiFiClient client;
  HTTPClient http;
  if (http.begin(client, SERVER_URL)) {
    int httpCode = http.GET();
    if (httpCode == HTTP_CODE_OK) {
      String payload = http.getString();
      StaticJsonDocument<2048> doc;
      DeserializationError err = deserializeJson(doc, payload);

      // Pastikan parsing JSON berhasil dan field ada
      if (err) {
        Serial.printf("[HTTP] Gagal parsing JSON (%s). Payload: %s\n", err.c_str(), payload.c_str());
      } else if (doc["data"].containsKey("hasil_klasifikasi")) {
        kategoriSaatIni = doc["data"]["hasil_klasifikasi"].as<String>();
        kategoriSaatIni.toLowerCase();
        // confidence_score optional, gunakan 0.0 bila tidak ada
        confidenceSaatIni = doc["data"].containsKey("confidence_score")
                              ? doc["data"]["confidence_score"].as<float>()
                              : 0.0f;
        Serial.printf("[HTTP] Hasil Webcam dari Flask: %s (%.1f%%)\n",
                      kategoriSaatIni.c_str(), confidenceSaatIni * 100.0);
      } else {
        Serial.println("[HTTP] Data klasifikasi belum tersedia di Flask.");
      }
    } else {
      Serial.printf("[HTTP] Gagal GET dari Flask (%d): %s\n",
                    httpCode, http.errorToString(httpCode).c_str());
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
    Serial.printf("[HTTP] Target Server: %s\n", SERVER_URL);
  } else {
    Serial.println("\n[WiFi] Koneksi gagal! Periksa nama/password WiFi.");
  }
}
