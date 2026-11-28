// =============================================================================
// CartPunch - microSD card BACKUP (optional hardware)
// =============================================================================
// The ESP32's own flash (LittleFS) is still the main storage: the cart works
// exactly the same with no SD card. The SD card only keeps a PERMANENT copy of
// every finished shopping session, even after it was uploaded to Firebase and
// removed from the flash upload queue. Files on the card (FAT32):
//
//   /CARTPUNCH/sessions.csv          one line per finished session (open in Excel)
//   /CARTPUNCH/sessions/<id>.json    the full record of each session (all items)
//   /CARTPUNCH/log.txt               copy of the sync / event log
//   /CARTPUNCH/products.db           copy of the offline product list
//
// Product list backup: after every successful product update from Firebase
// the new list is copied to the card. If the list in the ESP32's flash is
// ever missing or damaged, it is restored from the card (works offline).
//
// Wiring (SPI): CS -> D5, SCK -> D18, MOSI -> D23, MISO ("MOSO") -> D19,
//               VCC -> 5 V rail (the module has its own 3.3 V regulator), GND -> GND
#pragma once

#include <Arduino.h>

void sdBegin();                 // call once in setup(); never blocks for long
void sdLoop();                  // retries every 30 s if no card is inserted
                                // (and checks the product backup when found)
bool sdReady();

// Save a finished session (the same JSON that is uploaded to Firebase).
void sdBackupSession(const char* sessionId, const String& json);
// Append one line to /CARTPUNCH/log.txt (called by storageLog).
void sdLogLine(const char* line);
// Copy the current product list from flash to the card (after an update).
bool sdBackupProducts();
// Restore flash from the card if the flash list is missing/damaged, or put
// a copy on the card if the card has none / an older one. Safe to call often.
void sdCheckProducts();
// Print card size / free space / number of saved sessions ("sd" command).
void sdPrintStatus();
