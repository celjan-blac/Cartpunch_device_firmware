// =============================================================================
// CartPunch - local (offline) product database stored in flash (LittleFS)
// =============================================================================
// File /products.db  =  header + fixed-size records (92 bytes each).
// A small index (barcode hash -> record number) is kept in RAM so a barcode
// lookup only reads ONE record from flash, even with thousands of products.
//
// Updating from Firebase writes a NEW file (/products.new) first and only
// replaces the old one when the download finished completely, so a failed
// download never damages the working product list.
#pragma once

#include <Arduino.h>
#include <FS.h>
using fs::File;

struct ProductRecord {
  char barcode[24];
  char name[64];
  int32_t priceC;  // centavos
};

struct ProductDbHeader {
  char magic[4];          // "CPDB"
  uint16_t formatVersion; // 1
  uint16_t recordSize;    // sizeof(ProductRecord) = 92
  uint32_t count;
  char sourceVersion[24]; // productsMeta/version from Firebase (text)
};

class ProductDB {
 public:
  // Load the index from flash. Safe to call again after an update.
  bool begin();

  bool findByBarcode(const char* barcode, ProductRecord* out);
  // Case-insensitive search; names that START with the text win.
  bool findByName(const char* text, ProductRecord* out);

  uint32_t count();
  String sourceVersion();
  bool ok();

  // ---- used by the cloud task while downloading -----------------------------
  bool buildBegin();
  bool buildAdd(const ProductRecord& r);
  bool buildCommit(const char* sourceVersion);
  void buildAbort();
  uint32_t buildCount() const { return buildCount_; }

  // ---- microSD backup (sd_backup.cpp) --------------------------------------
  // Copy the current /products.db into an open file (e.g. on the SD card).
  bool exportTo(File& out);
  // Replace /products.db with a copy read from `in` (checked first).
  bool importFrom(File& in);

 private:
  struct IndexEntry {
    uint32_t hash;
    uint32_t rec;
  };
  bool loadLocked();
  bool readRecordLocked(File& f, uint32_t rec, ProductRecord* out);

  SemaphoreHandle_t mutex_ = nullptr;
  IndexEntry* index_ = nullptr;
  uint32_t count_ = 0;
  bool ok_ = false;
  char sourceVersion_[24] = "";
  File build_;
  uint32_t buildCount_ = 0;
};

extern ProductDB productDb;

uint32_t productHash(const char* s);

// Read and check the header of a product file (any file system). On success
// the file position is just after the header and *h holds it.
bool productDbCheckHeader(File& f, ProductDbHeader* h);

// The file layout must match tools/make_products_db.py exactly.
static_assert(sizeof(ProductRecord) == 92, "ProductRecord layout changed");
static_assert(sizeof(ProductDbHeader) == 36, "ProductDbHeader layout changed");
