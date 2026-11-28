// =============================================================================
// CartPunch - device status shared between the main loop and the cloud task
// =============================================================================
#pragma once

#include <Arduino.h>

struct DeviceStatus {
  char scanner[20] = "Ready";        // Ready | Scan Received | Suspected Issue
  char display[20] = "Starting";     // Ready | No Response | Starting
  char cartStatus[12] = "Available"; // Available | In Use
  char system[8] = "Working";        // Working | Error
  char message[48] = "";             // short human-readable problem description
  char sessionId[32] = "";
  int32_t batteryMv = -1;            // -1 = not measured / not connected
  int16_t batteryPct = -1;
  uint32_t productCount = 0;
  char dbStatus[16] = "Empty";       // OK | Empty | Error
};

// Thread-safe copy in / copy out (implemented in main.cpp).
void deviceStatusSet(const DeviceStatus& s);
DeviceStatus deviceStatusGet();
