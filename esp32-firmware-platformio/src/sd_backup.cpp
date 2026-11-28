#include "sd_backup.h"

#include <ArduinoJson.h>
#include <SD.h>
#include <SPI.h>

#include "cart_core.h"
#include "product_db.h"
#include "config.h"

namespace {

const char* DIR_ROOT = "/CARTPUNCH";
const char* DIR_SESSIONS = "/CARTPUNCH/sessions";
const char* CSV_PATH = "/CARTPUNCH/sessions.csv";
const char* LOG_PATH = "/CARTPUNCH/log.txt";
const char* PROD_PATH = "/CARTPUNCH/products.db";
const char* PROD_TMP = "/CARTPUNCH/products.tmp";
const uint32_t RETRY_MS = 30000;

SPIClass g_spi(VSPI);
SemaphoreHandle_t g_mutex = nullptr;  // the cloud task (core 0) also writes logs
bool g_ready = false;
bool g_spiStarted = false;
uint32_t g_lastTryMs = 0;

bool mountCard() {
  if (!g_spiStarted) {
    g_spi.begin(PIN_SD_SCK, PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_CS);
    g_spiStarted = true;
  }
  SD.end();
  // 4 MHz is slow but very reliable on breadboard wires.
  if (!SD.begin(PIN_SD_CS, g_spi, 4000000) || SD.cardType() == CARD_NONE) return false;
  if (!SD.exists(DIR_ROOT)) SD.mkdir(DIR_ROOT);
  if (!SD.exists(DIR_SESSIONS)) SD.mkdir(DIR_SESSIONS);
  if (!SD.exists(CSV_PATH)) {
    File f = SD.open(CSV_PATH, FILE_WRITE);
    if (!f) return false;
    f.println("sessionId,closedReason,budget,total,remaining,items,products,startedAtMs,closedAtMs");
    f.close();
  }
  return true;
}

void fail(const char* what) {
  g_ready = false;  // card removed or broken: try to mount again later
  g_lastTryMs = millis();
  Serial.printf("[SD] write failed (%s) - will retry. The cart keeps working without it.\n", what);
}

// centavos -> "1234.50" (no thousands separator, so the CSV opens cleanly)
void plainPesos(int32_t c, char* out, size_t n) {
  bool neg = c < 0;
  uint32_t v = neg ? (uint32_t)(-(int64_t)c) : (uint32_t)c;
  snprintf(out, n, "%s%lu.%02lu", neg ? "-" : "", (unsigned long)(v / 100), (unsigned long)(v % 100));
}

}  // namespace

void sdBegin() {
  if (!g_mutex) g_mutex = xSemaphoreCreateMutex();
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  g_ready = mountCard();
  g_lastTryMs = millis();
  xSemaphoreGive(g_mutex);
  if (g_ready)
    Serial.printf("[SD] backup card ready (%llu MB)\n", SD.cardSize() / (1024ULL * 1024ULL));
  else
    Serial.println("[SD] no microSD card (backup off - everything else works normally)");
}

void sdLoop() {
  if (g_ready || !g_mutex || millis() - g_lastTryMs < RETRY_MS) return;
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  g_ready = mountCard();
  g_lastTryMs = millis();
  xSemaphoreGive(g_mutex);
  if (g_ready) {
    Serial.println("[SD] backup card found");
    sdCheckProducts();
  }
}

// Version text stored in the card's product file; false if none / damaged.
static bool cardProductsVersion(char* out, size_t n) {
  File f = SD.open(PROD_PATH, FILE_READ);
  ProductDbHeader h;
  bool ok = productDbCheckHeader(f, &h);
  if (f) f.close();
  if (!ok) return false;
  h.sourceVersion[sizeof(h.sourceVersion) - 1] = '\0';
  snprintf(out, n, "%s", h.sourceVersion);
  return true;
}

bool sdBackupProducts() {
  if (!g_ready || !g_mutex || !productDb.ok()) return false;
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  bool ok = false;
  File f = SD.open(PROD_TMP, FILE_WRITE);
  if (f) {
    ok = productDb.exportTo(f);
    f.close();
  }
  if (ok) {  // check the copy, then swap it in (FAT cannot rename over a file)
    File c = SD.open(PROD_TMP, FILE_READ);
    ProductDbHeader h;
    ok = productDbCheckHeader(c, &h);
    if (c) c.close();
  }
  if (ok) {
    SD.remove(PROD_PATH);
    ok = SD.rename(PROD_TMP, PROD_PATH);
  } else {
    SD.remove(PROD_TMP);
  }
  xSemaphoreGive(g_mutex);
  if (ok) Serial.printf("[SD] product list backed up (%lu products)\n", (unsigned long)productDb.count());
  else fail("products");
  return ok;
}

void sdCheckProducts() {
  if (!g_ready || !g_mutex) return;
  char cardVer[24] = "";
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  bool cardHas = cardProductsVersion(cardVer, sizeof(cardVer));
  xSemaphoreGive(g_mutex);

  if (!productDb.ok()) {  // flash list missing or damaged -> restore from card
    if (!cardHas) return;
    xSemaphoreTake(g_mutex, portMAX_DELAY);
    File f = SD.open(PROD_PATH, FILE_READ);
    bool ok = f && productDb.importFrom(f);
    if (f) f.close();
    xSemaphoreGive(g_mutex);
    if (ok)
      Serial.printf("[SD] product list RESTORED from the card (%lu products, version %s)\n",
                    (unsigned long)productDb.count(), cardVer);
    else
      Serial.println("[SD] could not restore the product list from the card");
    return;
  }
  if (!cardHas || strcmp(cardVer, productDb.sourceVersion().c_str()) != 0) sdBackupProducts();
}

bool sdReady() { return g_ready; }

void sdBackupSession(const char* sessionId, const String& json) {
  if (!g_ready || !g_mutex) return;
  JsonDocument doc;
  if (deserializeJson(doc, json)) return;
  char key[40];
  sanitizeKey(sessionId, key, sizeof(key));
  char path[96];
  snprintf(path, sizeof(path), "%s/%s.json", DIR_SESSIONS, key);

  char bud[20], tot[20], rem[20];
  plainPesos(doc["budgetC"] | 0, bud, sizeof(bud));
  plainPesos(doc["totalC"] | 0, tot, sizeof(tot));
  plainPesos(doc["remainingC"] | 0, rem, sizeof(rem));
  const char* reason = doc["closedReason"] | "";

  xSemaphoreTake(g_mutex, portMAX_DELAY);
  bool ok = true;
  File f = SD.open(path, FILE_WRITE);  // full record (overwrites the same id)
  if (f) {
    ok = f.print(json) == json.length();
    f.close();
  } else {
    ok = false;
  }
  if (ok) {
    f = SD.open(CSV_PATH, FILE_APPEND);
    if (f) {
      f.printf("%s,%s,%s,%s,%s,%u,%u,%llu,%llu\n", key, reason, bud, tot, rem,
               (unsigned)(doc["itemCount"] | 0), (unsigned)(doc["lineCount"] | 0),
               (unsigned long long)(doc["startedAt"] | 0ULL),
               (unsigned long long)(doc["closedAt"] | 0ULL));
      f.close();
    } else {
      ok = false;
    }
  }
  xSemaphoreGive(g_mutex);
  if (ok) Serial.printf("[SD] session %s backed up\n", key);
  else fail("session");
}

void sdLogLine(const char* line) {
  if (!g_ready || !g_mutex) return;
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  File f = SD.open(LOG_PATH, FILE_APPEND);
  bool ok = (bool)f;
  if (f) {
    f.printf("%lu %s\n", (unsigned long)(millis() / 1000), line);
    f.close();
  }
  xSemaphoreGive(g_mutex);
  if (!ok) fail("log");
}

void sdPrintStatus() {
  if (!g_ready) {
    Serial.println("SD card: not found. Check the wiring (CS D5, SCK D18, MOSI D23, MISO D19,");
    Serial.println("         VCC 5V, GND) and that the card is FAT32. Retrying every 30 s.");
    return;
  }
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  uint64_t total = SD.totalBytes(), used = SD.usedBytes();
  unsigned count = 0;
  File dir = SD.open(DIR_SESSIONS);
  if (dir) {
    for (File e = dir.openNextFile(); e; e = dir.openNextFile()) {
      count++;
      e.close();
    }
    dir.close();
  }
  xSemaphoreGive(g_mutex);
  Serial.printf("SD card: ready  %llu MB used of %llu MB  sessions backed up: %u\n",
                used / (1024ULL * 1024ULL), total / (1024ULL * 1024ULL), count);
  char ver[24];
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  bool has = cardProductsVersion(ver, sizeof(ver));
  xSemaphoreGive(g_mutex);
  if (has) Serial.printf("Product list backup: version %s (flash has %s)\n", ver, productDb.sourceVersion().c_str());
  else Serial.println("Product list backup: none yet");
  Serial.println("Files: /CARTPUNCH/sessions.csv, /CARTPUNCH/sessions/<id>.json, /CARTPUNCH/log.txt,");
  Serial.println("       /CARTPUNCH/products.db");
}
