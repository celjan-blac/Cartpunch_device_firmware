// =============================================================================
// CartPunch - parser for the messages your Nextion HMI sends to the ESP32
// =============================================================================
// Your HMI sends text commands that end with a newline (printh 0A), e.g.
//   BUDGET:1500\n     SEARCH_SKU:4801688103719\n     VIEW_CART\n
//
// Special case: m_update on page scan_dect2 does
//   print "UPDATE_QTY:"  prints n_qty.val,0  printh 0A
// "prints <number>,0" sends the number as 4 RAW BYTES (little-endian), not
// as text. Quantity 10 is byte 0x0A, the same as newline, so this parser
// reads exactly 4 bytes after "UPDATE_QTY:" instead of waiting for newline.
//
// The Nextion also sends its own binary messages (startup 00 00 00 FF FF FF,
// 88 FF FF FF "ready", 1A FF FF FF "invalid variable", 66 xx FF FF FF page
// number...). All our commands start with an uppercase letter, so anything
// else is skipped until the FF FF FF terminator.
//
// Pure C++ - unit-tested on a PC (pio test -e native).
#pragma once

#include <stdint.h>
#include <string.h>

class NextionParser {
 public:
  static const size_t MAX_LEN = 96;

  // Feed one received byte. Returns true when a complete command is ready;
  // then read it with command() / hasNumber() / number().
  bool feed(uint8_t b, uint32_t nowMs) {
    // Drop half-received messages after a pause (e.g. cable glitch).
    if (state_ != State::Idle && (uint32_t)(nowMs - lastByteMs_) > 300) reset();
    lastByteMs_ = nowMs;

    switch (state_) {
      case State::Idle:
        if (b >= 'A' && b <= 'Z') {
          len_ = 0;
          append(b);
          state_ = State::Text;
        } else if (b == '\n' || b == '\r') {
          // stray newline - ignore
        } else if (b == 0x88) {  // the display has (re)started: 88 FF FF FF
          restarted_ = true;
          ffCount_ = 0;
          state_ = State::SkipBinary;
          sawBinary_ = true;
        } else if (b == 0x66) {  // reply to "sendme": 66 <page id> FF FF FF
          state_ = State::PageId;
          sawBinary_ = true;
        } else {
          if (b != 0xFF) {  // display return code, e.g. 1A = invalid name
            code_ = b;
            hasCode_ = true;
          }
          ffCount_ = (b == 0xFF) ? 1 : 0;
          state_ = State::SkipBinary;
          sawBinary_ = true;
        }
        return false;

      case State::Text:
        if (b == '\n') {
          finishText();
          return true;
        }
        if (b == 0xFF) {  // a Nextion return code interrupted us - discard
          ffCount_ = 1;
          state_ = State::SkipBinary;
          sawBinary_ = true;
          return false;
        }
        if (b == '\r') return false;
        if (b >= 0x20) append(b);
        if (len_ == 11 && memcmp(buf_, "UPDATE_QTY:", 11) == 0) {
          state_ = State::Binary4;
          binCount_ = 0;
          number_ = 0;
        }
        return false;

      case State::Binary4:
        number_ |= (int32_t)((uint32_t)b << (8 * binCount_));
        if (++binCount_ == 4) state_ = State::AfterBinary;
        return false;

      case State::AfterBinary:
        // Expect the newline; deliver the command either way.
        buf_[len_] = '\0';
        hasNumber_ = true;
        state_ = State::Idle;
        if (b != '\n') {
          // Not a newline: it belongs to the next message.
          pendingByte_ = b;
          hasPending_ = true;
        }
        return true;

      case State::PageId:
        pageId_ = b;
        hasPageId_ = true;
        ffCount_ = 0;
        state_ = State::SkipBinary;
        return false;

      case State::SkipBinary:
        if (b == 0xFF) {
          if (++ffCount_ >= 3) {
            state_ = State::Idle;
            ffCount_ = 0;
          }
        } else {
          ffCount_ = 0;
        }
        return false;
    }
    return false;
  }

  // If feed() returned true while holding back a byte, call this to process it.
  bool takePending(uint8_t* b) {
    if (!hasPending_) return false;
    hasPending_ = false;
    *b = pendingByte_;
    return true;
  }

  const char* command() const { return buf_; }
  bool hasNumber() const { return hasNumber_; }
  int32_t number() const { return number_; }

  // Page number reported by the Nextion (answer to "sendme").
  bool takePageId(uint8_t* id) {
    if (!hasPageId_) return false;
    hasPageId_ = false;
    *id = pageId_;
    return true;
  }

  // Error/return code sent by the display (only when bkcmd > 0).
  bool takeCode(uint8_t* c) {
    if (!hasCode_) return false;
    hasCode_ = false;
    *c = code_;
    return true;
  }

  // True once after the display reported that it (re)started.
  bool takeRestart() {
    bool r = restarted_;
    restarted_ = false;
    return r;
  }

  // True once any Nextion binary message has been seen (proves the
  // display is alive and connected).
  bool sawBinary() const { return sawBinary_; }

  void reset() {
    state_ = State::Idle;
    len_ = 0;
    ffCount_ = 0;
    buf_[0] = '\0';
  }

 private:
  enum class State : uint8_t { Idle, Text, Binary4, AfterBinary, SkipBinary, PageId };

  void append(uint8_t b) {
    if (len_ < MAX_LEN - 1) buf_[len_++] = (char)b;
  }
  void finishText() {
    buf_[len_] = '\0';
    hasNumber_ = false;
    state_ = State::Idle;
  }

  State state_ = State::Idle;
  char buf_[MAX_LEN] = {0};
  size_t len_ = 0;
  uint8_t ffCount_ = 0;
  uint8_t binCount_ = 0;
  int32_t number_ = 0;
  bool hasNumber_ = false;
  bool hasPending_ = false;
  uint8_t pendingByte_ = 0;
  bool sawBinary_ = false;
  uint8_t pageId_ = 0;
  bool restarted_ = false;
  uint8_t code_ = 0;
  bool hasCode_ = false;
  bool hasPageId_ = false;
  uint32_t lastByteMs_ = 0;
};
