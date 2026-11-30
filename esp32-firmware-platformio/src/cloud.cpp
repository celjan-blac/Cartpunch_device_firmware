#include "cloud.h"
#include "sd_backup.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <time.h>

#include "cart_core.h"
#include "config.h"
#include "device_status.h"
#include "product_db.h"
#include "root_ca.h"
#include "secrets.h"
#include "storage.h"

// ------------------------------------------------------------ shared state ---
static SemaphoreHandle_t g_mutex;
static CloudStatus g_status;
static String g_sessionJson;        // latest snapshot from the shopping logic
static uint32_t g_sessionVersion = 0;
static volatile bool g_syncRequested = false;
static volatile bool g_queueHint = true;

// ------------------------------------------------------- task-only state -----
static String g_idToken, g_refreshToken;
static uint32_t g_tokenExpiresMs = 0;
static uint32_t g_authRetryAtMs = 0;
static uint32_t g_authBackoffMs = 10000;
static uint32_t g_uploadedSessionVersion = 0;
static uint32_t g_lastHeartbeatMs = 0;
static uint32_t g_lastProductCheckMs = 0;
static uint32_t g_lastQueueTryMs = 0;
static bool g_bootProductCheckDone = false;
static bool g_timeStarted = false;
static Preferences g_prefs;
static uint32_t g_lastHttpReplyMs = 0;  // last time ANY server answered
static uint8_t g_netFailures = 0;

static void setInternet(bool ok) {
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  g_status.internet = ok;
  xSemaphoreGive(g_mutex);
}

static void setError(const char* msg) {
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  strncpy(g_status.lastError, msg, sizeof(g_status.lastError) - 1);
  g_status.lastError[sizeof(g_status.lastError) - 1] = '\0';
  xSemaphoreGive(g_mutex);
}

static void setFirebaseOk(bool ok) {
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  g_status.firebase = ok;
  if (ok) g_status.lastError[0] = '\0';
  xSemaphoreGive(g_mutex);
}

// ------------------------------------------------------------ public API -----
void cloudPublishSession(const String& json) {
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  g_sessionJson = json;
  g_sessionVersion++;
  xSemaphoreGive(g_mutex);
}

void cloudRequestProductSync() { g_syncRequested = true; }
void cloudNotifyQueue() { g_queueHint = true; }

CloudStatus cloudGetStatus() {
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  CloudStatus s = g_status;
  xSemaphoreGive(g_mutex);
  return s;
}

uint64_t cloudEpochMs() {
  time_t now = time(nullptr);
  if (now < 1700000000) return 0;  // NTP time not received yet
  return (uint64_t)now * 1000ULL;
}

// --------------------------------------------------------------- HTTPS -------
// One HTTPS request. Returns the HTTP status code (or <0 on network error).
static int httpsRequest(const char* method, const String& url, const String& body,
                        String* response, const char* contentType = "application/json") {
  WiFiClientSecure client;
  client.setCACert(GOOGLE_ROOT_CA);  // verify we really talk to Google/Firebase
  client.setTimeout(HTTP_TIMEOUT_MS / 1000);
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) return -100;
  if (body.length()) http.addHeader("Content-Type", contentType);
  int code = http.sendRequest(method, body);
  if (response) *response = (code > 0) ? http.getString() : String();
  http.end();
  // Any HTTP answer (even "401 denied") proves the internet works.
  if (code > 0) {
    g_lastHttpReplyMs = millis();
    g_netFailures = 0;
    setInternet(true);
  } else if (++g_netFailures >= 2) {
    setInternet(false);  // two network errors in a row: offline
  }
  return code;
}

static String urlEncode(const String& s) {
  String out;
  const char* hex = "0123456789ABCDEF";
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

static String dbUrl(const String& path, const String& extraQuery = "") {
  String u = "https://" FIREBASE_DB_HOST "/";
  u += path;
  u += ".json?auth=";
  u += g_idToken;
  if (extraQuery.length()) {
    u += "&";
    u += extraQuery;
  }
  return u;
}

// --------------------------------------------------------- Firebase Auth -----
// The cart signs in with its OWN low-privilege account (DEVICE_EMAIL).
// The security rules only let that account write its own devices/sessions.
static bool signIn() {
  String body, resp;
  int code;
  bool refreshing = g_refreshToken.length() > 0;
  if (refreshing) {
    body = "grant_type=refresh_token&refresh_token=" + urlEncode(g_refreshToken);
    code = httpsRequest("POST", "https://securetoken.googleapis.com/v1/token?key=" FIREBASE_API_KEY,
                        body, &resp, "application/x-www-form-urlencoded");
  } else {
    JsonDocument req;
    req["email"] = DEVICE_EMAIL;
    req["password"] = DEVICE_PASSWORD;
    req["returnSecureToken"] = true;
    serializeJson(req, body);
    code = httpsRequest(
        "POST",
        "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=" FIREBASE_API_KEY,
        body, &resp);
  }
  if (code != 200) {
    storageLog("auth failed (HTTP %d) %s", code, refreshing ? "refresh" : "password");
    setError(code == 400 ? "Device login rejected" : "Firebase login failed");
    g_refreshToken = "";  // next try: full password sign-in
    return false;
  }
  JsonDocument doc;
  if (deserializeJson(doc, resp)) return false;
  g_idToken = refreshing ? doc["id_token"].as<String>() : doc["idToken"].as<String>();
  g_refreshToken = refreshing ? doc["refresh_token"].as<String>() : doc["refreshToken"].as<String>();
  long expires = atol(refreshing ? (doc["expires_in"] | "3600") : (doc["expiresIn"] | "3600"));
  if (expires < 600) expires = 600;
  g_tokenExpiresMs = millis() + (uint32_t)(expires - 300) * 1000UL;  // renew 5 min early
  storageLog("signed in to Firebase as %s", DEVICE_EMAIL);
  return g_idToken.length() > 0;
}

static bool ensureToken() {
  if (g_idToken.length() && (int32_t)(g_tokenExpiresMs - millis()) > 0) return true;
  if ((int32_t)(g_authRetryAtMs - millis()) > 0) return false;
  if (signIn()) {
    g_authBackoffMs = 10000;
    return true;
  }
  g_idToken = "";
  g_authRetryAtMs = millis() + g_authBackoffMs;
  g_authBackoffMs = min<uint32_t>(g_authBackoffMs * 2, 300000);  // up to 5 min
  return false;
}

// Handle a database response code; returns true if the request worked.
static bool dbOk(int code, const char* what) {
  if (code == 200) {
    setFirebaseOk(true);
    return true;
  }
  if (code == 401) {
    g_idToken = "";  // token expired or rules denied: sign in again
    storageLog("%s denied (401) - check database rules / deviceAccounts", what);
    setError("Permission denied");
  } else {
    storageLog("%s failed (HTTP %d)", what, code);
    setError(code < 0 ? "Network error" : "Firebase error");
  }
  setFirebaseOk(false);
  return false;
}

// ------------------------------------------------------ website cart status --
// The admin website's "Smart Carts" page reads carts/<id>/status and its rules
// accept ONLY these fields (anything else is rejected):
//   battery 0-100, batteryVoltage (V), wifiRssi (dBm), scanner "ok"/"error",
//   display "ok"/"error", lastSeen (server time), uptimeSec, firmware, ip
static void sendCartStatus(const DeviceStatus& d) {
  JsonDocument doc;
  if (d.batteryPct >= 0) {  // left out when the battery is not measured
    doc["battery"] = d.batteryPct;
    doc["batteryVoltage"] = (float)((d.batteryMv + 5) / 10) / 100.0f;  // 8031 mV -> 8.03
  }
  int rssi = WiFi.RSSI();
  doc["wifiRssi"] = rssi < -150 ? -150 : (rssi > 0 ? 0 : rssi);
  doc["scanner"] = strcmp(d.scanner, "Suspected Issue") == 0 ? "error" : "ok";
  doc["display"] = strcmp(d.display, "Ready") == 0 ? "ok" : "error";
  doc["lastSeen"][".sv"] = "timestamp";
  doc["uptimeSec"] = millis() / 1000;
  doc["firmware"] = FIRMWARE_VERSION;
  doc["ip"] = WiFi.localIP().toString();
  String body;
  serializeJson(doc, body);
  int code = httpsRequest("PUT", dbUrl(String(FB_PATH_CARTS) + "/" + DEVICE_ID + "/status"), body, nullptr);
  dbOk(code, "cart status");
}

// ------------------------------------------------------------- heartbeat -----
static void sendHeartbeat() {
  DeviceStatus d = deviceStatusGet();
  CloudStatus c = cloudGetStatus();
  JsonDocument doc;
  doc["deviceId"] = DEVICE_ID;
  doc["name"] = DEVICE_NAME;
  doc["online"] = true;
  doc["wifi"] = "Connected";
  doc["rssi"] = WiFi.RSSI();
  doc["ip"] = WiFi.localIP().toString();
  doc["scanner"] = d.scanner;
  doc["display"] = d.display;
  doc["cartStatus"] = d.cartStatus;
  doc["system"] = d.system;
  doc["message"] = d.message;
  doc["sessionId"] = d.sessionId;
  if (d.batteryMv >= 0) {
    doc["batteryMv"] = d.batteryMv;
    doc["batteryPct"] = d.batteryPct;
  } else {
    doc["batteryMv"] = nullptr;
    doc["batteryPct"] = nullptr;
  }
  doc["productCount"] = d.productCount;
  doc["productsVersion"] = productDb.sourceVersion();
  doc["dbStatus"] = d.dbStatus;
  doc["pendingUploads"] = c.pendingUploads;
  doc["syncStatus"] = c.syncingProducts ? "Syncing" : (c.pendingUploads ? "Pending" : "Synced");
  doc["firmware"] = FIRMWARE_VERSION;
  doc["uptimeSec"] = millis() / 1000;
  doc["lastSeen"][".sv"] = "timestamp";  // Firebase fills in its own clock
  String body;
  serializeJson(doc, body);
  int code = httpsRequest("PATCH", dbUrl(String(FB_PATH_DEVICES) + "/" + DEVICE_ID), body, nullptr);
  dbOk(code, "heartbeat");
  sendCartStatus(d);
}

// -------------------------------------------------------------- sessions -----
static void uploadCurrentSession() {
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  uint32_t version = g_sessionVersion;
  String json = g_sessionJson;
  xSemaphoreGive(g_mutex);
  if (version == g_uploadedSessionVersion || json.length() == 0) return;
  // PUT replaces the whole snapshot, so sending it twice is harmless.
  int code = httpsRequest("PUT", dbUrl(String(FB_PATH_SESSIONS) + "/" + DEVICE_ID + "/current"),
                          json, nullptr);
  if (dbOk(code, "session upload")) g_uploadedSessionVersion = version;
}

static void uploadQueue() {
  String id, json;
  if (!storageQueuePeek(id, json)) {
    g_queueHint = false;
    return;
  }
  // The path contains the unique sessionId, so re-uploading after a lost
  // reply just overwrites the same record: no duplicates.
  int code = httpsRequest("PUT", dbUrl(String(FB_PATH_SESSIONS) + "/" + DEVICE_ID + "/history/" + id),
                          json, nullptr);
  if (dbOk(code, "history upload")) {
    storageQueueDone(id);
    storageLog("uploaded finished session %s", id.c_str());
  } else if (code == 400) {
    // Firebase says the data itself is invalid: keep it aside as .bad
    storageQueueReject(id);
    storageLog("history %s rejected by Firebase - kept as .bad", id.c_str());
  }
}

// -------------------------------------------------------------- products -----
// Firebase sorts keys: numbers that fit in 32 bits first (numerically), then
// text (alphabetically). We need the same order to continue paging.
static bool isInt32Key(const char* s) {
  if (!*s) return false;
  const char* p = s;
  if (*p == '-') p++;
  if (!*p || strlen(p) > 10) return false;
  for (; *p; p++)
    if (!isdigit((uint8_t)*p)) return false;
  if (s[0] == '0' && s[1]) return false;
  long long v = atoll(s);
  return v >= INT32_MIN && v <= INT32_MAX;
}

static bool keyGreater(const char* a, const char* b) {
  bool ia = isInt32Key(a), ib = isInt32Key(b);
  if (ia && ib) return atoll(a) > atoll(b);
  if (ia != ib) return ib;  // text keys come after number keys
  return strcmp(a, b) > 0;
}

// Read one product from Firebase. Accepts BOTH formats used in this project:
//   admin website: { name, price, stock }
//   products.json: { sku, item_description, unit_price }
static bool parseProduct(const char* key, JsonVariantConst v, ProductRecord* r) {
  memset(r, 0, sizeof(*r));
  if (!isValidBarcode(key)) return false;
  cpCopy(r->barcode, sizeof(r->barcode), key);
  const char* name = v["name"] | (const char*)nullptr;
  if (!name || !*name) name = v["item_description"] | (const char*)nullptr;
  if (!name || !*name) name = v["description"] | "Unknown Item";
  // keep at most 63 bytes, without cutting a UTF-8 character in half
  size_t n = strlen(name);
  if (n > sizeof(r->name) - 1) {
    n = sizeof(r->name) - 1;
    while (n > 0 && ((uint8_t)name[n] & 0xC0) == 0x80) n--;
  }
  memcpy(r->name, name, n);
  r->name[n] = '\0';

  JsonVariantConst p = v["price"];
  if (p.isNull()) p = v["unit_price"];
  int32_t priceC = -1;
  if (p.is<const char*>()) {
    priceC = parsePriceTextC(p.as<const char*>());
  } else if (p.is<long>()) {
    priceC = (int32_t)(p.as<long>() * 100);
  } else if (p.is<double>()) {
    // Only conversion that touches a decimal number: done once, at download,
    // and rounded to the nearest centavo. Budget math afterwards is integer.
    double d = p.as<double>();
    if (d >= 0 && d < 1e7) priceC = (int32_t)llround(d * 100.0);
  }
  if (priceC < 0) return false;
  r->priceC = priceC;
  return true;
}

static bool downloadProducts(const String& remoteVersion) {
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  g_status.syncingProducts = true;
  xSemaphoreGive(g_mutex);

  bool ok = productDb.buildBegin();
  String lastKey;
  uint32_t skipped = 0;
  for (int pageNo = 0; ok && pageNo < 200; pageNo++) {
    String q = "orderBy=%22%24key%22&limitToFirst=" + String(PRODUCT_PAGE_SIZE);
    if (lastKey.length()) q += "&startAt=%22" + urlEncode(lastKey) + "%22";
    String resp;
    int code = httpsRequest("GET", dbUrl(FB_PATH_PRODUCTS, q), "", &resp);
    if (!dbOk(code, "product download")) {
      ok = false;
      break;
    }
    JsonDocument doc;
    if (deserializeJson(doc, resp)) {
      storageLog("product page %d: bad JSON / out of memory", pageNo);
      ok = false;
      break;
    }
    resp = String();  // free memory
    JsonObjectConst obj = doc.as<JsonObjectConst>();
    size_t got = 0;
    String newLast = lastKey;
    for (JsonPairConst kv : obj) {
      got++;
      const char* key = kv.key().c_str();
      if (lastKey.length() && lastKey == key) continue;  // startAt repeats the last key
      if (newLast.length() == 0 || keyGreater(key, newLast.c_str())) newLast = key;
      ProductRecord r;
      if (parseProduct(key, kv.value(), &r)) {
        if (!productDb.buildAdd(r)) {
          ok = false;
          break;
        }
      } else {
        skipped++;
      }
    }
    if (got < PRODUCT_PAGE_SIZE || newLast == lastKey) break;  // last page
    lastKey = newLast;
    vTaskDelay(1);
  }

  if (ok && productDb.buildCommit(remoteVersion.c_str())) {
    g_prefs.putString("prodVer", remoteVersion);
    sdBackupProducts();  // keep a copy of the new list on the microSD card
    storageLog("products updated: %lu items (%lu skipped), version %s",
               (unsigned long)productDb.count(), (unsigned long)skipped, remoteVersion.c_str());
    xSemaphoreTake(g_mutex, portMAX_DELAY);
    g_status.productsUpdated++;
    g_status.syncingProducts = false;
    xSemaphoreGive(g_mutex);
    return true;
  }
  productDb.buildAbort();  // keep the old product list
  storageLog("product download failed - keeping the old list");
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  g_status.syncingProducts = false;
  xSemaphoreGive(g_mutex);
  return false;
}

static void checkProducts(bool force) {
  String resp;
  int code = httpsRequest("GET", dbUrl(FB_PATH_PRODUCTS_VERSION), "", &resp);
  if (!dbOk(code, "version check")) return;
  resp.trim();
  resp.replace("\"", "");
  String remote = (resp == "null" || resp.length() == 0) ? String("none") : resp;
  String local = g_prefs.getString("prodVer", "");
  bool needed = force || !productDb.ok() || remote != local ||
                (remote == "none" && !g_bootProductCheckDone);
  g_bootProductCheckDone = true;
  if (needed) {
    storageLog("downloading products (local %s, cloud %s)", local.c_str(), remote.c_str());
    downloadProducts(remote);
  }
}

// ----------------------------------------------------------------- task ------
static void cloudTask(void*) {
  g_prefs.begin("cloud", false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);  // returns immediately (non-blocking)
  uint32_t lastWifiTry = millis();
  bool wasConnected = false;

  for (;;) {
    bool connected = WiFi.status() == WL_CONNECTED;
    xSemaphoreTake(g_mutex, portMAX_DELAY);
    g_status.wifi = connected;
    g_status.rssi = connected ? (int8_t)WiFi.RSSI() : 0;
    g_status.wifiCode = (uint8_t)WiFi.status();
    g_status.pendingUploads = storageQueueCount();
    if (!connected) {
      g_status.firebase = false;
      g_status.internet = false;
    }
    xSemaphoreGive(g_mutex);

    if (!connected) {
      if (wasConnected) storageLog("Wi-Fi lost - working offline");
      wasConnected = false;
      if (millis() - lastWifiTry > WIFI_RETRY_INTERVAL_MS) {
        lastWifiTry = millis();
        WiFi.disconnect();
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      }
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if (!wasConnected) {
      storageLog("Wi-Fi connected, IP %s", WiFi.localIP().toString().c_str());
      wasConnected = true;
      g_lastHeartbeatMs = 0;  // report right away
      g_queueHint = true;     // flush anything saved while offline
      if (!g_timeStarted) {
        configTime(8 * 3600, 0, "pool.ntp.org", "time.google.com");  // Philippines UTC+8
        g_timeStarted = true;
      }
    }

    // Internet check: if no server answered for 30 s, ask Firebase once.
    // (Works before the cart login is set up: a "401" reply still means online.)
    if (g_lastHttpReplyMs == 0 || millis() - g_lastHttpReplyMs > 30000) {
      g_lastHttpReplyMs = millis();  // don't retry in a tight loop
      httpsRequest("GET", "https://" FIREBASE_DB_HOST "/.json?shallow=true", "", nullptr);
    }

    if (!ensureToken()) {
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }

    uint32_t now = millis();
    if (g_lastHeartbeatMs == 0 || now - g_lastHeartbeatMs > HEARTBEAT_INTERVAL_MS) {
      g_lastHeartbeatMs = now;
      sendHeartbeat();
    }

    uploadCurrentSession();

    if (g_queueHint || now - g_lastQueueTryMs > 60000) {
      g_lastQueueTryMs = now;
      uploadQueue();
    }

    bool force = g_syncRequested;
    if (force || !g_bootProductCheckDone || now - g_lastProductCheckMs > PRODUCT_CHECK_INTERVAL_MS) {
      g_syncRequested = false;
      g_lastProductCheckMs = now;
      checkProducts(force);
    }

    vTaskDelay(pdMS_TO_TICKS(250));
  }
}

void cloudBegin() {
  g_mutex = xSemaphoreCreateMutex();
  // 16 KB stack: HTTPS + JSON need room. Core 0 = away from the UI loop.
  xTaskCreatePinnedToCore(cloudTask, "cloud", 16384, nullptr, 1, nullptr, 0);
}
