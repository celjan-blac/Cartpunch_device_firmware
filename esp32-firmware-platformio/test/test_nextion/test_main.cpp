// Unit tests for nextion_parser.h - run with:  pio test -e native
#include <unity.h>

#include <string>
#include <vector>

#include "nextion_parser.h"

void setUp() {}
void tearDown() {}

struct Got {
  std::string cmd;
  bool hasNum;
  int32_t num;
};

static std::vector<Got> run(const std::vector<uint8_t>& bytes) {
  NextionParser p;
  std::vector<Got> out;
  uint32_t t = 1000;
  for (uint8_t b : bytes) {
    bool ready = p.feed(b, t++);
    while (ready) {
      out.push_back({p.command(), p.hasNumber(), p.number()});
      uint8_t pb;
      ready = p.takePending(&pb) ? p.feed(pb, t) : false;
    }
  }
  return out;
}

static void push(std::vector<uint8_t>& v, const char* s) {
  while (*s) v.push_back((uint8_t)*s++);
}

static void test_simple_commands() {
  std::vector<uint8_t> v;
  push(v, "BUDGET:1500\nVIEW_CART\n");
  auto g = run(v);
  TEST_ASSERT_EQUAL(2, g.size());
  TEST_ASSERT_EQUAL_STRING("BUDGET:1500", g[0].cmd.c_str());
  TEST_ASSERT_EQUAL_STRING("VIEW_CART", g[1].cmd.c_str());
  TEST_ASSERT_FALSE(g[0].hasNum);
}

static void test_startup_binary_is_skipped() {
  std::vector<uint8_t> v = {0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0x88, 0xFF, 0xFF, 0xFF,
                            0x1A, 0xFF, 0xFF, 0xFF, 0x66, 0x0A, 0xFF, 0xFF, 0xFF};
  push(v, "TOUCH\n");
  auto g = run(v);
  TEST_ASSERT_EQUAL(1, g.size());
  TEST_ASSERT_EQUAL_STRING("TOUCH", g[0].cmd.c_str());
}

static void test_update_qty_binary_value_10() {
  std::vector<uint8_t> v;
  push(v, "UPDATE_QTY:");
  v.insert(v.end(), {0x0A, 0x00, 0x00, 0x00, '\n'});  // qty 10 = 0x0A !
  push(v, "VIEW_CART\n");
  auto g = run(v);
  TEST_ASSERT_EQUAL(2, g.size());
  TEST_ASSERT_EQUAL_STRING("UPDATE_QTY:", g[0].cmd.c_str());
  TEST_ASSERT_TRUE(g[0].hasNum);
  TEST_ASSERT_EQUAL(10, g[0].num);
  TEST_ASSERT_EQUAL_STRING("VIEW_CART", g[1].cmd.c_str());
}

static void test_update_qty_without_newline() {
  std::vector<uint8_t> v;
  push(v, "UPDATE_QTY:");
  v.insert(v.end(), {0x03, 0x00, 0x00, 0x00});
  push(v, "TOUCH\n");
  auto g = run(v);
  TEST_ASSERT_EQUAL(2, g.size());
  TEST_ASSERT_EQUAL(3, g[0].num);
  TEST_ASSERT_EQUAL_STRING("TOUCH", g[1].cmd.c_str());
}

static void test_text_with_spaces_and_timeout() {
  NextionParser p;
  const char* s = "SEARCH_NA";
  uint32_t t = 0;
  while (*s) p.feed((uint8_t)*s++, t++);
  // long pause -> partial message dropped
  t += 1000;
  const char* s2 = "SEARCH_NAME:great taste\n";
  bool ready = false;
  while (*s2) ready = p.feed((uint8_t)*s2++, t++);
  TEST_ASSERT_TRUE(ready);
  TEST_ASSERT_EQUAL_STRING("SEARCH_NAME:great taste", p.command());
}

static void test_page_id_reply() {
  NextionParser p;
  uint32_t t = 0;
  uint8_t seq[] = {0x66, 0x0A, 0xFF, 0xFF, 0xFF};  // page 10 (0x0A looks like newline!)
  for (uint8_t b : seq) TEST_ASSERT_FALSE(p.feed(b, t++));
  uint8_t id = 0;
  TEST_ASSERT_TRUE(p.takePageId(&id));
  TEST_ASSERT_EQUAL(10, id);
  TEST_ASSERT_FALSE(p.takePageId(&id));
  const char* s = "TOUCH\n";
  bool ready = false;
  while (*s) ready = p.feed((uint8_t)*s++, t++);
  TEST_ASSERT_TRUE(ready);
  TEST_ASSERT_EQUAL_STRING("TOUCH", p.command());
}

static void test_display_restart_detected() {
  NextionParser p;
  uint32_t t = 0;
  uint8_t seq[] = {0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0x88, 0xFF, 0xFF, 0xFF};
  for (uint8_t b : seq) p.feed(b, t++);
  TEST_ASSERT_TRUE(p.takeRestart());
  TEST_ASSERT_FALSE(p.takeRestart());
}

int main() {
  UNITY_BEGIN();
  RUN_TEST(test_simple_commands);
  RUN_TEST(test_startup_binary_is_skipped);
  RUN_TEST(test_update_qty_binary_value_10);
  RUN_TEST(test_update_qty_without_newline);
  RUN_TEST(test_text_with_spaces_and_timeout);
  RUN_TEST(test_page_id_reply);
  RUN_TEST(test_display_restart_detected);
  return UNITY_END();
}
