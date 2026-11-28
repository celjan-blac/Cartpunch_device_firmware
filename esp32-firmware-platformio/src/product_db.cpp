#include "product_db.h"

#include <LittleFS.h>

#include "config.h"

ProductDB productDb;

static const char* DB_PATH = "/products.db";
static const char* DB_NEW_PATH = "/products.new";
static const char* DB_SD_PATH = "/products.sd";  // restore from the SD card

bool productDbCheckHeader(File& f, ProductDbHeader* h) {
  if (!f || f.read((uint8_t*)h, sizeof(*h)) != sizeof(*h)) return false;
  return memcmp(h->magic, "CPDB", 4) == 0 && h->recordSize == sizeof(ProductRecord) &&
         h->count > 0 && h->count <= MAX_PRODUCTS &&
         f.size() >= sizeof(*h) + (size_t)h->count * sizeof(ProductRecord);
}

// FNV-1a hash of the barcode text
uint32_t productHash(const char* s) {
  uint32_t h = 2166136261u;
  while (*s) {
    h ^= (uint8_t)*s++;
    h *= 16777619u;
  }
  return h;
}

static int cmpIndex(const void* a, const void* b) {
  uint32_t ha = *(const uint32_t*)a, hb = *(const uint32_t*)b;
  return ha < hb ? -1 : (ha > hb ? 1 : 0);
}

class Lock {
 public:
  explicit Lock(SemaphoreHandle_t m) : m_(m) { xSemaphoreTake(m_, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(m_); }

 private:
  SemaphoreHandle_t m_;
};

bool ProductDB::begin() {
  if (!mutex_) mutex_ = xSemaphoreCreateMutex();
  Lock l(mutex_);
  return loadLocked();
}

bool ProductDB::loadLocked() {
  free(index_);
  index_ = nullptr;
  count_ = 0;
  ok_ = false;
  sourceVersion_[0] = '\0';

  File f = LittleFS.open(DB_PATH, "r");
  if (!f) {
    Serial.println("[DB] no /products.db yet (will download from Firebase)");
    return false;
  }
  ProductDbHeader h;
  if (f.read((uint8_t*)&h, sizeof(h)) != sizeof(h) || memcmp(h.magic, "CPDB", 4) != 0 ||
      h.recordSize != sizeof(ProductRecord) || h.count > MAX_PRODUCTS ||
      f.size() < sizeof(h) + (size_t)h.count * sizeof(ProductRecord)) {
    Serial.println("[DB] /products.db is damaged - ignoring it");
    f.close();
    return false;
  }
  index_ = (IndexEntry*)malloc(sizeof(IndexEntry) * (h.count ? h.count : 1));
  if (!index_) {
    Serial.println("[DB] not enough RAM for index");
    f.close();
    return false;
  }
  ProductRecord r;
  for (uint32_t i = 0; i < h.count; i++) {
    if (f.read((uint8_t*)&r, sizeof(r)) != sizeof(r)) break;
    r.barcode[sizeof(r.barcode) - 1] = '\0';
    index_[count_].hash = productHash(r.barcode);
    index_[count_].rec = i;
    count_++;
  }
  f.close();
  qsort(index_, count_, sizeof(IndexEntry), cmpIndex);
  memcpy(sourceVersion_, h.sourceVersion, sizeof(sourceVersion_));
  sourceVersion_[sizeof(sourceVersion_) - 1] = '\0';
  ok_ = count_ > 0;
  Serial.printf("[DB] loaded %lu products (version %s)\n", (unsigned long)count_, sourceVersion_);
  return ok_;
}

bool ProductDB::readRecordLocked(File& f, uint32_t rec, ProductRecord* out) {
  if (!f.seek(sizeof(ProductDbHeader) + (size_t)rec * sizeof(ProductRecord))) return false;
  if (f.read((uint8_t*)out, sizeof(*out)) != sizeof(*out)) return false;
  out->barcode[sizeof(out->barcode) - 1] = '\0';
  out->name[sizeof(out->name) - 1] = '\0';
  return true;
}

bool ProductDB::findByBarcode(const char* barcode, ProductRecord* out) {
  Lock l(mutex_);
  if (!ok_) return false;
  uint32_t h = productHash(barcode);
  // binary search for the first entry with this hash
  int32_t lo = 0, hi = (int32_t)count_ - 1, first = -1;
  while (lo <= hi) {
    int32_t mid = (lo + hi) / 2;
    if (index_[mid].hash >= h) {
      if (index_[mid].hash == h) first = mid;
      hi = mid - 1;
    } else {
      lo = mid + 1;
    }
  }
  if (first < 0) return false;
  File f = LittleFS.open(DB_PATH, "r");
  if (!f) return false;
  bool found = false;
  for (uint32_t i = first; i < count_ && index_[i].hash == h; i++) {
    if (readRecordLocked(f, index_[i].rec, out) && strcmp(out->barcode, barcode) == 0) {
      found = true;
      break;
    }
  }
  f.close();
  return found;
}

static bool containsNoCase(const char* hay, const char* needle, bool* atStart) {
  size_t n = strlen(needle);
  if (n == 0) return false;
  for (size_t i = 0; hay[i]; i++) {
    size_t k = 0;
    while (k < n && hay[i + k] && tolower((uint8_t)hay[i + k]) == tolower((uint8_t)needle[k])) k++;
    if (k == n) {
      *atStart = (i == 0);
      return true;
    }
  }
  return false;
}

bool ProductDB::findByName(const char* text, ProductRecord* out) {
  // trim spaces
  while (*text == ' ') text++;
  char q[64];
  strncpy(q, text, sizeof(q) - 1);
  q[sizeof(q) - 1] = '\0';
  for (int i = (int)strlen(q) - 1; i >= 0 && q[i] == ' '; i--) q[i] = '\0';
  if (strlen(q) < 2) return false;

  Lock l(mutex_);
  if (!ok_) return false;
  File f = LittleFS.open(DB_PATH, "r");
  if (!f) return false;
  f.seek(sizeof(ProductDbHeader));
  bool haveAny = false;
  ProductRecord r;
  for (uint32_t i = 0; i < count_; i++) {
    if (f.read((uint8_t*)&r, sizeof(r)) != sizeof(r)) break;
    r.name[sizeof(r.name) - 1] = '\0';
    r.barcode[sizeof(r.barcode) - 1] = '\0';
    bool atStart = false;
    if (containsNoCase(r.name, q, &atStart)) {
      if (atStart) {
        *out = r;
        f.close();
        return true;
      }
      if (!haveAny) {
        *out = r;
        haveAny = true;
      }
    }
    if ((i & 127) == 0) vTaskDelay(1);  // keep the watchdog happy on big lists
  }
  f.close();
  return haveAny;
}

uint32_t ProductDB::count() {
  Lock l(mutex_);
  return count_;
}

String ProductDB::sourceVersion() {
  Lock l(mutex_);
  return String(sourceVersion_);
}

bool ProductDB::ok() {
  Lock l(mutex_);
  return ok_;
}

bool ProductDB::buildBegin() {
  buildAbort();
  build_ = LittleFS.open(DB_NEW_PATH, "w");
  if (!build_) return false;
  ProductDbHeader h = {};
  build_.write((const uint8_t*)&h, sizeof(h));  // placeholder, rewritten at commit
  buildCount_ = 0;
  return true;
}

bool ProductDB::buildAdd(const ProductRecord& r) {
  if (!build_ || buildCount_ >= MAX_PRODUCTS) return false;
  if (build_.write((const uint8_t*)&r, sizeof(r)) != sizeof(r)) return false;
  buildCount_++;
  return true;
}

bool ProductDB::buildCommit(const char* sourceVersion) {
  if (!build_) return false;
  if (buildCount_ == 0) {  // never replace a good list with an empty one
    buildAbort();
    return false;
  }
  ProductDbHeader h = {};
  memcpy(h.magic, "CPDB", 4);
  h.formatVersion = 1;
  h.recordSize = sizeof(ProductRecord);
  h.count = buildCount_;
  strncpy(h.sourceVersion, sourceVersion ? sourceVersion : "", sizeof(h.sourceVersion) - 1);
  build_.seek(0);
  build_.write((const uint8_t*)&h, sizeof(h));
  build_.close();

  Lock l(mutex_);
  // LittleFS rename replaces the old file in one step.
  if (!LittleFS.rename(DB_NEW_PATH, DB_PATH)) {
    LittleFS.remove(DB_PATH);
    if (!LittleFS.rename(DB_NEW_PATH, DB_PATH)) return false;
  }
  return loadLocked();
}

bool ProductDB::exportTo(File& out) {
  if (!mutex_) return false;
  Lock l(mutex_);
  File f = LittleFS.open(DB_PATH, "r");
  ProductDbHeader h;
  if (!productDbCheckHeader(f, &h)) {
    if (f) f.close();
    return false;
  }
  f.seek(0);
  size_t want = sizeof(h) + (size_t)h.count * sizeof(ProductRecord), done = 0;
  uint8_t buf[512];
  while (done < want) {
    size_t n = f.read(buf, want - done < sizeof(buf) ? want - done : sizeof(buf));
    if (n == 0 || out.write(buf, n) != n) break;
    done += n;
  }
  f.close();
  return done == want;
}

bool ProductDB::importFrom(File& in) {
  if (!mutex_) mutex_ = xSemaphoreCreateMutex();
  ProductDbHeader h;
  if (!productDbCheckHeader(in, &h)) return false;
  in.seek(0);
  File out = LittleFS.open(DB_SD_PATH, "w");
  if (!out) return false;
  size_t want = sizeof(h) + (size_t)h.count * sizeof(ProductRecord), done = 0;
  uint8_t buf[512];
  while (done < want) {
    size_t n = in.read(buf, want - done < sizeof(buf) ? want - done : sizeof(buf));
    if (n == 0 || out.write(buf, n) != n) break;
    done += n;
  }
  out.close();
  if (done != want) {
    LittleFS.remove(DB_SD_PATH);
    return false;
  }
  Lock l(mutex_);
  if (!LittleFS.rename(DB_SD_PATH, DB_PATH)) {
    LittleFS.remove(DB_PATH);
    if (!LittleFS.rename(DB_SD_PATH, DB_PATH)) return false;
  }
  return loadLocked();
}

void ProductDB::buildAbort() {
  if (build_) build_.close();
  LittleFS.remove(DB_NEW_PATH);
  buildCount_ = 0;
}
