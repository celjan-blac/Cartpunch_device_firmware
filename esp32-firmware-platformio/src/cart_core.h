// =============================================================================
// CartPunch - cart and budget math (pure C++, no Arduino code)
// =============================================================================
// ALL money is stored as whole CENTAVOS in 32-bit integers.
//   P 12.50  ->  1250
// No float/double is used anywhere in the budget calculation, so totals can
// never drift by rounding errors.
//
// This file has no hardware code, so it is unit-tested on a PC:
//   pio test -e native
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "config.h"

struct CartLine {
  char barcode[24];
  char name[64];
  int32_t unitC;  // price of ONE piece in centavos
  uint16_t qty;
};

enum class CartResult : uint8_t {
  Ok,
  OverBudget,  // change would make total > budget
  CartFull,    // MAX_CART_LINES different products already
  BadInput,    // invalid qty/price/index
};

// Copy a C string safely (always NUL-terminated).
inline void cpCopy(char* dst, size_t dstSize, const char* src) {
  if (dstSize == 0) return;
  if (!src) src = "";
  strncpy(dst, src, dstSize - 1);
  dst[dstSize - 1] = '\0';
}

class Cart {
 public:
  Cart() { clear(); }

  // Remove all items and the budget.
  void clear() {
    count_ = 0;
    budgetC_ = 0;
    memset(lines_, 0, sizeof(lines_));
  }

  // 0 means "no budget" (shopper pressed "No, skip for now").
  void setBudget(int32_t budgetC) { budgetC_ = budgetC < 0 ? 0 : budgetC; }
  int32_t budgetC() const { return budgetC_; }
  bool hasBudget() const { return budgetC_ > 0; }

  uint8_t lineCount() const { return count_; }
  const CartLine& line(uint8_t i) const { return lines_[i]; }

  int32_t lineSubtotalC(uint8_t i) const {
    return lines_[i].unitC * (int32_t)lines_[i].qty;
  }

  int32_t totalC() const {
    int32_t t = 0;
    for (uint8_t i = 0; i < count_; i++) t += lineSubtotalC(i);
    return t;
  }

  // Remaining budget (can be negative only if the budget was lowered).
  int32_t remainingC() const { return hasBudget() ? budgetC_ - totalC() : 0; }

  // Total number of pieces (2 x Coke + 1 x Bread = 3).
  uint16_t itemCount() const {
    uint16_t n = 0;
    for (uint8_t i = 0; i < count_; i++) n += lines_[i].qty;
    return n;
  }

  // Would adding `deltaC` centavos go over the budget?
  // Reaching EXACTLY 100% is allowed; going above is blocked.
  bool wouldExceed(int32_t deltaC) const {
    if (!hasBudget() || deltaC <= 0) return false;
    return (int64_t)totalC() + deltaC > (int64_t)budgetC_;
  }

  // Has spending reached the warning level (85%)?
  bool atWarningLevel() const {
    if (!hasBudget()) return false;
    return (int64_t)totalC() * 100 >= (int64_t)budgetC_ * BUDGET_WARN_PERCENT;
  }

  // Has spending reached 100%?
  bool atLimit() const { return hasBudget() && totalC() >= budgetC_; }

  // Whole-number percent of the budget used (0 if no budget).
  uint16_t percentUsed() const {
    if (!hasBudget()) return 0;
    int64_t p = (int64_t)totalC() * 100 / budgetC_;
    return p > 999 ? 999 : (uint16_t)p;
  }

  int findLine(const char* barcode) const {
    for (uint8_t i = 0; i < count_; i++)
      if (strcmp(lines_[i].barcode, barcode) == 0) return i;
    return -1;
  }

  // Add `qty` pieces of a product. If it is already in the cart the
  // quantity is increased. On success *lineOut is the line index.
  CartResult add(const char* barcode, const char* name, int32_t unitC,
                 uint16_t qty, int* lineOut) {
    if (!barcode || !barcode[0] || unitC < 0 || qty == 0) return CartResult::BadInput;
    int idx = findLine(barcode);
    if (idx >= 0) {
      if (lines_[idx].qty + qty > MAX_QTY_PER_LINE) return CartResult::BadInput;
    } else if (count_ >= MAX_CART_LINES) {
      return CartResult::CartFull;
    }
    if (wouldExceed(unitC * (int32_t)qty)) return CartResult::OverBudget;

    if (idx < 0) {
      idx = count_++;
      CartLine& l = lines_[idx];
      cpCopy(l.barcode, sizeof(l.barcode), barcode);
      cpCopy(l.name, sizeof(l.name), name);
      l.unitC = unitC;
      l.qty = qty;
    } else {
      lines_[idx].qty += qty;
    }
    if (lineOut) *lineOut = idx;
    return CartResult::Ok;
  }

  // Change the quantity of one line. qty 0 removes the line.
  CartResult setQty(uint8_t i, uint16_t qty) {
    if (i >= count_ || qty > MAX_QTY_PER_LINE) return CartResult::BadInput;
    if (qty == 0) {
      remove(i);
      return CartResult::Ok;
    }
    int32_t delta = lines_[i].unitC * ((int32_t)qty - (int32_t)lines_[i].qty);
    if (wouldExceed(delta)) return CartResult::OverBudget;
    lines_[i].qty = qty;
    return CartResult::Ok;
  }

  // Price change caused by setting line i to qty (for the red warning page).
  int32_t qtyDeltaC(uint8_t i, uint16_t qty) const {
    if (i >= count_) return 0;
    return lines_[i].unitC * ((int32_t)qty - (int32_t)lines_[i].qty);
  }

  CartResult remove(uint8_t i) {
    if (i >= count_) return CartResult::BadInput;
    for (uint8_t j = i; j + 1 < count_; j++) lines_[j] = lines_[j + 1];
    count_--;
    memset(&lines_[count_], 0, sizeof(CartLine));
    return CartResult::Ok;
  }

  // Used when restoring a saved session after a restart. Skips invalid lines.
  bool restoreLine(const char* barcode, const char* name, int32_t unitC, uint16_t qty) {
    if (count_ >= MAX_CART_LINES || !barcode || !barcode[0] || unitC < 0 || qty == 0 ||
        qty > MAX_QTY_PER_LINE || findLine(barcode) >= 0)
      return false;
    CartLine& l = lines_[count_++];
    cpCopy(l.barcode, sizeof(l.barcode), barcode);
    cpCopy(l.name, sizeof(l.name), name);
    l.unitC = unitC;
    l.qty = qty;
    return true;
  }

 private:
  CartLine lines_[MAX_CART_LINES];
  uint8_t count_;
  int32_t budgetC_;
};

// -----------------------------------------------------------------------------
// Money helpers
// -----------------------------------------------------------------------------

// 123456 centavos -> "1,234.56"
inline void formatPesos(int32_t centavos, char* out, size_t outSize) {
  bool neg = centavos < 0;
  uint32_t v = neg ? (uint32_t)(-(int64_t)centavos) : (uint32_t)centavos;
  uint32_t pesos = v / 100, cents = v % 100;
  char digits[16];
  snprintf(digits, sizeof(digits), "%lu", (unsigned long)pesos);
  char grouped[24];
  size_t n = strlen(digits), g = 0;
  for (size_t i = 0; i < n; i++) {
    grouped[g++] = digits[i];
    size_t left = n - i - 1;
    if (left > 0 && left % 3 == 0) grouped[g++] = ',';
  }
  grouped[g] = '\0';
  snprintf(out, outSize, "%s%s.%02lu", neg ? "-" : "", grouped, (unsigned long)cents);
}

// Parse a budget typed on the keypad ("1500" or "1500.50") into centavos.
// Returns -1 if the text is not a valid amount (e.g. "1.2.3" or "5.123").
inline int32_t parseBudgetPesos(const char* s) {
  if (!s) return -1;
  while (*s == ' ') s++;
  if (!*s) return -1;
  int64_t pesos = 0;
  int cents = 0, decimals = 0;
  bool dot = false, digits = false;
  for (; *s; s++) {
    if (*s == ' ' || *s == '\r') continue;
    if (*s == '.') {
      if (dot) return -1;  // two dots
      dot = true;
      continue;
    }
    if (*s < '0' || *s > '9') return -1;
    digits = true;
    if (!dot) {
      pesos = pesos * 10 + (*s - '0');
      if (pesos > MAX_BUDGET_PESOS) return -1;
    } else {
      if (++decimals > 2) return -1;  // centavos have 2 digits at most
      cents = cents * 10 + (*s - '0');
    }
  }
  if (!digits) return -1;
  if (decimals == 1) cents *= 10;
  return (int32_t)(pesos * 100 + cents);
}

// Convert a price that Firebase stores as text ("8.05", "8", "8.5") into
// centavos WITHOUT floating point. Returns -1 if invalid.
inline int32_t parsePriceTextC(const char* s) {
  if (!s) return -1;
  while (*s == ' ') s++;
  if (*s == '\0') return -1;
  int64_t pesos = 0;
  int cents = 0, centDigits = 0;
  bool dot = false, any = false;
  for (; *s; s++) {
    if (*s >= '0' && *s <= '9') {
      any = true;
      if (!dot) {
        pesos = pesos * 10 + (*s - '0');
        if (pesos > 10000000) return -1;
      } else if (centDigits < 2) {
        cents = cents * 10 + (*s - '0');
        centDigits++;
      } else if (centDigits == 2) {
        if (*s >= '5') cents++;  // round the 3rd decimal
        centDigits++;
      }
    } else if (*s == '.' && !dot) {
      dot = true;
    } else if (*s == ',' && !dot) {
      continue;  // "1,234.50"
    } else if (*s == ' ') {
      continue;
    } else {
      return -1;
    }
  }
  if (!any) return -1;
  if (centDigits == 1) cents *= 10;
  return (int32_t)(pesos * 100 + cents);
}

// Firebase / JSON keys cannot contain . $ # [ ] /  - replace them with '_'.
inline void sanitizeKey(const char* in, char* out, size_t outSize) {
  size_t j = 0;
  for (size_t i = 0; in[i] && j + 1 < outSize; i++) {
    char c = in[i];
    if (c == '.' || c == '$' || c == '#' || c == '[' || c == ']' || c == '/' || c < 0x20)
      c = '_';
    out[j++] = c;
  }
  out[j] = '\0';
}

// A barcode must be 3..23 printable characters with no spaces at the ends.
inline bool isValidBarcode(const char* s) {
  size_t n = strlen(s);
  if (n < 3 || n > 23) return false;
  for (size_t i = 0; i < n; i++)
    if ((unsigned char)s[i] < 0x21 || (unsigned char)s[i] > 0x7E) return false;
  return true;
}
