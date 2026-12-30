/*
  Smart Medicine Case - ESP32 firmware (REST version, no Firebase library needed)
  Libraries (Library Manager):
    - DHT sensor library (Adafruit) + Adafruit Unified Sensor
    - ArduinoJson (v7.x, Benoit Blanchon)
  Board: "ESP32 Dev Module"
*/
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <time.h>
#include <DHT.h>
#include <ArduinoJson.h>

// ======================= EDIT THESE =======================
#define WIFI_SSID      "AstanaMaulana"        // must be 2.4 GHz
#define WIFI_PASSWORD  "Astana2026"
#define API_KEY        "AIzaSyCeOi-2s0WrDe88Gbn_XisF19B1-1_ZB2g"
#define DATABASE_URL   "https://smart-medicine-case-c6947-default-rtdb.asia-southeast1.firebasedatabase.app"
#define DEVICE_EMAIL   "medbox@gmail.com"    // Firebase Auth user made for the ESP32
#define DEVICE_PASS    "medbox123"
const char* DEVICE_ID = "MEDCASE01";
#define WIFI2_SSID     "OPEN_WIFI_NAME"
// ==========================================================

// Pins
#define PIN_DHT        4    // DHT11 DATA
#define NUM_COMP 3                                  // number of medicine compartments
const int REED_PINS[NUM_COMP] = {27, 14, 13};   // reed switch i -> GND (INPUT_PULLUP)
const int LED_PINS[NUM_COMP]  = {26, 18, 19};   // reminder LED i (via 220R)
#define PIN_LED_TEMP   25   // temperature-warning LED (via 220R)
#define PIN_BUZZER     33   // active buzzer

// Behaviour
const int   WINDOW_MIN        = 30;      // +/- 30 min window around schedule time
const unsigned long TEMP_EVERY_MS     = 10000;   // read DHT11 every 10 s
const unsigned long HISTORY_EVERY_MS  = 60000;   // store a reading in history every 60 s
const unsigned long SYNC_EVERY_MS     = 20000;   // re-read schedule + threshold
const int   MAX_SCHED = 16;

WiFiMulti wifiMulti;
DHT dht(PIN_DHT, DHT11);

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

// ---------- Firebase Auth (REST) ----------
String idToken = "", refreshToken = "";
unsigned long tokenValidUntil = 0;
bool haveToken = false;

bool httpsPost(const String& url, const char* contentType, const String& body, int& code, String& resp) {
  WiFiClientSecure client;
  client.setInsecure();                    // prototype: skips certificate check
  HTTPClient http;
  http.setTimeout(10000);
  if (!http.begin(client, url)) return false;
  http.addHeader("Content-Type", contentType);
  code = http.POST(body);
  resp = (code > 0) ? http.getString() : http.errorToString(code);
  http.end();
  return code > 0;
}

bool storeToken(const String& resp, const char* kId, const char* kRef, const char* kExp) {
  JsonDocument r;
  if (deserializeJson(r, resp)) return false;
  idToken = r[kId].as<String>();
  refreshToken = r[kRef].as<String>();
  const char* e = r[kExp] | "3600";
  long secs = String(e).toInt();
  if (secs <= 300) secs = 3600;
  tokenValidUntil = millis() + (unsigned long)(secs - 300) * 1000UL;   // renew 5 min early
  haveToken = idToken.length() > 0;
  return haveToken;
}

bool signIn() {
  JsonDocument d;
  d["email"] = DEVICE_EMAIL;
  d["password"] = DEVICE_PASS;
  d["returnSecureToken"] = true;
  String body;
  serializeJson(d, body);
  String url = String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") + API_KEY;
  int code = 0; String resp;
  if (!httpsPost(url, "application/json", body, code, resp) || code != 200) {
    Serial.printf("Sign-in failed (%d): %s\n", code, resp.c_str());
    return false;
  }
  return storeToken(resp, "idToken", "refreshToken", "expiresIn");
}

bool refreshIdToken() {
  String url = String("https://securetoken.googleapis.com/v1/token?key=") + API_KEY;
  String body = "grant_type=refresh_token&refresh_token=" + refreshToken;
  int code = 0; String resp;
  if (!httpsPost(url, "application/x-www-form-urlencoded", body, code, resp) || code != 200) return false;
  return storeToken(resp, "id_token", "refresh_token", "expires_in");
}

bool ensureToken() {
  if (haveToken && (long)(millis() - tokenValidUntil) < 0) return true;
  if (haveToken && refreshIdToken()) return true;
  return signIn();
}

// ---------- Realtime Database (REST) ----------
String P(const String& p) { return "/devices/" + String(DEVICE_ID) + p; }

// method: "GET", "PUT", "POST", "PATCH". Returns HTTP code (or -1).
int dbCall(const char* method, const String& path, const String& body, String* resp = nullptr) {
  if (WiFi.status() != WL_CONNECTED || !ensureToken()) return -1;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(10000);
  String url = String(DATABASE_URL) + path + ".json?auth=" + idToken;
  if (!http.begin(client, url)) return -1;
  http.addHeader("Content-Type", "application/json");
  int code = (strcmp(method, "GET") == 0) ? http.GET() : http.sendRequest(method, body);
  String r = (code > 0) ? http.getString() : http.errorToString(code);
  http.end();
  if (code < 200 || code >= 300) Serial.printf("DB %s %s -> %d %s\n", method, path.c_str(), code, r.c_str());
  if (resp) *resp = r;
  return code;
}

String toJson(JsonDocument& d) { String s; serializeJson(d, s); return s; }

// ---------- helpers ----------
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
  JsonDocument d;
  d["jenis_alert"] = type;
  d["timestamp"] = (long)time(nullptr);
  dbCall("POST", P("/alerts"), toJson(d));
}

void pushDoseLog(const Sched& s, bool taken) {
  JsonDocument d;
  d["JadualID"] = s.id;
  d["dosName"] = s.dos;
  d["compartment"] = s.comp;
  d["open_time"] = taken ? nowStr("%H:%M") : String("");
  d["date"] = nowStr("%Y-%m-%d");
  d["rec_status"] = taken ? "taken" : "missed";
  dbCall("POST", P("/logs"), toJson(d));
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
  if (WiFi.status() != WL_CONNECTED) return;
  String r;

  if (dbCall("GET", P("/config/suhuMax"), "", &r) == 200 && r != "null") tempMax = r.toFloat();

  if (dbCall("GET", P("/schedules"), "", &r) == 200) {
    JsonDocument doc;
    Sched fresh[MAX_SCHED];
    int n = 0;
    if (!deserializeJson(doc, r) && doc.is<JsonObject>()) {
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
  JsonDocument d;
  d["deviceStat"] = "online";
  d["lastSeen"] = (long)time(nullptr);
  if (!isnan(lastTemp)) d["currentTemp"] = lastTemp;
  dbCall("PATCH", P("/status"), toJson(d));

  if (addHistory && !isnan(lastTemp)) {
    JsonDocument h;
    h["curr_temp"] = lastTemp;
    h["timestamp"] = (long)time(nullptr);
    dbCall("POST", P("/readings"), toJson(h));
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
  wifiMulti.addAP(WIFI_SSID, WIFI_PASSWORD);        // network with a password
  if (strlen(WIFI2_SSID) > 0) wifiMulti.addAP(WIFI2_SSID);   // open network, no password
  Serial.print("Connecting WiFi");
  while (wifiMulti.run() != WL_CONNECTED) { delay(400); Serial.print("."); }
  Serial.println(" connected to " + WiFi.SSID());

  configTime(8 * 3600, 0, "pool.ntp.org", "time.google.com");   // Malaysia UTC+8
  while (!timeValid()) { delay(300); Serial.print("t"); }
  Serial.println("\nTime: " + nowStr("%Y-%m-%d %H:%M:%S"));

  while (!signIn()) {                                            // log in as the device user
    Serial.println("Retrying sign-in in 5 s (check API_KEY, email, password)");
    delay(5000);
  }
  Serial.println("Firebase ready");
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
    wifiMulti.run();
  }
}