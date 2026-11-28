// Unit tests for cart_core.h - run on your PC with:  pio test -e native
#include <unity.h>

#include "cart_core.h"

void setUp() {}
void tearDown() {}

static void test_add_and_total() {
  Cart c;
  int idx = -1;
  TEST_ASSERT_EQUAL(CartResult::Ok, c.add("4801", "Corn", 805, 1, &idx));
  TEST_ASSERT_EQUAL(0, idx);
  TEST_ASSERT_EQUAL(CartResult::Ok, c.add("4802", "Cheese", 1730, 2, &idx));
  TEST_ASSERT_EQUAL(805 + 3460, c.totalC());
  TEST_ASSERT_EQUAL(3, c.itemCount());
  // Same barcode again -> merged into the same line
  TEST_ASSERT_EQUAL(CartResult::Ok, c.add("4801", "Corn", 805, 1, &idx));
  TEST_ASSERT_EQUAL(0, idx);
  TEST_ASSERT_EQUAL(2, c.lineCount());
  TEST_ASSERT_EQUAL(2, c.line(0).qty);
}

static void test_budget_exact_100_allowed_over_blocked() {
  Cart c;
  c.setBudget(10000);  // P100.00
  TEST_ASSERT_EQUAL(CartResult::Ok, c.add("A1", "a", 5000, 2, nullptr));  // exactly 100%
  TEST_ASSERT_TRUE(c.atLimit());
  TEST_ASSERT_EQUAL(0, c.remainingC());
  TEST_ASSERT_EQUAL(CartResult::OverBudget, c.add("B1", "b", 1, 1, nullptr));
  TEST_ASSERT_EQUAL(10000, c.totalC());  // unchanged after blocked add
}

static void test_warning_85_percent() {
  Cart c;
  c.setBudget(10000);
  c.add("A1", "a", 8499, 1, nullptr);
  TEST_ASSERT_FALSE(c.atWarningLevel());
  c.add("B1", "b", 1, 1, nullptr);  // 8500 = 85%
  TEST_ASSERT_TRUE(c.atWarningLevel());
  TEST_ASSERT_EQUAL(85, c.percentUsed());
}

static void test_no_budget_never_blocks() {
  Cart c;
  TEST_ASSERT_FALSE(c.hasBudget());
  TEST_ASSERT_EQUAL(CartResult::Ok, c.add("A1", "a", 9000000, 99, nullptr));
  TEST_ASSERT_FALSE(c.atWarningLevel());
}

static void test_set_qty_and_remove() {
  Cart c;
  c.setBudget(5000);
  c.add("A1", "a", 1000, 1, nullptr);
  c.add("B1", "b", 500, 1, nullptr);
  TEST_ASSERT_EQUAL(CartResult::Ok, c.setQty(0, 3));          // 3000 + 500
  TEST_ASSERT_EQUAL(CartResult::OverBudget, c.setQty(0, 5));  // 5000 + 500 > 5000
  TEST_ASSERT_EQUAL(3, c.line(0).qty);
  TEST_ASSERT_EQUAL(2000, c.qtyDeltaC(0, 5));
  TEST_ASSERT_EQUAL(CartResult::Ok, c.setQty(0, 1));  // decreasing always OK
  TEST_ASSERT_EQUAL(CartResult::Ok, c.setQty(0, 0));  // 0 = remove
  TEST_ASSERT_EQUAL(1, c.lineCount());
  TEST_ASSERT_EQUAL_STRING("B1", c.line(0).barcode);
  TEST_ASSERT_EQUAL(CartResult::BadInput, c.remove(5));
}

static void test_cart_full_and_bad_input() {
  Cart c;
  char code[8];
  for (int i = 0; i < MAX_CART_LINES; i++) {
    snprintf(code, sizeof(code), "C%03d", i);
    TEST_ASSERT_EQUAL(CartResult::Ok, c.add(code, "x", 100, 1, nullptr));
  }
  TEST_ASSERT_EQUAL(CartResult::CartFull, c.add("NEW1", "x", 100, 1, nullptr));
  TEST_ASSERT_EQUAL(CartResult::Ok, c.add("C000", "x", 100, 1, nullptr));  // existing line ok
  TEST_ASSERT_EQUAL(CartResult::BadInput, c.add("", "x", 100, 1, nullptr));
  TEST_ASSERT_EQUAL(CartResult::BadInput, c.add("C001", "x", 100, MAX_QTY_PER_LINE, nullptr));
}

static void test_format_pesos() {
  char b[24];
  formatPesos(0, b, sizeof(b));
  TEST_ASSERT_EQUAL_STRING("0.00", b);
  formatPesos(805, b, sizeof(b));
  TEST_ASSERT_EQUAL_STRING("8.05", b);
  formatPesos(123456789, b, sizeof(b));
  TEST_ASSERT_EQUAL_STRING("1,234,567.89", b);
  formatPesos(-150, b, sizeof(b));
  TEST_ASSERT_EQUAL_STRING("-1.50", b);
}

static void test_parse_budget() {
  TEST_ASSERT_EQUAL(150000, parseBudgetPesos("1500"));
  TEST_ASSERT_EQUAL(0, parseBudgetPesos("0"));
  TEST_ASSERT_EQUAL(-1, parseBudgetPesos(""));
  TEST_ASSERT_EQUAL(-1, parseBudgetPesos("12a"));
  TEST_ASSERT_EQUAL(-1, parseBudgetPesos("99999999"));
  TEST_ASSERT_EQUAL(150050, parseBudgetPesos("1500.50"));
  TEST_ASSERT_EQUAL(150050, parseBudgetPesos("1500.5"));
  TEST_ASSERT_EQUAL(150000, parseBudgetPesos("1500."));
  TEST_ASSERT_EQUAL(-1, parseBudgetPesos("1.2.3"));
  TEST_ASSERT_EQUAL(-1, parseBudgetPesos("5.123"));
  TEST_ASSERT_EQUAL(-1, parseBudgetPesos("."));
}

static void test_parse_price_text() {
  TEST_ASSERT_EQUAL(805, parsePriceTextC("8.05"));
  TEST_ASSERT_EQUAL(850, parsePriceTextC("8.5"));
  TEST_ASSERT_EQUAL(800, parsePriceTextC("8"));
  TEST_ASSERT_EQUAL(123450, parsePriceTextC("1,234.50"));
  TEST_ASSERT_EQUAL(806, parsePriceTextC("8.055"));
  TEST_ASSERT_EQUAL(-1, parsePriceTextC("abc"));
  TEST_ASSERT_EQUAL(-1, parsePriceTextC(""));
}

static void test_barcode_and_key() {
  TEST_ASSERT_TRUE(isValidBarcode("4801688103719"));
  TEST_ASSERT_FALSE(isValidBarcode("12"));
  TEST_ASSERT_FALSE(isValidBarcode("48016 88"));
  char k[24];
  sanitizeKey("a.b/c#d", k, sizeof(k));
  TEST_ASSERT_EQUAL_STRING("a_b_c_d", k);
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_add_and_total);
  RUN_TEST(test_budget_exact_100_allowed_over_blocked);
  RUN_TEST(test_warning_85_percent);
  RUN_TEST(test_no_budget_never_blocks);
  RUN_TEST(test_set_qty_and_remove);
  RUN_TEST(test_cart_full_and_bad_input);
  RUN_TEST(test_format_pesos);
  RUN_TEST(test_parse_budget);
  RUN_TEST(test_parse_price_text);
  RUN_TEST(test_barcode_and_key);
  return UNITY_END();
}
