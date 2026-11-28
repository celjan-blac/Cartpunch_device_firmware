// Minimal stand-in for Arduino.h so ui.cpp can run on a PC in unit tests.
#pragma once
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
using String = std::string;
typedef void* SemaphoreHandle_t;
extern uint32_t g_fakeMillis;
inline uint32_t millis() { return g_fakeMillis; }
struct FakeSerial {
  void printf(const char* f, ...) {
    va_list a; va_start(a, f); vprintf(f, a); va_end(a);
  }
  void println(const char* s = "") { ::printf("%s\n", s); }
  void print(const char* s) { ::printf("%s", s); }
};
extern FakeSerial Serial;
