// =============================================================================
// CartPunch - Nextion display, GM65 scanner and battery
// =============================================================================
#pragma once

#include <Arduino.h>

#include "nextion_parser.h"

// ---------------------------------------------------------------- Nextion ----
class NextionDisplay {
 public:
  void begin();
  // Returns true when the HMI sent a command (see nextion_parser.h).
  bool poll(char* cmd, size_t cmdSize, bool* hasNumber, int32_t* number);

  void page(const char* name);
  void setText(const char* obj, const char* utf8Text, size_t maxChars = 0);
  void setVal(const char* obj, int32_t value);
  void setVisible(const char* obj, bool visible);
  void raw(const char* instruction);

  // Display health: asks the Nextion for its page number about once a second.
  void keepAlive();
  bool alive() const;

  // Which page is on the screen right now (nullptr = unknown page).
  // The ESP32 learns page numbers each time it opens a page itself.
  const char* currentPage() const;
  uint32_t pageChanges() const { return pageChanges_; }
  // Counts only changes REPORTED by the display (also the ones the HMI made by itself).
  uint32_t idChanges() const { return idChanges_; }
  void printPages() const;
  bool allPagesKnown() const;
  // Opens each known page once to learn its number, then returns to intro.
  bool learnPages();
  // True once after the display restarted (power glitch / loose wire).
  bool takeRestart();
  // Serial command "nxdebug": print every command sent + display errors.
  void setDebug(bool on);
  bool debug() const { return debug_; }

 private:
  void onPageId(uint8_t id);
  void send(const char* s);
  void ping();
  NextionParser parser_;
  int16_t currentId_ = -1;
  int8_t expecting_ = -1;  // index in the page table we just opened
  uint32_t pageChanges_ = 0;
  uint32_t idChanges_ = 0;
  bool restarted_ = false;
  bool debug_ = false;
  char lastCmd_[96] = "";
  // "sendme" requests and answers are numbered so a late answer is never
  // mistaken for the page we just opened.
  uint32_t pingsSent_ = 0;
  uint32_t repliesSeen_ = 0;
  uint32_t pageSeq_ = 0;  // number of the request sent right after our "page" command
  uint32_t lastRxMs_ = 0;
  uint32_t lastPingMs_ = 0;
  bool everRx_ = false;
};

// ----------------------------------------------------------------- GM65 ------
class BarcodeScanner {
 public:
  void begin();
  // Returns true when a complete, valid barcode was read.
  bool poll(char* out, size_t outSize);
  const char* status() const;
  void setBaud(uint32_t baud);  // change speed at runtime (Serial: scanbaud <n>)
  uint32_t baud() const { return baud_; }

 private:
  uint32_t baud_ = 0;
  char buf_[40];
  size_t len_ = 0;
  uint32_t lastByteMs_ = 0;
  uint32_t lastScanMs_ = 0;
  uint8_t badFrames_ = 0;
  uint32_t echoFrames_ = 0;        // Nextion data picked up by the scanner wire
  uint32_t lastEchoReportMs_ = 0;
  bool finish(char* out, size_t outSize);
};

// ---------------------------------------------------------------- Battery ----
class BatteryMonitor {
 public:
  void begin();
  void update();               // call often; samples every 2 s
  int32_t millivolts() const;  // battery voltage, -1 if not connected
  int16_t percent() const;     // 0..100, -1 if not connected

 private:
  static int16_t rawPercent(int32_t mv);
  int32_t mv_ = -1;
  int16_t pct_ = -1;  // percent shown on the screen (steady)
  uint32_t lastMs_ = 0;
};

extern NextionDisplay nextion;
extern BarcodeScanner scanner;
extern BatteryMonitor battery;
