#include "hardware.h"

#include <Preferences.h>
#include <driver/gpio.h>

#include "cart_core.h"
#include "config.h"

NextionDisplay nextion;
BarcodeScanner scanner;
BatteryMonitor battery;

// Nextion on UART2, GM65 on UART1 (UART0 = USB Serial Monitor)
static HardwareSerial& NX = Serial2;
static HardwareSerial& SC = Serial1;

// =============================================================== Nextion ====

// Pages the firmware opens itself. Their page numbers are learned at runtime
// (and saved), so the ESP32 can recognize them when the HMI opens them.
static const char* const kPages[] = {"slash", "waiting", "scandetect", "scandetect2", "scandetect3",
                                     "yellowwarn", "redwarn", "viewcart", "finalization"};
static const int kPageCount = sizeof(kPages) / sizeof(kPages[0]);
static int16_t g_pageIds[kPageCount];
static Preferences g_nxPrefs;

static void loadPageIds() {
  g_nxPrefs.begin("nxpages3", false);  // V2 HMI page names
  for (int i = 0; i < kPageCount; i++) g_pageIds[i] = g_nxPrefs.getShort(kPages[i], -1);
}

static const char* codeMeaning(uint8_t c) {
  switch (c) {
    case 0x00: return "invalid instruction";
    case 0x02: return "invalid component id";
    case 0x03: return "invalid page id / page name";
    case 0x04: return "invalid picture id";
    case 0x05: return "invalid font id";
    case 0x1A: return "invalid component/variable NAME";
    case 0x1B: return "invalid operation";
    case 0x1C: return "assignment failed (text too long?)";
    case 0x1E: return "wrong number of parameters";
    case 0x23: return "name too long";
    case 0x24: return "display input buffer overflow";
    default: return "?";
  }
}

void NextionDisplay::begin() {
  loadPageIds();
  NX.begin(NEXTION_BAUD, SERIAL_8N1, PIN_NEXTION_RX, PIN_NEXTION_TX);
  // Clear anything half-sent while the display was booting.
  NX.write(0xFF);
  NX.write(0xFF);
  NX.write(0xFF);
  raw("bkcmd=0");  // don't send success/failure codes for every command
  lastPingMs_ = millis();
  ping();          // display answers with its page number -> proves it is alive
}

void NextionDisplay::setDebug(bool on) {
  debug_ = on;
  raw(on ? "bkcmd=2" : "bkcmd=0");  // 2 = report failed commands
}

void NextionDisplay::send(const char* s) {
  NX.print(s);
  NX.write(0xFF);
  NX.write(0xFF);
  NX.write(0xFF);
  strncpy(lastCmd_, s, sizeof(lastCmd_) - 1);
  lastCmd_[sizeof(lastCmd_) - 1] = '\0';
  if (debug_ && strcmp(s, "sendme") != 0) Serial.printf("[NX>] %s\n", s);
}

void NextionDisplay::ping() {
  send("sendme");
  pingsSent_++;
}

bool NextionDisplay::poll(char* cmd, size_t cmdSize, bool* hasNumber, int32_t* number) {
  while (NX.available()) {
    uint8_t b = (uint8_t)NX.read();
    lastRxMs_ = millis();
    everRx_ = true;
    if (debug_) {  // show every byte the display sends, in hex
      static uint32_t lastHexMs = 0;
      if (millis() - lastHexMs > 50) Serial.print("\n[NX<]");
      lastHexMs = millis();
      Serial.printf(" %02X", b);
    }
    bool ready = parser_.feed(b, lastRxMs_);
    uint8_t pid;
    if (parser_.takePageId(&pid)) {
      if (debug_) Serial.printf("\n[NX] display says: page id %u\n", pid);
      onPageId(pid);
    }
    uint8_t code;
    if (parser_.takeCode(&code) && debug_)
      Serial.printf("[NX!] display error 0x%02X (%s) - last command: %s\n", code, codeMeaning(code), lastCmd_);
    if (parser_.takeRestart()) {
      restarted_ = true;
      currentId_ = -1;  // back on the start page
      expecting_ = -1;
      repliesSeen_ = pingsSent_;  // forget unanswered requests
    }
    if (ready) {
      strncpy(cmd, parser_.command(), cmdSize - 1);
      cmd[cmdSize - 1] = '\0';
      *hasNumber = parser_.hasNumber();
      *number = parser_.number();
      uint8_t pending;
      if (parser_.takePending(&pending)) parser_.feed(pending, lastRxMs_);
      return true;
    }
  }
  return false;
}

void NextionDisplay::raw(const char* instruction) { send(instruction); }

void NextionDisplay::page(const char* name) {
  char c[48];
  snprintf(c, sizeof(c), "page %s", name);
  send(c);
  // Ask which number this page has, so we can recognize it later.
  expecting_ = -1;
  for (int i = 0; i < kPageCount; i++)
    if (strcmp(kPages[i], name) == 0) expecting_ = i;
  ping();
  pageSeq_ = pingsSent_;  // only the answer to THIS request belongs to the new page
  lastPingMs_ = millis();
  pageChanges_++;  // a reloaded page erases the status bar: redraw it
}

void NextionDisplay::onPageId(uint8_t id) {
  uint32_t replyNo = ++repliesSeen_;
  if (replyNo > pingsSent_) repliesSeen_ = replyNo = pingsSent_;  // resync
  if (replyNo < pageSeq_) return;  // late answer from before our page change: ignore
  if (expecting_ >= 0 && replyNo == pageSeq_) {
    if (g_pageIds[expecting_] != id) {
      // another page had this number before? forget it (HMI was changed)
      for (int i = 0; i < kPageCount; i++)
        if (g_pageIds[i] == id && i != expecting_) {
          g_pageIds[i] = -1;
          g_nxPrefs.putShort(kPages[i], -1);
        }
      g_pageIds[expecting_] = id;
      g_nxPrefs.putShort(kPages[expecting_], id);
    }
    expecting_ = -1;
  }
  if (id != currentId_) {
    currentId_ = id;
    pageChanges_++;
    idChanges_++;
  }
}

bool NextionDisplay::takeRestart() {
  bool r = restarted_;
  restarted_ = false;
  return r;
}

bool NextionDisplay::allPagesKnown() const {
  for (int i = 0; i < kPageCount; i++)
    if (g_pageIds[i] < 0) return false;
  return true;
}

bool NextionDisplay::learnPages() {
  Serial.println("[NX] learning page numbers (screen will flash briefly)...");
  // let any old answers arrive first and forget them
  uint32_t t0 = millis();
  while (millis() - t0 < 300) {
    while (NX.available()) {
      uint8_t b = (uint8_t)NX.read();
      parser_.feed(b, millis());
      uint8_t x;
      parser_.takePageId(&x);
      parser_.takeCode(&x);
    }
    delay(5);
  }
  repliesSeen_ = pingsSent_;
  bool ok = true;
  for (int i = 0; i < kPageCount; i++) {
    page(kPages[i]);
    t0 = millis();
    bool got = false;
    while (!got && millis() - t0 < 800) {
      while (NX.available()) {
        uint8_t b = (uint8_t)NX.read();
        lastRxMs_ = millis();
        everRx_ = true;
        parser_.feed(b, lastRxMs_);
        uint8_t pid;
        if (parser_.takePageId(&pid)) {
          onPageId(pid);
          if (repliesSeen_ >= pageSeq_) got = true;
        }
      }
      delay(5);
    }
    if (!got) ok = false;
  }
  page("slash");
  Serial.printf("[NX] page learning %s\n", ok ? "done" : "incomplete (display not answering?)");
  printPages();
  return ok;
}

const char* NextionDisplay::currentPage() const {
  if (currentId_ < 0) return nullptr;
  for (int i = 0; i < kPageCount; i++)
    if (g_pageIds[i] == currentId_) return kPages[i];
  return nullptr;
}

void NextionDisplay::printPages() const {
  Serial.printf("Current page id: %d (%s)\n", currentId_, currentPage() ? currentPage() : "unknown");
  for (int i = 0; i < kPageCount; i++) Serial.printf("  %-12s id %d\n", kPages[i], g_pageIds[i]);
}

// Your HMI font is ISO-8859-1. Convert UTF-8 text (from Firebase) to it and
// replace characters that would break the Nextion command (" and \).
void NextionDisplay::setText(const char* obj, const char* s, size_t maxChars) {
  char out[160];
  size_t j = 0, chars = 0;
  const size_t limit = maxChars ? maxChars : sizeof(out) - 1;
  for (size_t i = 0; s[i] && j < sizeof(out) - 1; i++) {
    uint8_t c = (uint8_t)s[i];
    char o;
    if (c < 0x80) {
      o = (c == '"') ? '\'' : (c == '\\') ? '/' : (c < 0x20 ? ' ' : (char)c);
    } else if ((c == 0xC2 || c == 0xC3) && ((uint8_t)s[i + 1] & 0xC0) == 0x80) {
      uint8_t cp = (uint8_t)(((c & 0x03) << 6) | ((uint8_t)s[i + 1] & 0x3F));
      o = (cp >= 0xA0) ? (char)cp : '?';
      i++;
    } else {
      while (((uint8_t)s[i + 1] & 0xC0) == 0x80) i++;
      o = '?';
    }
    if (chars >= limit) {
      if (limit > 3 && j >= 3) out[j - 1] = out[j - 2] = out[j - 3] = '.';
      break;
    }
    out[j++] = o;
    chars++;
  }
  out[j] = '\0';
  char c[200];
  snprintf(c, sizeof(c), "%s.txt=\"%s\"", obj, out);
  send(c);
}

void NextionDisplay::setVal(const char* obj, int32_t value) {
  char c[64];
  snprintf(c, sizeof(c), "%s.val=%ld", obj, (long)value);
  send(c);
}

void NextionDisplay::setVisible(const char* obj, bool visible) {
  char c[64];
  snprintf(c, sizeof(c), "vis %s,%d", obj, visible ? 1 : 0);
  send(c);
}

void NextionDisplay::keepAlive() {
  // about once a second: tells us if the display is alive AND which page is shown
  if (millis() - lastPingMs_ > 900) {
    lastPingMs_ = millis();
    if (pingsSent_ - repliesSeen_ > 5) repliesSeen_ = pingsSent_;  // answers got lost
    ping();
  }
}

bool NextionDisplay::alive() const { return everRx_ && (millis() - lastRxMs_ < 30000); }

// ================================================================ GM65 ======

void BarcodeScanner::begin() { setBaud(SCANNER_BAUD); }

void BarcodeScanner::setBaud(uint32_t baud) {
  if (baud_) SC.end();
  baud_ = baud;
  SC.begin(baud_, SERIAL_8N1, PIN_SCANNER_RX, PIN_SCANNER_TX);
  // Keep the receive pin HIGH (idle) when no scanner is driving it. Without
  // this, a loose or swapped wire leaves the pin "floating" and it picks up
  // the Nextion's data from nearby wires (shows as "ignored invalid data").
  gpio_pullup_en((gpio_num_t)PIN_SCANNER_RX);
  len_ = 0;
  badFrames_ = 0;
}

bool BarcodeScanner::finish(char* out, size_t outSize) {
  buf_[len_] = '\0';
  // trim spaces at both ends
  char* p = buf_;
  while (*p == ' ') p++;
  size_t n = strlen(p);
  while (n > 0 && p[n - 1] == ' ') p[--n] = '\0';
  len_ = 0;
  if (n == 0) return false;
  // Nextion commands end with FF FF FF; a barcode never contains 0xFF. Such
  // frames are the display's data leaking into the scanner wire (crosstalk):
  // drop them quietly and only report how many once a minute.
  // Real barcodes are plain letters/digits (yours are all digits). Anything
  // with other bytes, or without a single digit, is wire noise.
  bool noise = memchr(p, 0xFF, n) != nullptr;
  bool digit = false;
  for (size_t i = 0; i < n && !noise; i++) {
    uint8_t c = (uint8_t)p[i];
    if (c >= '0' && c <= '9') digit = true;
    else if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '.' || c == '/'))
      noise = true;
  }
  if (!digit || n < 4) noise = true;
  if (noise) {
    echoFrames_++;
    if (millis() - lastEchoReportMs_ > 60000UL) {
      lastEchoReportMs_ = millis();
      Serial.printf("[SCAN] ignored %lu display echo(es) on the scanner wire (crosstalk - keep the "
                    "scanner and Nextion wires apart). Scans still work.\n",
                    (unsigned long)echoFrames_);
      echoFrames_ = 0;
    }
    return false;
  }
  if (!isValidBarcode(p)) {
    badFrames_++;
    Serial.printf("[SCAN] ignored invalid data (%u bytes) at %lu baud:", (unsigned)n,
                  (unsigned long)baud_);
    for (size_t i = 0; i < n; i++) Serial.printf(" %02X", (uint8_t)p[i]);
    Serial.println();
    if (badFrames_ == 3)
      Serial.println("[SCAN] Hint: wrong speed? Try: scanbaud 115200  (or 57600, 38400, 19200, 9600)");
    return false;
  }
  badFrames_ = 0;
  lastScanMs_ = millis();
  strncpy(out, p, outSize - 1);
  out[outSize - 1] = '\0';
  return true;
}

// The GM65 sends the barcode followed by CR (and/or LF). If its suffix was
// switched off, a pause of 80 ms after the last character also ends the code.
bool BarcodeScanner::poll(char* out, size_t outSize) {
  while (SC.available()) {
    uint8_t c = (uint8_t)SC.read();
    lastByteMs_ = millis();
    if (c == '\r' || c == '\n') {
      if (len_ > 0 && finish(out, outSize)) return true;
      continue;
    }
    if (len_ < sizeof(buf_) - 1) {
      buf_[len_++] = (char)c;
    } else {
      len_ = 0;  // way too long: garbage
      badFrames_++;
    }
  }
  if (len_ > 0 && millis() - lastByteMs_ > 80) return finish(out, outSize);
  return false;
}

const char* BarcodeScanner::status() const {
  if (badFrames_ >= 3) return "Suspected Issue";
  if (lastScanMs_ && millis() - lastScanMs_ < 5000) return "Scan Received";
  return "Ready";
}

// ============================================================== Battery =====

void BatteryMonitor::begin() {
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_BATTERY_ADC, ADC_11db);
  pinMode(PIN_BATTERY_ADC, INPUT);
  lastMs_ = 0;
  update();
}

void BatteryMonitor::update() {
  if (lastMs_ && millis() - lastMs_ < 2000) return;
  lastMs_ = millis();
  // 32 quick readings; throw away the 8 lowest and 8 highest (Wi-Fi bursts and
  // the screen make short dips), average the middle 16.
  uint16_t r[32];
  for (int i = 0; i < 32; i++) r[i] = analogReadMilliVolts(PIN_BATTERY_ADC);
  for (int i = 1; i < 32; i++) {  // small insertion sort
    uint16_t v = r[i];
    int j = i - 1;
    while (j >= 0 && r[j] > v) { r[j + 1] = r[j]; j--; }
    r[j + 1] = v;
  }
  uint32_t sum = 0;
  for (int i = 8; i < 24; i++) sum += r[i];
  int32_t pinMv = (int32_t)(sum / 16);
  if (pinMv < 400) {  // below ~1.6 V battery: divider not connected
    mv_ = -1;
    pct_ = -1;
    return;
  }
  int32_t batMv = (int32_t)((int64_t)pinMv *
                            (BATTERY_DIVIDER_TOP_OHMS + BATTERY_DIVIDER_BOTTOM_OHMS) /
                            BATTERY_DIVIDER_BOTTOM_OHMS);
  // A 2S pack below 5.0 V cannot be powering the cart: the reading comes from
  // an unconnected (floating) D34 pin or wrong wiring -> treat as "not measured".
  if (batMv < 5000) {
    mv_ = -1;
    pct_ = -1;
    return;
  }
  // Slow average (about 30 s) so load changes don't move the number around.
  mv_ = (mv_ < 0) ? batMv : (mv_ * 15 + batMv) / 16;

  // The shown percent only moves when the change is real: down by 2 or more,
  // or up by 5 or more (charging). Small ups and downs are ignored.
  int16_t p = rawPercent(mv_);
  if (pct_ < 0 || p <= pct_ - 2 || p >= pct_ + 5) pct_ = p;
}

int16_t BatteryMonitor::rawPercent(int32_t mv) {
  // 2S lithium-ion discharge curve (pack voltage in mV -> percent)
  static const int32_t v[] = {6600, 6800, 7000, 7200, 7400, 7600, 7800, 8000, 8200, 8400};
  static const int16_t pc[] = {0, 5, 10, 20, 35, 50, 65, 80, 90, 100};
  if (mv <= v[0]) return 0;
  if (mv >= v[9]) return 100;
  for (int i = 1; i < 10; i++)
    if (mv <= v[i])
      return (int16_t)(pc[i - 1] + (int32_t)(pc[i] - pc[i - 1]) * (mv - v[i - 1]) / (v[i] - v[i - 1]));
  return 100;
}

int32_t BatteryMonitor::millivolts() const { return mv_; }

int16_t BatteryMonitor::percent() const { return pct_; }
