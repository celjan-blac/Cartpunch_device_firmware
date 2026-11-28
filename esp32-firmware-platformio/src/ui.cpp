#include "ui.h"

#include <ArduinoJson.h>
#include <stdarg.h>
#include <Preferences.h>

#include "cart_core.h"
#include "cloud.h"
#include "config.h"
#include "device_status.h"
#include "hardware.h"
#include "product_db.h"
#include "secrets.h"
#include "sd_backup.h"
#include "storage.h"

// =============================================================================
// Screen logic for the CartPunch V2 HMI (CartpunchmiV2.HMI)
// Page and component names must match docs/NEXTION_V2_BUILD_GUIDE.
// =============================================================================
namespace {

// ---- page names (exactly as in the HMI) ------------------------------------
const char* PG_SLASH = "slash";
const char* PG_GETSTART = "getstart";
const char* PG_BUDGET = "budget";
const char* PG_WAIT = "waiting";
const char* PG_SCAN = "scandetect";    // item scanned with the GM65
const char* PG_EDIT = "scandetect2";   // edit an item from the cart
const char* PG_SCANM = "scandetect3";  // item found with Manual Search
const char* PG_YELLOW = "yellowwarn";  // 85% warning
const char* PG_RED = "redwarn";        // over budget
const char* PG_CART = "viewcart";      // "Your Cart"
const char* PG_CART_EMPTY = "viewcart1";  // "Your Cart" when nothing is added yet
const char* PG_FINISH = "finalization";
const char* PG_REMIND = "reminder";    // shown after Confirm & Exit

enum class Page : uint8_t {
  Unknown, Slash, GetStart, Budget, Wait, Manual, Scan, Edit, ScanManual, Yellow, Red, Cart, Finish, Remind
};

enum class PendingKind : uint8_t { None, AddNew, SetQty };

// A change that was blocked by the budget limit, kept until the shopper picks
// "Edit Budget Amount" (then retried) or "Go to Cart" / "Cancel Item".
struct Pending {
  PendingKind kind = PendingKind::None;
  ProductRecord prod;
  uint16_t qty = 0;
  int line = -1;
  Page returnTo = Page::Scan;
  int32_t addC = 0;  // price increase that was blocked (shown on the red page)
};

const int ROWS_PER_PAGE = 2;   // item rows on "Your Cart" and "Finish Up"

Cart cart;
bool sessionActive = false;
char sessionId[32] = "";
uint32_t seq = 0;              // increases on every change (website sees order)
uint64_t startedEpochMs = 0;
bool warnShown = false;        // 85% warning already shown?
int currentLine = -1;          // item shown on scandetect / 2 / 3
uint8_t listOffset = 0;        // first item shown on the cart / finish lists
Page page = Page::Unknown;
Pending pending;
uint32_t lastActivityMs = 0;
bool inactivityWarned = false;
uint32_t deferredWaitAtMs = 0;
uint32_t seenProductsUpdated = 0;
bool lastOnline = false;
bool showRestoredMsg = false;
Preferences prefs;

// ------------------------------------------------------------------ helpers -
void showPage(const char* name, Page p) {
  nextion.page(name);
  page = p;
}

void money(int32_t c, char* buf, size_t n) { formatPesos(c, buf, n); }

// ---------------------------------------------------------------------------
// Offline receipt QR code (qr0 + tqrpage on the "thankyou2" page, both vscope global)
// ---------------------------------------------------------------------------
// The text is put INSIDE the QR code, so the shopper's phone camera shows the
// list with no internet, no web page and nothing sent to Firebase.
//
// RECEIPT_QR_MAX = how many bytes ONE QR page may hold. Keep it about 20 below
// qr0's txt_maxl in the Nextion Editor: txt_maxl 600 -> 580 (about 6-7 items
// per page). If your editor only allows 192, use 180 (1 item per page).
// Each line break \r counts as 2 bytes.
#ifndef RECEIPT_QR_MAX
#define RECEIPT_QR_MAX 580
#endif
size_t receiptQrMax = RECEIPT_QR_MAX;  // a variable so the tests can change it

// Copy a product name as plain ASCII that is safe inside a Nextion string:
// quotes and backslashes removed, accents -> '?', at most maxChars letters.
size_t receiptName(const char* in, char* out, size_t maxChars) {
  size_t j = 0;
  for (size_t i = 0; in[i] && j < maxChars; i++) {
    uint8_t c = (uint8_t)in[i];
    if (c >= 0x80) {  // UTF-8 letter (n with tilde, etc.)
      while (((uint8_t)in[i + 1] & 0xC0) == 0x80) i++;
      c = '?';
    }
    if (c == '"' || c == '\\' || c < 0x20) continue;
    if (c == ' ' && (j == 0 || out[j - 1] == ' ')) continue;  // no double spaces
    out[j++] = (char)c;
  }
  // Name was cut: end at the last whole word if that keeps most of it
  // ("Piattos Cheese Fla" -> "Piattos Cheese").
  bool more = false;
  for (size_t i = 0, k = 0; in[i]; i++) {
    if (k++ >= j) { more = true; break; }
  }
  if (more && j == maxChars) {
    size_t sp = j;
    while (sp > 0 && out[sp - 1] != ' ') sp--;
    if (sp > 0 && sp - 1 >= (maxChars * 6) / 10) j = sp - 1;
  }
  while (j > 0 && out[j - 1] == ' ') j--;
  out[j] = '\0';
  return j;
}

// Multi-page receipt. Every item is shown in this layout; when they don't all
// fit in one QR code, the receipt is split into numbered pages that the
// shopper scans one after another (Next / Prev buttons on the thankyou2 page):
//
//   CARTPUNCH SHOPPING SUMMARY
//   Session: cart01-000027
//   Page 1 of 3                      (only when there is more than one page)
//
//   Item: SUPER CRUNCH CHEESE RING 370GX12
//   1x PHP 120.25 = PHP 120.25
//
//   Item: OISHI RIBBED CRCKLNGS SLT&VINGR 90GX30
//   1x PHP 25.15 = PHP 25.15
//
//   TOTAL: PHP 181.45               (on every page, for the WHOLE cart)
//   BUDGET: PHP 500.00
//   REMAINING: PHP 318.55
//
// The pages are prepared at "Confirm & Exit" (before the cart is cleared) and
// kept in memory until RESET_SESSION.
const int QR_ITEM_LEN = 112;
char qrSession[32] = "";
char qrItem[MAX_CART_LINES][QR_ITEM_LEN];  // one ready-made block per product
int qrItemCount = 0;
char qrFoot[128] = "";
int qrPageStart[MAX_CART_LINES + 2];  // first item of each page
int qrPages = 0;
int qrPage = 0;  // page shown now (0 = first)

// Worst-case header size, so the page numbers never push a page over the limit.
size_t qrHeaderMax() {
  return strlen("CARTPUNCH SHOPPING SUMMARY\\rSession: \\rPage 99 of 99\\r\\r") + strlen(qrSession);
}

// Turn the cart into item blocks + footer and split them into pages.
void prepareReceiptPages() {
  snprintf(qrSession, sizeof(qrSession), "%s", sessionId);
  char tot[24], bud[24], rem[24];
  money(cart.totalC(), tot, sizeof(tot));
  if (cart.hasBudget()) {
    money(cart.budgetC(), bud, sizeof(bud));
    money(cart.remainingC(), rem, sizeof(rem));
    snprintf(qrFoot, sizeof(qrFoot), "TOTAL: PHP %s\\rBUDGET: PHP %s\\rREMAINING: PHP %s", tot, bud, rem);
  } else {
    snprintf(qrFoot, sizeof(qrFoot), "TOTAL: PHP %s", tot);
  }
  const size_t fixed = qrHeaderMax() + strlen(qrFoot);
  qrItemCount = cart.lineCount();

  // Longest names (up to 40 letters) with which ONE item fits on a page.
  char nm[64], unit[24], sub[24];
  for (size_t L = 40; L >= 6; L--) {
    bool fits = true;
    for (int i = 0; i < qrItemCount; i++) {
      const CartLine& l = cart.line(i);
      receiptName(l.name, nm, L);
      money(l.unitC, unit, sizeof(unit));
      money(cart.lineSubtotalC(i), sub, sizeof(sub));
      int n = snprintf(qrItem[i], QR_ITEM_LEN, "Item: %s\\r%ux PHP %s = PHP %s\\r\\r", nm, l.qty, unit, sub);
      if (n < 0 || n >= QR_ITEM_LEN || fixed + (size_t)n > receiptQrMax) fits = false;
    }
    if (fits || L == 6) break;
  }

  // Fill each page with as many items as fit (at least one).
  qrPages = 0;
  int i = 0;
  do {
    qrPageStart[qrPages++] = i;
    size_t used = fixed;
    int onPage = 0;
    while (i < qrItemCount && (onPage == 0 || used + strlen(qrItem[i]) <= receiptQrMax)) {
      used += strlen(qrItem[i]);
      i++;
      onPage++;
    }
  } while (i < qrItemCount && qrPages <= MAX_CART_LINES);
  qrPageStart[qrPages] = qrItemCount;
  qrPage = 0;
}

// Text of page p (0-based). Returns its size in bytes.
size_t renderReceiptPage(int p, char* out, size_t outSize) {
  if (qrPages == 0 || p < 0 || p >= qrPages) {
    if (outSize) out[0] = '\0';
    return 0;
  }
  size_t j = snprintf(out, outSize, "CARTPUNCH SHOPPING SUMMARY\\rSession: %s\\r", qrSession);
  if (qrPages > 1) j += snprintf(out + j, outSize - j, "Page %d of %d\\r", p + 1, qrPages);
  j += snprintf(out + j, outSize - j, "\\r");
  for (int i = qrPageStart[p]; i < qrPageStart[p + 1] && j < outSize; i++)
    j += snprintf(out + j, outSize - j, "%s", qrItem[i]);
  if (j < outSize) j += snprintf(out + j, outSize - j, "%s", qrFoot);
  return j < outSize ? j : outSize - 1;
}

// Build the receipt and return page 1 (used by the tests).
size_t buildReceipt(char* out, size_t outSize) {
  prepareReceiptPages();
  return renderReceiptPage(0, out, outSize);
}

// Show the current page in thankyou2.qr0 and "1 / 3" in thankyou2.tqrpage.
// Both must be vscope = global (they are filled while reminder is showing).
void sendReceiptPage() {
  static char r[1024];
  static char c[1100];
  renderReceiptPage(qrPage, r, sizeof(r));
  snprintf(c, sizeof(c), "thankyou2.qr0.txt=\"%s\"", r);
  nextion.raw(c);
  if (qrPages > 1) snprintf(c, sizeof(c), "thankyou2.tqrpage.txt=\"%d / %d\"", qrPage + 1, qrPages);
  else snprintf(c, sizeof(c), "thankyou2.tqrpage.txt=\"\"");
  nextion.raw(c);
}

void sendReceiptQr() {
  prepareReceiptPages();
  sendReceiptPage();
}

void clearReceipt() {
  qrPages = 0;
  qrItemCount = 0;
  qrPage = 0;
  nextion.raw("thankyou2.qr0.txt=\"\"");  // next shopper must not see the old receipt
  nextion.raw("thankyou2.tqrpage.txt=\"\"");
}

// "tremain" on scandetect / 2 / 3 and finalization: just the amount
// ("1,234.50" - the page picture already prints the peso sign before it)
// when a budget is set, and EMPTY when there is no budget.
void sendRemaining() {
  char b[24] = "";
  if (cart.hasBudget()) money(cart.remainingC(), b, sizeof(b));
  nextion.setText("tremain", b);
}

// "tmsg" message line on the waiting / manual pages
void setMsg(const char* text, bool warn = false) {
  nextion.raw(warn ? "tmsg.pco=63488" : "tmsg.pco=0");  // red / black
  nextion.setText("tmsg", text);
}

void markActivity() {
  lastActivityMs = millis();
  if (inactivityWarned) {
    inactivityWarned = false;
    if (page == Page::Wait) setMsg("");
  }
}

// Header "TOTAL BUDGET: P ____" on every page comes from the global g_bud
// (whole pesos). The HMI timer copies it into each page's t0.
void sendBudgetGlobal() {
  char c[24];
  snprintf(c, sizeof(c), "g_bud=%ld", (long)(cart.hasBudget() ? cart.budgetC() / 100 : 0));
  nextion.raw(c);
}

const char* warnLevel() {
  if (!cart.hasBudget()) return "none";
  if (cart.atLimit()) return "limit";
  if (cart.atWarningLevel()) return "warning";
  return "ok";
}

// ---------------------------------------------------------- JSON snapshots --
void addItemsJson(JsonObject items) {
  for (uint8_t i = 0; i < cart.lineCount(); i++) {
    const CartLine& l = cart.line(i);
    char key[24];
    sanitizeKey(l.barcode, key, sizeof(key));
    JsonObject it = items[key].to<JsonObject>();
    it["barcode"] = l.barcode;
    it["name"] = l.name;
    it["priceC"] = l.unitC;
    it["qty"] = l.qty;
    it["subtotalC"] = cart.lineSubtotalC(i);
    it["order"] = i;
  }
}

void fillSummaryJson(JsonDocument& doc) {
  doc["sessionId"] = sessionId;
  doc["deviceId"] = DEVICE_ID;
  doc["deviceName"] = DEVICE_NAME;
  doc["budgetC"] = cart.budgetC();
  doc["hasBudget"] = cart.hasBudget();
  doc["totalC"] = cart.totalC();
  doc["remainingC"] = cart.remainingC();
  doc["percentUsed"] = cart.percentUsed();
  doc["warnLevel"] = warnLevel();
  doc["itemCount"] = cart.itemCount();
  doc["lineCount"] = cart.lineCount();
  doc["seq"] = seq;
  if (startedEpochMs) doc["startedAt"] = startedEpochMs;
  addItemsJson(doc["items"].to<JsonObject>());
}

// Local file /session.json (compact, used for recovery after restart)
String localSessionJson() {
  JsonDocument doc;
  doc["v"] = 1;
  doc["id"] = sessionId;
  doc["seq"] = seq;
  doc["budgetC"] = cart.budgetC();
  doc["warnShown"] = warnShown;
  doc["startedAt"] = startedEpochMs;
  JsonArray lines = doc["lines"].to<JsonArray>();
  for (uint8_t i = 0; i < cart.lineCount(); i++) {
    const CartLine& l = cart.line(i);
    JsonArray a = lines.add<JsonArray>();
    a.add(l.barcode);
    a.add(l.name);
    a.add(l.unitC);
    a.add(l.qty);
  }
  String s;
  serializeJson(doc, s);
  return s;
}

void publishCurrent() {
  JsonDocument doc;
  if (sessionActive) {
    doc["active"] = true;
    doc["status"] = "shopping";
    fillSummaryJson(doc);
  } else {
    doc["active"] = false;
    doc["status"] = "idle";
    doc["deviceId"] = DEVICE_ID;
    doc["lastSessionId"] = sessionId;
    doc["seq"] = seq;
  }
  doc["updatedAt"][".sv"] = "timestamp";
  String s;
  serializeJson(doc, s);
  cloudPublishSession(s);
}

// Save locally FIRST (works offline), then hand the snapshot to the cloud task.
void sessionChanged() {
  seq++;
  if (!storageSaveSession(localSessionJson())) storageLog("WARNING: could not save session file");
  publishCurrent();
}

// --------------------------------------------------------------- sessions ---
void startSession(int32_t budgetC) {
  uint32_t n = prefs.getUInt("sessCtr", 0) + 1;
  prefs.putUInt("sessCtr", n);
  snprintf(sessionId, sizeof(sessionId), "%s-%06lu", DEVICE_ID, (unsigned long)n);
  cart.clear();
  cart.setBudget(budgetC);
  sessionActive = true;
  seq = 0;
  warnShown = false;
  currentLine = -1;
  listOffset = 0;
  pending.kind = PendingKind::None;
  startedEpochMs = cloudEpochMs();
  storageLog("session %s started, budget %ld", sessionId, (long)budgetC);
  sessionChanged();
}

// Close the session safely: write it to the upload queue BEFORE clearing.
void closeSession(const char* reason) {
  if (!sessionActive) return;
  JsonDocument doc;
  fillSummaryJson(doc);
  doc["active"] = false;
  doc["status"] = "closed";
  doc["closedReason"] = reason;
  uint64_t now = cloudEpochMs();
  if (now) doc["closedAt"] = now;  // real clock time (if known)
  doc["uploadedAt"][".sv"] = "timestamp";
  String s;
  serializeJson(doc, s);
  if (!storageQueueAdd(sessionId, s)) {
    // Could not save: keep the session instead of losing it.
    storageLog("ERROR: could not queue session %s - NOT clearing it", sessionId);
    return;
  }
  cloudNotifyQueue();
  sdBackupSession(sessionId, s);  // permanent copy on the microSD card (if inserted)
  storageLog("session %s closed (%s), total %ld", sessionId, reason, (long)cart.totalC());
  sessionActive = false;
  cart.clear();
  pending.kind = PendingKind::None;
  currentLine = -1;
  warnShown = false;
  storageDeleteSession();
  seq++;
  publishCurrent();
}

bool restoreSession() {
  String s;
  if (!storageLoadSession(s)) return false;
  JsonDocument doc;
  if (deserializeJson(doc, s) || doc["v"] != 1 || !doc["id"].is<const char*>()) {
    storageLog("session file damaged - kept as /session.bad");
    storageSetAsideSession();  // keep it for inspection, never upload it
    return false;
  }
  cpCopy(sessionId, sizeof(sessionId), doc["id"].as<const char*>());
  seq = doc["seq"] | 0;
  warnShown = doc["warnShown"] | false;
  startedEpochMs = doc["startedAt"] | 0ULL;
  cart.clear();
  cart.setBudget(doc["budgetC"] | 0);
  for (JsonArrayConst a : doc["lines"].as<JsonArrayConst>()) {
    cart.restoreLine(a[0] | "", a[1] | "", a[2] | -1, a[3] | 0);
  }
  sessionActive = true;
  storageLog("restored session %s (%u lines)", sessionId, cart.lineCount());
  return true;
}

// ------------------------------------------------------------------ pages ---
void showWait(const char* msg = nullptr, bool warn = false) {
  showPage(PG_WAIT, Page::Wait);
  if (msg) {
    setMsg(msg, warn);
  } else {
    CloudStatus c = cloudGetStatus();
    setMsg((c.wifi && c.internet) ? "" : "Offline - cart still works");
  }
}

// scandetect / scandetect2 / scandetect3 share these component names
void fillItemFields(int line) {
  const CartLine& l = cart.line(line);
  nextion.setText("tname", l.name, NEXTION_NAME_MAX_CHARS);
  nextion.setVal("xprice", l.unitC);
  nextion.setVal("nqty", l.qty);
  nextion.setVal("xsub", cart.lineSubtotalC(line));
  nextion.setVal("n1", l.qty);  // the small qty number beside "Subtotal:"
  sendRemaining();              // budget left, updated after every + / -
}

Page lastScanPage = Page::Scan;  // scandetect (scanner) or scandetect3 (manual)

void showScan(int line, Page which) {
  if (line < 0 || line >= cart.lineCount()) {
    showWait();
    return;
  }
  if (which != Page::ScanManual) which = Page::Scan;
  bool samePage = (page == which && currentLine == line);
  currentLine = line;
  lastScanPage = which;
  if (!samePage) showPage(which == Page::ScanManual ? PG_SCANM : PG_SCAN, which);
  fillItemFields(line);
}

void showEdit(int line) {
  if (line < 0 || line >= cart.lineCount()) return;
  currentLine = line;
  showPage(PG_EDIT, Page::Edit);
  fillItemFields(line);
}

void clampOffset() {
  uint8_t n = cart.lineCount();
  if (n == 0) listOffset = 0;
  if (listOffset >= n && n > 0) listOffset = ((n - 1) / ROWS_PER_PAGE) * ROWS_PER_PAGE;
  listOffset = (listOffset / ROWS_PER_PAGE) * ROWS_PER_PAGE;
}

void fillPaging() {
  uint8_t n = cart.lineCount();
  int pages = n == 0 ? 1 : (n + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE;
  int cur = listOffset / ROWS_PER_PAGE + 1;
  char b[16];
  snprintf(b, sizeof(b), "%d / %d", cur, pages);
  nextion.setText("tpage", b);
  nextion.setVisible("tpage", pages > 1);
  nextion.setVisible("tprev", cur > 1);
  nextion.setVisible("tnext", cur < pages);
}

// "Your Cart" (viewcart)
void fillCart() {
  clampOffset();
  char b[40], m[24];
  if (cart.hasBudget()) {
    money(cart.budgetC(), m, sizeof(m));
    nextion.setText("tsetbud", m);
    money(cart.remainingC(), m, sizeof(m));
    nextion.setText("tremain", m);
  } else {
    nextion.setText("tsetbud", "No budget");
    nextion.setText("tremain", "--");
  }
  snprintf(b, sizeof(b), "Total (%u item%s)", cart.itemCount(), cart.itemCount() == 1 ? "" : "s");
  nextion.setText("tcount", b);
  nextion.setVal("ncount", cart.itemCount());  // number inside the picture's "Total (_ items)"
  nextion.setVal("xtotal", cart.totalC());
  nextion.setVisible("tempty", cart.lineCount() == 0);
  for (int r = 0; r < ROWS_PER_PAGE; r++) {
    int i = listOffset + r;
    char tn[12], nq[12], xp[12], mr[12], md[12];
    snprintf(tn, sizeof(tn), "tname%d", r);
    snprintf(nq, sizeof(nq), "nqty%d", r);
    snprintf(xp, sizeof(xp), "xprice%d", r);
    snprintf(mr, sizeof(mr), "mrow%d", r);
    snprintf(md, sizeof(md), "mdel%d", r);
    bool show = i < cart.lineCount();
    if (show) {
      const CartLine& l = cart.line(i);
      nextion.setText(tn, l.name, NEXTION_NAME_MAX_CHARS);
      nextion.setVal(nq, l.qty);
      nextion.setVal(xp, l.unitC);
    }
    nextion.setVisible(tn, show);
    nextion.setVisible(nq, show);
    nextion.setVisible(xp, show);
    nextion.setVisible(mr, show);
    nextion.setVisible(md, show);
  }
  fillPaging();
}

void showCart() {
  if (cart.lineCount() == 0) {  // empty cart has its own page (viewcart1)
    listOffset = 0;
    showPage(PG_CART_EMPTY, Page::Cart);
    fillCart();  // budget / remaining / total 0 (rows simply don't exist there)
    return;
  }
  showPage(PG_CART, Page::Cart);
  fillCart();
}

// "Finish Up" (finalization)
void fillFinish() {
  clampOffset();
  char m[24];
  nextion.setVal("xbill", cart.totalC());
  sendRemaining();
  for (int r = 0; r < ROWS_PER_PAGE; r++) {
    int i = listOffset + r;
    char tn[12], nq[12], tp[12], xs[12];
    snprintf(tn, sizeof(tn), "tname%d", r);
    snprintf(nq, sizeof(nq), "nqty%d", r);
    snprintf(tp, sizeof(tp), "tprice%d", r);
    snprintf(xs, sizeof(xs), "xsub%d", r);
    bool show = i < cart.lineCount();
    if (show) {
      const CartLine& l = cart.line(i);
      money(l.unitC, m, sizeof(m));
      nextion.setText(tn, l.name, NEXTION_NAME_MAX_CHARS);
      nextion.setVal(nq, l.qty);
      nextion.setText(tp, m);
      nextion.setVal(xs, cart.lineSubtotalC(i));
    }
    nextion.setVisible(tn, show);
    nextion.setVisible(nq, show);
    nextion.setVisible(tp, show);
    nextion.setVisible(xs, show);
  }
  fillPaging();
}

void showFinish() {
  showPage(PG_FINISH, Page::Finish);
  fillFinish();
}

void showRed(int32_t addC) {
  showPage(PG_RED, Page::Red);
  nextion.setVal("xbud", cart.budgetC());
  nextion.setVal("xcur", cart.totalC());
  nextion.setVal("xadd", addC);
  nextion.setVal("xnew", cart.totalC() + addC);
  storageLog("budget limit: blocked +%ld", (long)addC);
}

// After a successful change: show the 85% warning once when it is crossed.
bool maybeShowYellow() {
  if (!cart.atWarningLevel()) {
    warnShown = false;  // dropped below 85% again -> may warn again later
    return false;
  }
  if (warnShown) return false;
  warnShown = true;
  showPage(PG_YELLOW, Page::Yellow);
  return true;
}

void showAfterChange(Page target) {
  if (maybeShowYellow()) return;
  if (target == Page::Cart) showCart();
  else if (target == Page::Edit) showEdit(currentLine);
  else showScan(currentLine, target);
}

// ----------------------------------------------------------- cart actions ---
void tryAddProduct(const ProductRecord& p, uint16_t qty, Page target) {
  int line = -1;
  CartResult r = cart.add(p.barcode, p.name, p.priceC, qty, &line);
  if (r == CartResult::OverBudget) {
    pending.kind = PendingKind::AddNew;
    pending.prod = p;
    pending.qty = qty;
    pending.returnTo = target;
    pending.addC = p.priceC * qty;
    showRed(pending.addC);
    return;
  }
  if (r == CartResult::CartFull) {
    showWait("Cart list is full", true);
    return;
  }
  if (r != CartResult::Ok) {
    showWait("Maximum quantity reached", true);
    return;
  }
  currentLine = line;
  sessionChanged();
  showAfterChange(target);
}

void trySetQty(int line, uint16_t qty, Page returnTo) {
  if (line < 0 || line >= cart.lineCount()) return;
  int32_t delta = cart.qtyDeltaC(line, qty);
  CartResult r = cart.setQty(line, qty);
  if (r == CartResult::OverBudget) {
    pending.kind = PendingKind::SetQty;
    pending.line = line;
    pending.qty = qty;
    pending.returnTo = returnTo;
    pending.addC = delta;
    showRed(pending.addC);
    return;
  }
  if (r != CartResult::Ok) {  // invalid qty: put the screen back as it was
    if (returnTo == Page::Cart) showCart();
    else showScan(line, returnTo);
    return;
  }
  currentLine = line;
  sessionChanged();
  showAfterChange(returnTo);
}

// After "Edit Budget Amount" + a new budget: try the blocked change again.
void retryPending() {
  Pending p = pending;
  pending.kind = PendingKind::None;
  if (p.kind == PendingKind::AddNew) tryAddProduct(p.prod, p.qty, p.returnTo);
  else if (p.kind == PendingKind::SetQty) trySetQty(p.line, p.qty, p.returnTo);
}

void cancelPendingToCart() {
  pending.kind = PendingKind::None;  // the blocked item is NOT added
  showCart();
}

// A blocked (over-budget) item is still waiting for the shopper's choice.
// Returns true if the new scan / search must wait. While the shopper is typing
// a new budget it is simply ignored; anywhere else the red page is shown again,
// so the cart never looks "stuck" without a reason on the screen.
bool pendingBlocksScan() {
  if (pending.kind == PendingKind::None) return false;
  if (page == Page::Budget) {
    Serial.println("[UI] scan ignored: finish the new budget first");
  } else {
    Serial.println("[UI] scan ignored: an over-budget item is waiting - showing the red page again");
    showRed(pending.addC);
  }
  return true;
}

void handleCode(const char* code, bool fromManual) {
  if (!sessionActive) {  // no shopping session yet
    ProductRecord known;
    if (isValidBarcode(code) && productDb.findByBarcode(code, &known)) {
      Serial.printf("[UI] scan %s: no session yet - showing 'Set a budget / Skip'\n", code);
      showPage(PG_GETSTART, Page::GetStart);  // a real product: show the start choices
    } else {
      Serial.printf("[UI] scan %s ignored (no session, unknown code)\n", code);
    }
    return;
  }
  if (pendingBlocksScan()) return;
  ProductRecord p;
  if (!isValidBarcode(code) || !productDb.findByBarcode(code, &p)) {
    storageLog("barcode not found: %s", code);
    if (fromManual) {
      nextion.setText("tinput", "");
      setMsg("Item not found - try again", true);
    } else {
      showWait(productDb.ok() ? "Item not found" : "No product list yet", true);
    }
    return;
  }
  Serial.printf("[UI] found %s  %s  %ld centavos\n", p.barcode, p.name, (long)p.priceC);
  tryAddProduct(p, 1, fromManual ? Page::ScanManual : Page::Scan);
}

void handleName(const char* text) {
  if (!sessionActive) {
    showPage(PG_GETSTART, Page::GetStart);
    return;
  }
  if (pendingBlocksScan()) return;
  ProductRecord p;
  if (!productDb.findByName(text, &p)) {
    setMsg("No product with that name", true);
    return;
  }
  Serial.printf("[UI] found by name: %s  %s\n", p.barcode, p.name);
  tryAddProduct(p, 1, Page::ScanManual);
}

void handleBudget(const char* arg) {
  int32_t budgetC = parseBudgetPesos(arg);
  if (budgetC < 0) {
    nextion.setText("tinput", "");
    return;
  }
  if (!sessionActive) {
    startSession(budgetC);
    sendBudgetGlobal();
    showWait();
    return;
  }
  // Editing the budget of the running session (from the red page).
  if (budgetC > 0 && budgetC < cart.totalC()) {
    // Lower than what is already in the cart: put the smallest budget that
    // works into the box, so the shopper sees why and can just tap Confirm.
    char minB[16];
    snprintf(minB, sizeof(minB), "%ld", (long)((cart.totalC() + 99) / 100));
    nextion.setText("tinput", minB);
    Serial.printf("[UI] budget below the cart total - suggesting %s\n", minB);
    return;
  }
  cart.setBudget(budgetC);
  if (!cart.atWarningLevel()) warnShown = false;
  sessionChanged();
  sendBudgetGlobal();
  if (pending.kind != PendingKind::None) retryPending();
  else showWait();
}

void handleDeleteRow(int row) {
  int i = listOffset + row;
  if (i < 0 || i >= cart.lineCount()) return;
  cart.remove(i);
  if (!cart.atWarningLevel()) warnShown = false;
  sessionChanged();
  showCart();
}

// ---------------------------------------------------------- command router --
void handleCommand(const char* cmd, bool hasNum, int32_t num) {
  Serial.printf("[NX] %s", cmd);
  if (hasNum) Serial.printf(" %ld", (long)num);
  Serial.println();
  markActivity();

  if (!strcmp(cmd, "TOUCH")) return;

  // The shopper left the red page some other way (e.g. View Cart or Back):
  // treat it like "Cancel Item" - the blocked item is NOT added - so the cart
  // can never stay blocked in the background.
  if (pending.kind != PendingKind::None && strncmp(cmd, "BUDGET", 6) != 0 &&
      strncmp(cmd, "SEARCH_", 7) != 0 && strcmp(cmd, "ADJUST_BUDGET") != 0 &&
      strcmp(cmd, "CART_ADJUST") != 0 && strcmp(cmd, "CANCEL_ITEM") != 0 &&
      strcmp(cmd, "CANCEL_PENDING") != 0) {
    pending.kind = PendingKind::None;
    storageLog("blocked item dropped (left the red page with %s)", cmd);
  }

  if (!strncmp(cmd, "BUDGET:", 7)) return handleBudget(cmd + 7);
  if (!strcmp(cmd, "BUDGET_BACK")) {  // "<-" on the budget page
    if (sessionActive) {
      pending.kind = PendingKind::None;
      showWait();
    } else {
      showPage(PG_GETSTART, Page::GetStart);
    }
    return;
  }
  if (!strncmp(cmd, "SEARCH_SKU:", 11)) {
    page = Page::Manual;
    return handleCode(cmd + 11, true);
  }
  if (!strncmp(cmd, "SEARCH_NAME:", 12)) {
    page = Page::Manual;
    return handleName(cmd + 12);
  }

  // "HOME" (e.g. the CartPunch logo on every page): always a way out.
  if (!strcmp(cmd, "HOME")) {
    pending.kind = PendingKind::None;
    if (sessionActive) showWait();
    else showPage(PG_GETSTART, Page::GetStart);
    return;
  }
  // A shopping button pressed while no session is running (e.g. after the
  // 3-minute timeout): go back to the start choices instead of doing nothing.
  if (!sessionActive && (!strcmp(cmd, "VIEW_CART") || !strcmp(cmd, "LOCK_CART") ||
                         !strcmp(cmd, "BACK_WAIT") || !strcmp(cmd, "QTY_ADD") ||
                         !strcmp(cmd, "QTY_SUB") || !strcmp(cmd, "UPDATE_QTY:") ||
                         !strncmp(cmd, "EDIT_ITEM:", 10) || !strncmp(cmd, "DEL_ITEM:", 9) ||
                         !strcmp(cmd, "REMOVE_ITEM") || !strcmp(cmd, "CLOSE_WARN") ||
                         !strcmp(cmd, "CART_ADJUST") || !strcmp(cmd, "CANCEL_ITEM") ||
                         !strcmp(cmd, "ADJUST_BUDGET"))) {
    Serial.printf("[UI] %s: no session running - showing 'Set a budget / Skip'\n", cmd);
    showPage(PG_GETSTART, Page::GetStart);
    return;
  }

  bool haveLine = currentLine >= 0 && currentLine < cart.lineCount();
  if (!strcmp(cmd, "QTY_ADD")) {
    if (haveLine) trySetQty(currentLine, cart.line(currentLine).qty + 1, lastScanPage);
    else showCart();  // the item is gone (e.g. after a restart): show the cart
    return;
  }
  if (!strcmp(cmd, "QTY_SUB")) {
    if (!haveLine) showCart();
    else if (cart.line(currentLine).qty > 1)
      trySetQty(currentLine, cart.line(currentLine).qty - 1, lastScanPage);
    return;
  }
  if (!strcmp(cmd, "UPDATE_QTY:")) {  // "Update Cart" on scandetect2
    if (hasNum && num >= 1 && num <= MAX_QTY_PER_LINE && haveLine)
      trySetQty(currentLine, (uint16_t)num, Page::Cart);
    else showCart();
    return;
  }
  if (!strcmp(cmd, "REMOVE_ITEM")) {
    if (haveLine) {
      cart.remove(currentLine);
      if (!cart.atWarningLevel()) warnShown = false;
      currentLine = -1;
      sessionChanged();
    }
    showCart();
    return;
  }
  if (!strncmp(cmd, "EDIT_ITEM:", 10)) {
    int i = listOffset + atoi(cmd + 10);
    if (i < cart.lineCount()) showEdit(i);
    else showCart();  // empty row tapped: stay on (refresh) the cart
    return;
  }
  if (!strncmp(cmd, "DEL_ITEM:", 9)) return handleDeleteRow(atoi(cmd + 9));
  if (!strcmp(cmd, "PREV_PAGE") || !strcmp(cmd, "NEXT_PAGE")) {
    if (cmd[0] == 'P') listOffset = listOffset >= ROWS_PER_PAGE ? listOffset - ROWS_PER_PAGE : 0;
    else if (listOffset + ROWS_PER_PAGE < cart.lineCount()) listOffset += ROWS_PER_PAGE;
    if (page == Page::Finish) fillFinish();
    else fillCart();
    return;
  }
  if (!strcmp(cmd, "VIEW_CART")) {
    listOffset = 0;
    return showCart();
  }
  if (!strcmp(cmd, "LOCK_CART")) {
    listOffset = 0;
    return showFinish();
  }
  if (!strcmp(cmd, "BACK_WAIT")) return showWait();
  if (!strcmp(cmd, "CONFIRM_EXIT")) {
    if (sessionActive) sendReceiptQr();  // build it BEFORE the cart is cleared
    closeSession("completed");
    sendBudgetGlobal();
    showPage(PG_REMIND, Page::Remind);  // reminder -> thankyou -> (Scan QR) thankyou2 -> slash
    return;
  }
  if (!strcmp(cmd, "RESET_SESSION")) {
    closeSession("completed");  // does nothing if already closed
    clearReceipt();  // next shopper must not see the old receipt
    sendBudgetGlobal();
    page = Page::Slash;
    return;
  }
  if (!strcmp(cmd, "QR_NEXT") || !strcmp(cmd, "QR_PREV")) {  // thankyou2 page buttons
    if (qrPages > 1) {
      qrPage = cmd[3] == 'N' ? (qrPage + 1) % qrPages : (qrPage + qrPages - 1) % qrPages;
      sendReceiptPage();
    }
    return;
  }
  if (!strcmp(cmd, "CLOSE_WARN")) return showWait();  // yellow "Close"
  // red page buttons
  if (!strcmp(cmd, "ADJUST_BUDGET")) {
    showPage(PG_BUDGET, Page::Budget);  // the blocked item stays saved
    return;
  }
  if (!strcmp(cmd, "CART_ADJUST") || !strcmp(cmd, "CANCEL_ITEM") || !strcmp(cmd, "CANCEL_PENDING"))
    return cancelPendingToCart();
  if (!strcmp(cmd, "ADMIN_SYNC")) {
    cloudRequestProductSync();
    storageLog("product sync requested from the screen");
    return;
  }
  Serial.printf("[UI] unknown command: %s\n", cmd);
}

// --------------------------------------------------------------- timers -----
void checkInactivity() {
  uint32_t idle = millis() - lastActivityMs;
  if (!sessionActive) return;
  if (idle > INACTIVITY_WARNING_MS && !inactivityWarned) {
    inactivityWarned = true;
    if (page != Page::Wait) showWait();
    setMsg("Still there? Tap the screen", true);
  }
  if (idle > INACTIVITY_TIMEOUT_MS) {
    closeSession("timeout");  // saved to the queue first
    if (!sessionActive) {
      sendBudgetGlobal();
      showPage(PG_SLASH, Page::Slash);
      inactivityWarned = false;
    }
  }
}

}  // namespace

// ============================================================ public API ====
void uiBegin() {
  prefs.begin("cartpunch", false);
  lastActivityMs = millis();
  seenProductsUpdated = cloudGetStatus().productsUpdated;
  if (restoreSession()) {
    publishCurrent();
    // The Nextion needs ~1 s to boot: show the restored cart a bit later.
    showRestoredMsg = true;
    deferredWaitAtMs = millis() + 1500;
  } else {
    publishCurrent();  // tell the website this cart is idle
  }
  sendBudgetGlobal();
}

void uiLoop() {
  char cmd[NextionParser::MAX_LEN];
  bool hasNum;
  int32_t num;
  if (nextion.poll(cmd, sizeof(cmd), &hasNum, &num)) handleCommand(cmd, hasNum, num);

  char code[32];
  if (scanner.poll(code, sizeof(code))) {
    Serial.printf("[SCAN] %s\n", code);
    markActivity();
    handleCode(code, false);
  }

  if (deferredWaitAtMs && (int32_t)(millis() - deferredWaitAtMs) >= 0) {
    deferredWaitAtMs = 0;
    sendBudgetGlobal();
    showWait(showRestoredMsg ? "Session restored" : nullptr);
    showRestoredMsg = false;
  }

  // The display restarted (loose power wire): it is back on the slash page,
  // but the shopping session is still here -> put it back on the screen.
  if (nextion.takeRestart()) {
    storageLog("display restarted");
    if (sessionActive) {
      showRestoredMsg = true;
      deferredWaitAtMs = millis() + 600;
    } else {
      page = Page::Slash;
    }
  }

  checkInactivity();

  CloudStatus c = cloudGetStatus();
  if (c.productsUpdated != seenProductsUpdated) {
    seenProductsUpdated = c.productsUpdated;
    if (page == Page::Wait) setMsg("Product list updated");
  }
  bool online = c.wifi && c.internet;
  if (online != lastOnline) {
    lastOnline = online;
    if (page == Page::Wait && !inactivityWarned) setMsg(online ? "" : "Offline - cart still works");
  }

  // Status bar + header budget: the HMI timer on each page shows these
  // global variables. Sent when they change and every 5 s (a restarted
  // screen gets them again).
  static int16_t sentPct = -2;
  static int8_t sentNet = -1;
  static uint32_t lastStatusPushMs = 0;
  int16_t pct = battery.percent();
  if (pct != sentPct || (int8_t)online != sentNet || millis() - lastStatusPushMs > 5000) {
    char c2[24];
    snprintf(c2, sizeof(c2), "bat_pct=%d", pct);  // -1 = not measured
    nextion.raw(c2);
    nextion.raw(online ? "net_on=1" : "net_on=0");
    sendBudgetGlobal();
    // Also update the page that is showing RIGHT NOW (most pages only read
    // bat_pct / net_on when they open), so every page shows the same, current
    // values. Pages without these components simply ignore it.
    if (pct != sentPct) {
      char t[32];
      if (pct < 0) {
        nextion.raw("tbat.txt=\"--\"");
        nextion.raw("jbat.val=0");
      } else {
        snprintf(t, sizeof(t), "tbat.txt=\"%d%%\"", pct);
        nextion.raw(t);
        snprintf(t, sizeof(t), "jbat.val=%d", pct);
        nextion.raw(t);
        if (pct <= BATTERY_LOW_PERCENT) nextion.raw("tbat.pco=63488");  // red when low
      }
    }
    if ((int8_t)online != sentNet) {
      nextion.raw(online ? "tnet.txt=\"ONLINE\"" : "tnet.txt=\"OFFLINE\"");
      nextion.raw(online ? "tnet.pco=1355" : "tnet.pco=63488");
    }
    sentPct = pct;
    sentNet = online;
    lastStatusPushMs = millis();
  }

  // Shared status for the cloud heartbeat
  static uint32_t lastStatusMs = 0;
  if (millis() - lastStatusMs > 1000) {
    lastStatusMs = millis();
    DeviceStatus s;
    cpCopy(s.scanner, sizeof(s.scanner), scanner.status());
    cpCopy(s.display, sizeof(s.display), nextion.alive() ? "Ready" : "No Response");
    cpCopy(s.cartStatus, sizeof(s.cartStatus), sessionActive ? "In Use" : "Available");
    s.batteryMv = battery.millivolts();
    s.batteryPct = battery.percent();
    s.productCount = productDb.count();
    cpCopy(s.dbStatus, sizeof(s.dbStatus), productDb.ok() ? "OK" : "Empty");
    cpCopy(s.sessionId, sizeof(s.sessionId), sessionActive ? sessionId : "");
    const char* problem = "";
    if (!storageOk()) problem = "Storage error";
    else if (!productDb.ok()) problem = "No product list";
    else if (!nextion.alive()) problem = "Display not responding";
    else if (strcmp(scanner.status(), "Suspected Issue") == 0) problem = "Scanner issue";
    else if (s.batteryPct >= 0 && s.batteryPct <= BATTERY_LOW_PERCENT) problem = "Low battery";
    cpCopy(s.message, sizeof(s.message), problem);
    bool error = !storageOk() || !productDb.ok() || !nextion.alive();
    cpCopy(s.system, sizeof(s.system), error ? "Error" : "Working");
    deviceStatusSet(s);
  }
}

void uiSimulateScan(const char* barcode) {
  markActivity();
  handleCode(barcode, false);
}

void uiSimulateNextion(const char* command) { handleCommand(command, false, 0); }

void uiSetStatusFont(int font) {
  (void)font;  // V2 HMI draws the status bar itself (timer + bat_pct/net_on)
  Serial.println("Not needed with the V2 HMI: the status bar is built into the HMI.");
}

void uiPrintState() {
  char t[24], b[24];
  money(cart.totalC(), t, sizeof(t));
  money(cart.budgetC(), b, sizeof(b));
  Serial.printf("Session: %s  active=%d  budget=%s  total=%s  used=%u%%  lines=%u  items=%u\n",
                sessionId, sessionActive, b, t, cart.percentUsed(), cart.lineCount(), cart.itemCount());
  for (uint8_t i = 0; i < cart.lineCount(); i++) {
    const CartLine& l = cart.line(i);
    money(cart.lineSubtotalC(i), t, sizeof(t));
    Serial.printf("  %u. %s  %s  x%u  = %s\n", i, l.barcode, l.name, l.qty, t);
  }
}
