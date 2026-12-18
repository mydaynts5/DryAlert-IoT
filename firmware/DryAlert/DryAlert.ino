#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include <time.h>
#include "secrets.h"

// KONFIGURASI PIN
#define PIN_SERVO   13
#define PIN_BUZZER  19
#define PIN_RAIN    34
#define BUZZER_ON   HIGH
#define BUZZER_OFF  LOW
#define SUDUT_BUKA   90
#define SUDUT_TUTUP  0

// PARAMETER EDGE & KALIBRASI
#define DEVICE_ID         "ESP32-01"
#define LOCATION_NAME     "area-jemuran"
#define MA_WINDOW         8       // Jumlah sampel Moving Average
#define AMB_HUJAN         3400    // Ambang bawah deteksi hujan dan gerimis kontinu
#define AMB_KERING_ATAS   3750    // Batas kering atas pada zona histeresis
#define DURASI_VERIFIKASI 3000    // Durasi basah kontinu 3 detik untuk verifikasi hujan
#define MAX_BUZZER_MS     5000    // Batas durasi nyala buzzer maksimal 5 detik (Calm Technology)
#define HEARTBEAT_MS      15000   // Interval pengiriman heartbeat saat kondisi kering (15 detik)
#define RING_BUFFER_SIZE  20      // Kapasitas antrean data offline di RAM

// VARIABEL GLOBAL
Servo jemuranServo;

// Moving Average
int maSamples[MA_WINDOW];
int maIndex = 0;
long maSum = 0;
bool maFilled = true;

// State Sistem
String currentStatus = "KERING";     // KERING | LEMBAP | HUJAN
String lastSentStatus = "";
String servoState = "TERBUKA";       // TERBUKA | TERTARIK
String buzzerState = "OFF";          // ON | OFF
String qualityStatus = "good";       // good | invalid
unsigned long seqCounter = 0;

// Timer & Histeresis
unsigned long wetStartTime = 0;
bool isCountingWet = false;
unsigned long buzzerStartTime = 0;
bool buzzerActive = false;
bool alarmTriggeredForRain = false;

unsigned long lastSampleMs = 0;
unsigned long lastHeartbeatMs = 0;
unsigned long lastOverrideCheckMs = 0;

// Override dari Cloud
bool overrideActive = false;
String overrideCommand = "OPEN";     // OPEN | CLOSE

// Firebase Auth Token
String idToken = "";
unsigned long tokenAcquiredMs = 0;

// STRUKTUR RING BUFFER (STORE-AND-FORWARD)
struct EventRecord {
  int rain_adc;
  String status;
  String servo_state;
  String buzzer_state;
  String quality;
  unsigned long sequence;
  String timestamp;
};

EventRecord ringBuffer[RING_BUFFER_SIZE];
int rbHead = 0;
int rbTail = 0;
int rbCount = 0;

void pushRingBuffer(int adc, String st, String sv, String bz, String ql, unsigned long seq, String ts) {
  ringBuffer[rbHead] = {adc, st, sv, bz, ql, seq, ts};
  rbHead = (rbHead + 1) % RING_BUFFER_SIZE;
  if (rbCount < RING_BUFFER_SIZE) {
    rbCount++;
  } else {
    // Menimpa data paling lama ketika buffer penuh
    rbTail = (rbTail + 1) % RING_BUFFER_SIZE;
  }
  Serial.printf("[STORE] Kejadian disimpan ke Ring Buffer RAM. Total antrean: %d\n", rbCount);
}

// WAKTU ISO 8601 (NTP)
String getISOTimestamp() {
  struct tm timeinfo;
  if (getLocalTime(&timeinfo, 50)) {
    char buf[30];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d+07:00",
             timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
             timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
    return String(buf);
  }
  return "1970-01-01T00:00:00+07:00"; // Nilai fallback ketika waktu NTP belum tersinkronisasi
}

// FILTER MOVING AVERAGE & VALIDASI
int readFilteredADC() {
  int raw = analogRead(PIN_RAIN);
  if (raw < 0 || raw > 4095) {
    qualityStatus = "invalid";
    return -1;
  }
  qualityStatus = "good";

  maSum -= maSamples[maIndex];
  maSamples[maIndex] = raw;
  maSum += raw;
  maIndex = (maIndex + 1) % MA_WINDOW;

  return (int)(maSum / MA_WINDOW);
}

// KONTROL AKTUATOR LOKAL
void setServoPosition(bool tarik) {
  String targetState = tarik ? "TERTARIK" : "TERBUKA";
  if (servoState != targetState) {
    jemuranServo.write(tarik ? SUDUT_TUTUP : SUDUT_BUKA);
    servoState = targetState;
    Serial.println("[AKTUATOR] Servo -> " + servoState);
  }
}

void triggerCalmBuzzer() {
  digitalWrite(PIN_BUZZER, BUZZER_ON);
  buzzerActive = true;
  buzzerState = "ON";
  buzzerStartTime = millis();
  Serial.println("[AKTUATOR] Buzzer ON (Maks 5 detik - Calm Tech)");
}

void updateCalmBuzzer() {
  if (buzzerActive && (millis() - buzzerStartTime >= MAX_BUZZER_MS)) {
    digitalWrite(PIN_BUZZER, BUZZER_OFF);
    buzzerActive = false;
    buzzerState = "OFF";
    Serial.println("[AKTUATOR] Buzzer OFF otomatis (batas 5 detik tercapai)");
  }
}

// FIREBASE HTTPS REST API
bool signInFirebase() {
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClientSecure client;
  client.setInsecure(); // Enkripsi TLS aktif
  HTTPClient http;

  String url = "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=" + String(FIREBASE_API_KEY);
  if (!http.begin(client, url)) return false;

  http.addHeader("Content-Type", "application/json");
  JsonDocument reqDoc;
  reqDoc["email"] = FIREBASE_USER;
  reqDoc["password"] = FIREBASE_PASS;
  reqDoc["returnSecureToken"] = true;

  String body;
  serializeJson(reqDoc, body);
  int code = http.POST(body);

  if (code == 200) {
    String resp = http.getString();
    JsonDocument resDoc;
    if (deserializeJson(resDoc, resp) == DeserializationError::Ok) {
      idToken = resDoc["idToken"].as<String>();
      tokenAcquiredMs = millis();
      http.end();
      Serial.println("[AUTH] Login Firebase sukses!");
      return true;
    }
  } else {
    Serial.printf("[AUTH] Gagal login Firebase, HTTP code: %d\n", code);
  }
  http.end();
  return false;
}

bool ensureFirebaseAuth() {
  if (WiFi.status() != WL_CONNECTED) return false;
  // Pembaruan token setiap 45 menit (masa berlaku 60 menit)
  if (idToken == "" || (millis() - tokenAcquiredMs > 2700000UL)) {
    return signInFirebase();
  }
  return true;
}

String buildJSONPayload(int adc, String st, String sv, String bz, String ql, unsigned long seq, bool buffered, String ts) {
  JsonDocument doc;
  doc["device_id"]    = DEVICE_ID;
  doc["location"]     = LOCATION_NAME;
  doc["rain_adc"]     = adc;
  doc["status"]       = st;
  doc["servo_state"]  = sv;
  doc["buzzer_state"] = bz;
  doc["quality"]      = ql;
  doc["sequence"]     = seq;
  doc["buffered"]     = buffered;
  doc["timestamp"]    = ts;
  String out;
  serializeJson(doc, out);
  return out;
}

bool sendFirebaseRequest(String method, String path, String jsonBody) {
  if (!ensureFirebaseAuth()) return false;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;

  String url = String(FIREBASE_DB_URL) + path + "?auth=" + idToken;
  if (!http.begin(client, url)) return false;

  http.addHeader("Content-Type", "application/json");
  int code = -1;
  if (method == "PUT")       code = http.PUT(jsonBody);
  else if (method == "POST") code = http.POST(jsonBody);

  if (code == 401) { // Reset token saat kedaluwarsa untuk autentikasi ulang
    idToken = "";
  }
  http.end();
  return (code >= 200 && code < 300);
}

void fetchOverrideFromFirebase() {
  if (!ensureFirebaseAuth()) return;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;

  String url = String(FIREBASE_DB_URL) + "/dryalert/override.json?auth=" + idToken;
  if (!http.begin(client, url)) return;

  int code = http.GET();
  if (code == 200) {
    String resp = http.getString();
    if (resp != "null" && resp.length() > 2) {
      JsonDocument doc;
      if (deserializeJson(doc, resp) == DeserializationError::Ok) {
        overrideActive = doc["active"] | false;
        overrideCommand = doc["command"] | "OPEN";
      }
    }
  }
  http.end();
}

void flushRingBuffer() {
  while (rbCount > 0 && WiFi.status() == WL_CONNECTED) {
    EventRecord rec = ringBuffer[rbTail];
    String payload = buildJSONPayload(rec.rain_adc, rec.status, rec.servo_state,
                                      rec.buzzer_state, rec.quality, rec.sequence, true, rec.timestamp);
    Serial.printf("[FORWARD] Mengirim ulang seq #%lu dari Ring Buffer...\n", rec.sequence);
    if (sendFirebaseRequest("POST", "/dryalert/history.json", payload)) {
      rbTail = (rbTail + 1) % RING_BUFFER_SIZE;
      rbCount--;
    } else {
      break; // Keluar dari loop jika koneksi masih bermasalah
    }
  }
}

// SETUP
void setup() {
  Serial.begin(115200);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, BUZZER_OFF);

  jemuranServo.setPeriodHertz(50);
  jemuranServo.attach(PIN_SERVO, 500, 2400);
  jemuranServo.write(SUDUT_BUKA);

  // Inisialisasi awal array Moving Average
  int initADC = analogRead(PIN_RAIN);
  for (int i = 0; i < MA_WINDOW; i++) {
    maSamples[i] = initADC;
    maSum += initADC;
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Menghubungkan Wi-Fi");
  unsigned long wifiWait = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiWait < 8000) {
    delay(300);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("Wi-Fi Terhubung! IP: " + WiFi.localIP().toString());
    configTime(7 * 3600, 0, "pool.ntp.org", "time.nist.gov");
    signInFirebase();
  } else {
    Serial.println("Wi-Fi belum terhubung -> Berjalan dalam Mode Edge Lokal.");
  }
}

// LOOP UTAMA
void loop() {
  updateCalmBuzzer();

  // Adaptasi interval sampling: 300 ms saat basah/verifikasi, 2000 ms saat kering
  unsigned long sampleInterval = (currentStatus == "KERING") ? 2000 : 300;
  // Pembacaan cepat selama tahap perhitungan verifikasi
  if (isCountingWet) sampleInterval = 300;

  if (millis() - lastSampleMs >= sampleInterval) {
    lastSampleMs = millis();

    int filteredADC = readFilteredADC();
    if (qualityStatus == "invalid") {
      Serial.println("[VALIDASI] Nilai ADC di luar rentang 12-bit!");
      return;
    }

    // LOGIKA CONTEXT AWARENESS & HISTERESIS
    if (filteredADC < AMB_HUJAN) {
      if (!isCountingWet) {
        isCountingWet = true;
        wetStartTime = millis();
      }
      if (millis() - wetStartTime >= DURASI_VERIFIKASI) {
        currentStatus = "HUJAN";
      } else if (currentStatus != "HUJAN") {
        currentStatus = "LEMBAP"; // Kondisi gerimis atau durasi basah di bawah 3 detik
      }
    } else if (filteredADC <= AMB_KERING_ATAS) {
      // Zona histeresis untuk menahan transisi membuka sebelum benar-benar kering
      isCountingWet = false;
      if (currentStatus == "KERING") {
        currentStatus = "LEMBAP";
      }
    } else {
      // Nilai sensor di atas ambang kering atas
      isCountingWet = false;
      currentStatus = "KERING";
      alarmTriggeredForRain = false;
    }

    // KEPUTUSAN AKTUATOR LOKAL (AUTONOMY + OVERRIDE)
    if (overrideActive) {
      setServoPosition(overrideCommand == "CLOSE");
      if (overrideCommand == "OPEN" && buzzerActive) {
        digitalWrite(PIN_BUZZER, BUZZER_OFF);
        buzzerActive = false;
        buzzerState = "OFF";
      }
    } else {
      if (currentStatus == "HUJAN") {
        setServoPosition(true); // Menarik jemuran ke posisi teduh
        if (!alarmTriggeredForRain) {
          triggerCalmBuzzer();
          alarmTriggeredForRain = true;
        }
      } else if (currentStatus == "KERING") {
        setServoPosition(false); // Membuka jemuran kembali
      }
      // Pada status LEMBAP, buzzer tetap mati dan servo tidak bergerak (Calm Technology)
    }

    Serial.printf("ADC_Filter: %d | Status: %s | Servo: %s | Override: %s\n",
                  filteredADC, currentStatus.c_str(), servoState.c_str(), overrideActive ? "ON" : "OFF");

    // PENGIRIMAN KE CLOUD / STORE-AND-FORWARD
    bool statusChanged = (currentStatus != lastSentStatus);
    bool heartbeatDue  = (millis() - lastHeartbeatMs >= HEARTBEAT_MS);

    if (statusChanged || heartbeatDue) {
      seqCounter++;
      String ts = getISOTimestamp();
      String jsonNow = buildJSONPayload(filteredADC, currentStatus, servoState,
                                        buzzerState, qualityStatus, seqCounter, false, ts);

      if (WiFi.status() == WL_CONNECTED) {
        // Sinkronisasi antrean data dari Ring Buffer saat koneksi kembali
        flushRingBuffer();

        bool okCurrent = sendFirebaseRequest("PUT", "/dryalert/current.json", jsonNow);
        bool okHistory = true;
        if (statusChanged) {
          okHistory = sendFirebaseRequest("POST", "/dryalert/history.json", jsonNow);
        }

        if (okCurrent && okHistory) {
          lastSentStatus = currentStatus;
          lastHeartbeatMs = millis();
        } else if (statusChanged) {
          pushRingBuffer(filteredADC, currentStatus, servoState, buzzerState, qualityStatus, seqCounter, ts);
          lastSentStatus = currentStatus;
        }
      } else {
        // Penyimpanan perubahan status ke Ring Buffer RAM saat offline
        if (statusChanged) {
          pushRingBuffer(filteredADC, currentStatus, servoState, buzzerState, qualityStatus, seqCounter, ts);
          lastSentStatus = currentStatus;
        }
      }
    }
  }

  // Pengecekan perintah override dari Web Dashboard setiap 2 detik
  if (WiFi.status() == WL_CONNECTED && (millis() - lastOverrideCheckMs >= 2000)) {
    lastOverrideCheckMs = millis();
    fetchOverrideFromFirebase();
  }
}