#include "storage.h"
#include "sd_backup.h"

#include <LittleFS.h>
#include <stdarg.h>

static bool g_ok = false;
static SemaphoreHandle_t g_logMutex = nullptr;

static const char* SESSION_PATH = "/session.json";
static const char* SESSION_TMP = "/session.tmp";
static const char* QUEUE_DIR = "/queue";
static const char* LOG_PATH = "/sync.log";
static const char* LOG_OLD = "/sync.old";
static const size_t LOG_MAX = 16 * 1024;

// Write text to `path` safely: write .tmp, then rename over the real file.
static bool writeAtomic(const char* path, const char* tmp, const String& data) {
  File f = LittleFS.open(tmp, "w");
  if (!f) return false;
  size_t n = f.print(data);
  f.close();
  if (n != data.length()) {
    LittleFS.remove(tmp);
    return false;
  }
  if (LittleFS.rename(tmp, path)) return true;
  // Older LittleFS versions refuse to rename over an existing file.
  LittleFS.remove(path);
  return LittleFS.rename(tmp, path);
}

static bool readAll(const char* path, String& out) {
  File f = LittleFS.open(path, "r");
  if (!f) return false;
  out = f.readString();
  f.close();
  return out.length() > 0;
}

bool storageBegin() {
  if (!g_logMutex) g_logMutex = xSemaphoreCreateMutex();
  // true = format the flash ONLY if it cannot be mounted at all (first use).
  g_ok = LittleFS.begin(true);
  if (!g_ok) {
    Serial.println("[FS] LittleFS mount FAILED");
    return false;
  }
  if (!LittleFS.exists(QUEUE_DIR)) LittleFS.mkdir(QUEUE_DIR);
  Serial.printf("[FS] LittleFS ok: %u / %u bytes used\n", (unsigned)LittleFS.usedBytes(),
                (unsigned)LittleFS.totalBytes());
  return true;
}

bool storageOk() { return g_ok; }

bool storageSaveSession(const String& json) {
  if (!g_ok) return false;
  return writeAtomic(SESSION_PATH, SESSION_TMP, json);
}

bool storageLoadSession(String& json) {
  if (!g_ok) return false;
  if (readAll(SESSION_PATH, json)) return true;
  // Power was cut after writing .tmp but before the rename: use the .tmp.
  if (readAll(SESSION_TMP, json)) {
    Serial.println("[FS] recovered session from .tmp");
    return true;
  }
  return false;
}

void storageDeleteSession() {
  if (!g_ok) return;
  if (LittleFS.exists(SESSION_PATH)) LittleFS.remove(SESSION_PATH);
  if (LittleFS.exists(SESSION_TMP)) LittleFS.remove(SESSION_TMP);
}

void storageSetAsideSession() {
  if (!g_ok) return;
  LittleFS.remove("/session.bad");
  if (LittleFS.exists(SESSION_PATH)) LittleFS.rename(SESSION_PATH, "/session.bad");
  if (LittleFS.exists(SESSION_TMP)) LittleFS.remove(SESSION_TMP);
}

bool storageQueueAdd(const char* sessionId, const String& json) {
  if (!g_ok) return false;
  String path = String(QUEUE_DIR) + "/" + sessionId + ".json";
  String tmp = String(QUEUE_DIR) + "/" + sessionId + ".tmp";
  return writeAtomic(path.c_str(), tmp.c_str(), json);
}

bool storageQueuePeek(String& sessionId, String& json) {
  if (!g_ok) return false;
  File dir = LittleFS.open(QUEUE_DIR);
  if (!dir || !dir.isDirectory()) return false;
  String best;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    String name = f.name();  // e.g. "cart01-000012.json"
    f.close();
    int slash = name.lastIndexOf('/');
    if (slash >= 0) name = name.substring(slash + 1);
    if (!name.endsWith(".json")) continue;
    // session IDs contain a zero-padded counter, so text order = age order
    if (best.length() == 0 || name < best) best = name;
  }
  dir.close();
  if (best.length() == 0) return false;
  sessionId = best.substring(0, best.length() - 5);
  String path = String(QUEUE_DIR) + "/" + best;
  if (!readAll(path.c_str(), json)) {
    storageQueueReject(sessionId);  // unreadable: set aside, never delete
    return false;
  }
  return true;
}

void storageQueueDone(const String& sessionId) {
  String path = String(QUEUE_DIR) + "/" + sessionId + ".json";
  LittleFS.remove(path);
}

void storageQueueReject(const String& sessionId) {
  String path = String(QUEUE_DIR) + "/" + sessionId + ".json";
  String bad = String(QUEUE_DIR) + "/" + sessionId + ".bad";
  LittleFS.rename(path, bad);
}

uint16_t storageQueueCount() {
  if (!g_ok) return 0;
  File dir = LittleFS.open(QUEUE_DIR);
  if (!dir || !dir.isDirectory()) return 0;
  uint16_t n = 0;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    String name = f.name();
    f.close();
    if (name.endsWith(".json")) n++;
  }
  dir.close();
  return n;
}

void storageLog(const char* fmt, ...) {
  char msg[160];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  Serial.printf("[LOG] %s\n", msg);
  sdLogLine(msg);  // copy to the microSD card (does nothing if no card)
  if (!g_ok || !g_logMutex) return;
  xSemaphoreTake(g_logMutex, portMAX_DELAY);
  File f = LittleFS.open(LOG_PATH, "a");
  if (f) {
    f.printf("%lu %s\n", (unsigned long)(millis() / 1000), msg);
    size_t size = f.size();
    f.close();
    if (size > LOG_MAX) {  // keep the log small: rotate
      LittleFS.remove(LOG_OLD);
      LittleFS.rename(LOG_PATH, LOG_OLD);
    }
  }
  xSemaphoreGive(g_logMutex);
}
