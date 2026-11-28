#pragma once
#include <map>
#include <string>
class Preferences {
 public:
  bool begin(const char*, bool) { return true; }
  uint32_t getUInt(const char* k, uint32_t d) { auto it = m_.find(k); return it == m_.end() ? d : it->second; }
  void putUInt(const char* k, uint32_t v) { m_[k] = v; }
  int8_t getChar(const char* k, int8_t d) { auto it = m_.find(k); return it == m_.end() ? d : (int8_t)it->second; }
  void putChar(const char* k, int8_t v) { m_[k] = (uint32_t)v; }
 private:
  std::map<std::string, uint32_t> m_;
};
