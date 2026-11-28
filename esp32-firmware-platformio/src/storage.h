// =============================================================================
// CartPunch - local storage in the ESP32's flash (LittleFS)
// =============================================================================
//  /products.db           offline product list           (product_db.cpp)
//  /session.json          the ACTIVE shopping session    (restored after restart)
//  /queue/<id>.json       finished sessions waiting to be uploaded to Firebase
//  /queue/<id>.bad        uploads Firebase rejected (kept, never deleted)
//  /sync.log              small text log of sync activity
//
// Files are written to a .tmp file first and then renamed, so a power cut
// in the middle of writing never leaves a half-written file behind.
#pragma once

#include <Arduino.h>

bool storageBegin();
bool storageOk();

bool storageSaveSession(const String& json);
bool storageLoadSession(String& json);
void storageDeleteSession();
void storageSetAsideSession();  // damaged file -> /session.bad

bool storageQueueAdd(const char* sessionId, const String& json);
// Oldest queued upload: returns false if the queue is empty.
bool storageQueuePeek(String& sessionId, String& json);
void storageQueueDone(const String& sessionId);
void storageQueueReject(const String& sessionId);
uint16_t storageQueueCount();

void storageLog(const char* fmt, ...);
