/*
  Smart Medicine Case - ESP32 firmware
  Libraries (Library Manager):
    - DHT sensor library (Adafruit) + Adafruit Unified Sensor
    - ArduinoJson (v7.x, Benoit Blanchon)
    - Firebase ESP Client (Mobizt)
  Board: "ESP32 Dev Module"
*/
#include <Arduino.h>
#include <WiFi.h>
#include <time.h>
#include <DHT.h>
#include <ArduinoJson.h>
#include <Firebase_ESP_Client.h>
#include <addons/TokenHelper.h>

// ======================= EDIT THESE =======================
#define WIFI_SSID      "Ricch's"        // must be 2.4 GHz
#define WIFI_PASSWORD  "Ricchthehesmes"
#define API_KEY        "AIzaSyCeOi-2s0WrDe88Gbn_XisF19B1-1_ZB2g"
#define DATABASE_URL   "hAIzaSyCeOi-2s0WrDe88Gbn_XisF19B1-1_ZB2g"
#define DEVICE_EMAIL   "medbox@gmail.com"    // Firebase Auth user made for the ESP32
#define DEVICE_PASS    "medbox123"
const char* DEVICE_ID = "MEDCASE01";
// ==========================================================

// Pins
#define PIN_DHT        4    // DHT11 DATA
#define NUM_COMP 4                              // number of medicine compartments
const int REED_PINS[NUM_COMP] = {27, 14, 13, 32};   // reed switch i -> GND (INPUT_PULLUP)
const int LED_PINS[NUM_COMP]  = {26, 18, 19, 23};   // reminder LED i (via 220R)
#define PIN_LED_TEMP   25   // temperature-warning LED (via 220R)
#define PIN_BUZZER     33   // active buzzer

// Behaviour
const int   WINDOW_MIN        = 30;      // +/- 30 min window around schedule time
const unsigned long TEMP_EVERY_MS     = 10000;   // read DHT11 every 10 s
const unsigned long HISTORY_EVERY_MS  = 60000;   // store a reading in history every 60 s
const unsigned long SYNC_EVERY_MS     = 15000;   // re-read schedule + threshold
const int   MAX_SCHED = 16;

DHT dht(PIN_DHT, DHT11);
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;

struct Sched {
  String id, setTime, date, dos;
  int minutes = 0;
  int comp = 1;           // compartment number 1..NUM_COMP
  String doneDate = "";   // date (YYYY-MM-DD) on which this dose was already resolved
  bool reminding = false;
};
Sched sched[MAX_SCHED];
int schedCount = 0;

float tempMax = 35.0;      // overwritten by /config/suhuMax from Firebase
float lastTemp = NAN;
bool  overheat = false;
bool  lidOpen[NUM_COMP];
unsigned long lidChangedAt[NUM_COMP];

unsigned long tTemp = 0, tHist = 0, tSync = 0, tWifi = 0, tCheck = 0;

// ---------- helpers ----------
String P(const String& p) { return "/devices/" + String(DEVICE_ID) + p; }

bool fbReady() { return WiFi.status() == WL_CONNECTED && Firebase.ready(); }

bool timeValid() { return time(nullptr) > 1700000000; }

String nowStr(const char* fmt) {
  struct tm t;
  if (!getLocalTime(&t, 50)) return "";
  char buf[16];
  strftime(buf, sizeof(buf), fmt, &t);
  return String(buf);
}

void updateOutputs() {
  bool any = false;
  for (int c = 0; c < NUM_COMP; c++) {
    bool r = false;
    for (int i = 0; i < schedCount; i++) if (sched[i].comp == c + 1 && sched[i].reminding) r = true;
    digitalWrite(LED_PINS[c], r ? HIGH : LOW);     // LED shows WHICH compartment
    if (r) any = true;
  }
  digitalWrite(PIN_BUZZER, any ? HIGH : LOW);
  digitalWrite(PIN_LED_TEMP, overheat ? HIGH : LOW);
}

// ---------- Firebase writes ----------
void pushAlert(const char* type) {
  if (!fbReady()) return;
  FirebaseJson j;
  j.set("jenis_alert", type);
  j.set("timestamp", (int)time(nullptr));
  Firebase.RTDB.pushJSON(&fbdo, P("/alerts"), &j);
}

void pushDoseLog(const Sched& s, bool taken) {
  if (!fbReady()) return;
  FirebaseJson j;
  j.set("JadualID", s.id);
  j.set("dosName", s.dos);
  j.set("compartment", s.comp);
  j.set("open_time", taken ? nowStr("%H:%M") : String(""));
  j.set("date", nowStr("%Y-%m-%d"));
  j.set("rec_status", taken ? "taken" : "missed");
  Firebase.RTDB.pushJSON(&fbdo, P("/logs"), &j);
}

void resolveDose(Sched& s, bool taken) {
  s.doneDate = nowStr("%Y-%m-%d");
  s.reminding = false;
  updateOutputs();                 // silence buzzer/LED first, upload after
  pushDoseLog(s, taken);
  if (!taken) pushAlert("missed");
  Serial.printf("Dose %s (%s): %s\n", s.id.c_str(), s.dos.c_str(), taken ? "TAKEN" : "MISSED");
}

// ---------- Firebase reads ----------
void syncFromFirebase() {
  if (!fbReady()) return;

  if (Firebase.RTDB.getFloat(&fbdo, P("/config/suhuMax"))) tempMax = fbdo.to<float>();

  if (Firebase.RTDB.getJSON(&fbdo, P("/schedules"))) {
    String payload = fbdo.payload();
    JsonDocument doc;
    Sched fresh[MAX_SCHED];
    int n = 0;
    if (!deserializeJson(doc, payload) && doc.is<JsonObject>()) {
      for (JsonPair kv : doc.as<JsonObject>()) {
        if (n >= MAX_SCHED) break;
        Sched& s = fresh[n];
        s.id      = kv.key().c_str();
        s.setTime = kv.value()["set_time"] | "00:00";
        s.date    = kv.value()["date"] | "2000-01-01";
        s.dos     = kv.value()["dosName"] | "";
        s.comp    = constrain((int)(kv.value()["compartment"] | 1), 1, NUM_COMP);
        s.minutes = s.setTime.substring(0, 2).toInt() * 60 + s.setTime.substring(3, 5).toInt();
        for (int i = 0; i < schedCount; i++)       // keep state of existing schedules
          if (sched[i].id == s.id) { s.doneDate = sched[i].doneDate; s.reminding = sched[i].reminding; }
        n++;
      }
    }
    for (int i = 0; i < n; i++) sched[i] = fresh[i];
    schedCount = n;
    Serial.printf("Synced: %d schedule(s), max temp %.1f C\n", schedCount, tempMax);
  }
}

void publishStatus(bool addHistory) {
  if (!fbReady()) return;
  FirebaseJson j;
  j.set("deviceStat", "online");
  j.set("lastSeen", (int)time(nullptr));
  if (!isnan(lastTemp)) j.set("currentTemp", lastTemp);
  Firebase.RTDB.updateNode(&fbdo, P("/status"), &j);

  if (addHistory && !isnan(lastTemp)) {
    FirebaseJson h;
    h.set("curr_temp", lastTemp);
    h.set("timestamp", (int)time(nullptr));
    Firebase.RTDB.pushJSON(&fbdo, P("/readings"), &h);
  }
}

// ---------- logic ----------
// fills edge[c] = true when compartment c goes closed -> open; returns true if any did
bool pollLids(bool edge[]) {
  bool any = false;
  for (int c = 0; c < NUM_COMP; c++) {
    edge[c] = false;
    bool raw = (digitalRead(REED_PINS[c]) == HIGH);      // HIGH = magnet away = lid open
    if (raw != lidOpen[c] && millis() - lidChangedAt[c] > 50) {
      lidOpen[c] = raw;
      lidChangedAt[c] = millis();
      if (raw) { edge[c] = true; any = true; }
    }
  }
  return any;
}

void checkSchedules(bool openEdge[]) {
  struct tm t;
  if (!timeValid() || !getLocalTime(&t, 50)) return;
  String today = nowStr("%Y-%m-%d");
  int nowMin = t.tm_hour * 60 + t.tm_min;

  for (int i = 0; i < schedCount; i++) {
    Sched& s = sched[i];
    if (s.doneDate == today) continue;
    if (today < s.date) continue;                       // schedule not yet in force
    int diff = nowMin - s.minutes;
    int c = s.comp - 1;

    if (openEdge[c] && diff >= -WINDOW_MIN && diff < WINDOW_MIN) {
      resolveDose(s, true);                             // opened in window (early or on time)
      openEdge[c] = false;                              // one opening = one dose
    } else if (diff >= 0 && diff < WINDOW_MIN) {
      if (!s.reminding) { s.reminding = true; Serial.printf("Reminder: %s\n", s.dos.c_str()); }
    } else if (diff >= WINDOW_MIN && s.reminding) {
      resolveDose(s, false);                            // window ended, never opened
    }
  }
  updateOutputs();
}

void checkTemperature() {
  float t = dht.readTemperature();
  if (isnan(t)) { Serial.println("DHT11 read failed - keeping last value"); return; }
  lastTemp = t;
  if (!overheat && t > tempMax) { overheat = true; pushAlert("overheat"); }
  else if (overheat && t <= tempMax - 1.0) overheat = false;   // 1 C hysteresis
  updateOutputs();
  Serial.printf("Temp %.1f C (max %.1f) %s\n", t, tempMax, overheat ? "OVERHEAT" : "ok");
}

void setup() {
  Serial.begin(115200);
  for (int c = 0; c < NUM_COMP; c++) {
    pinMode(REED_PINS[c], INPUT_PULLUP);
    pinMode(LED_PINS[c], OUTPUT);
  }
  pinMode(PIN_LED_TEMP, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  updateOutputs();
  dht.begin();
  for (int c = 0; c < NUM_COMP; c++) {
    lidOpen[c] = (digitalRead(REED_PINS[c]) == HIGH);
    lidChangedAt[c] = 0;
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting WiFi");
  while (WiFi.status() != WL_CONNECTED) { delay(400); Serial.print("."); }
  Serial.println(" connected");

  configTime(8 * 3600, 0, "pool.ntp.org", "time.google.com");   // Malaysia UTC+8
  while (!timeValid()) { delay(300); Serial.print("t"); }
  Serial.println("\nTime: " + nowStr("%Y-%m-%d %H:%M:%S"));

  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
  auth.user.email = DEVICE_EMAIL;
  auth.user.password = DEVICE_PASS;
  config.token_status_callback = tokenStatusCallback;
  Firebase.reconnectNetwork(true);
  Firebase.begin(&config, &auth);

  while (!Firebase.ready()) { delay(300); Serial.print("f"); }
  Serial.println("\nFirebase ready");
  syncFromFirebase();
  checkTemperature();
  publishStatus(true);
}

void loop() {
  bool openEdge[NUM_COMP];
  bool anyEdge = pollLids(openEdge);
  unsigned long now = millis();

  if (anyEdge || now - tCheck >= 500) { tCheck = now; checkSchedules(openEdge); }

  if (now - tTemp >= TEMP_EVERY_MS) {
    tTemp = now;
    checkTemperature();
    bool hist = (now - tHist >= HISTORY_EVERY_MS);
    if (hist) tHist = now;
    publishStatus(hist);
  }

  if (now - tSync >= SYNC_EVERY_MS) { tSync = now; syncFromFirebase(); }

  if (WiFi.status() != WL_CONNECTED && now - tWifi >= 10000) {   // auto-reconnect
    tWifi = now;
    WiFi.reconnect();
  }
}
