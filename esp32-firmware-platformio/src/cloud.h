// =============================================================================
// CartPunch - Wi-Fi + Firebase Realtime Database (runs as a background task)
// =============================================================================
// The cloud task runs on CPU core 0. The shopping logic runs on core 1.
// Slow internet NEVER freezes the screen or the scanner; if there is no
// Wi-Fi the cart simply keeps working offline and uploads later.
//
// Firebase paths written by the cart (see docs/FIREBASE_SCHEMA.md):
//   devices/<DEVICE_ID>                      status heartbeat every 20 s
//   sessions/<DEVICE_ID>/current             live shopping session
//   sessions/<DEVICE_ID>/history/<sessionId> finished sessions (from queue)
// Read by the cart:
//   productsMeta/version                     changes when admin edits products
//   products                                 downloaded into /products.db
#pragma once

#include <Arduino.h>

struct CloudStatus {
  bool wifi = false;
  int8_t rssi = 0;
  uint8_t wifiCode = 0;  // WiFi.status(): 1 = network not found, 4 = connect failed
  bool internet = false;       // the internet answers (even before Firebase login works)
  bool firebase = false;       // signed in and last request worked
  bool syncingProducts = false;
  uint32_t productsUpdated = 0;  // increments after each successful product download
  uint16_t pendingUploads = 0;
  char lastError[48] = "";
};

void cloudBegin();
// Give the cloud task the newest snapshot of sessions/<id>/current (JSON text).
void cloudPublishSession(const String& json);
// Ask for a product download now (ADMIN_SYNC button on the Nextion).
void cloudRequestProductSync();
// A finished session was added to the upload queue.
void cloudNotifyQueue();
CloudStatus cloudGetStatus();
// Current time in ms since 1970 if NTP time is known, otherwise 0.
uint64_t cloudEpochMs();
