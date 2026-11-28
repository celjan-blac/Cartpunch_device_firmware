// =============================================================================
//  CartPunch: Cart Item Puncher - An IoT-Based Budget Cart System
//  ESP32-WROOM-32 firmware (PlatformIO, Arduino framework)
// =============================================================================
//  Core 1 (this loop):  Nextion touch screen, GM65 scanner, cart + budget math,
//                       saving the session to flash. Works with NO internet.
//  Core 0 (cloud task): Wi-Fi, Firebase login, product download, uploading
//                       device status and sessions (see cloud.cpp).
//
//  Serial Monitor (115200 baud) test commands - handy before the scanner works:
//    scan 4801688103719     pretend the GM65 scanned this barcode
//    nx BUDGET:500          pretend the Nextion sent this command
//    state                  print the current cart
//    status                 print Wi-Fi / Firebase / battery status
//    sync                   download products from Firebase now
//    log                    print the sync log stored in flash
//    sd                     microSD backup card status
//    scanbaud 115200        change the GM65 scanner speed (to find the right one)
//    nxfont 1               font number used for the status bar text (-1 = none)
//    nxpages                show which Nextion pages the ESP32 has recognized
//    nxlearn                re-learn the page numbers (after loading a new .tft)
//    nxdebug                show every command sent to the display + its errors
//    wifiscan               list the Wi-Fi networks the ESP32 can see
//    nxraw t_msg.font=1     send any instruction to the display (try fonts/colours)
// =============================================================================
#include <Arduino.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <esp_task_wdt.h>

#include "cloud.h"
#include "config.h"
#include "device_status.h"
#include "hardware.h"
#include "product_db.h"
#include "sd_backup.h"
#include "storage.h"
#include "ui.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "Copy include/secrets.example.h to include/secrets.h and fill in your Wi-Fi + device login"
#endif

// --------------------------------------------------- shared device status ---
static portMUX_TYPE g_statusMux = portMUX_INITIALIZER_UNLOCKED;
static DeviceStatus g_status;

void deviceStatusSet(const DeviceStatus& s) {
  portENTER_CRITICAL(&g_statusMux);
  g_status = s;
  portEXIT_CRITICAL(&g_statusMux);
}

DeviceStatus deviceStatusGet() {
  portENTER_CRITICAL(&g_statusMux);
  DeviceStatus s = g_status;
  portEXIT_CRITICAL(&g_statusMux);
  return s;
}

// ------------------------------------------------- Serial Monitor commands ---
static void handleSerialLine(String line) {
  line.trim();
  if (line.startsWith("scan ")) {
    uiSimulateScan(line.substring(5).c_str());
  } else if (line.startsWith("nx ")) {
    uiSimulateNextion(line.substring(3).c_str());
  } else if (line == "state") {
    uiPrintState();
  } else if (line == "status") {
    CloudStatus c = cloudGetStatus();
    DeviceStatus d = deviceStatusGet();
    Serial.printf("Wi-Fi: %s (RSSI %d)  Internet: %s  Firebase: %s  %s\n",
                  c.wifi ? "connected" : "offline", c.rssi, c.internet ? "ONLINE" : "OFFLINE",
                  c.firebase ? "OK" : "not connected", c.lastError);
    if (!c.wifi) {
      const char* why = c.wifiCode == 1   ? "network NOT FOUND - wrong name, or it is a 5 GHz network"
                        : c.wifiCode == 4 ? "connection failed - wrong password?"
                                          : "still trying...";
      Serial.printf("  Wi-Fi name in secrets.h: \"%s\" -> %s\n", WIFI_SSID, why);
      Serial.println("  Type 'wifiscan' to list the networks the ESP32 can see.");
    }
    Serial.printf("Products: %lu  Pending uploads: %u  Syncing: %d\n", (unsigned long)d.productCount,
                  c.pendingUploads, c.syncingProducts);
    Serial.printf("Scanner: %s  Display: %s  Battery: %ld mV (%d%%)  System: %s %s\n", d.scanner,
                  d.display, (long)d.batteryMv, d.batteryPct, d.system, d.message);
    Serial.printf("Free heap: %u bytes\n", (unsigned)ESP.getFreeHeap());
  } else if (line.startsWith("scanbaud ")) {
    uint32_t b = (uint32_t)line.substring(9).toInt();
    if (b >= 1200 && b <= 921600) {
      scanner.setBaud(b);
      Serial.printf("Scanner speed is now %lu baud. Scan a barcode to test.\n", (unsigned long)b);
      Serial.println("If it works, set SCANNER_BAUD to this number in include/config.h and upload.");
    } else {
      Serial.println("Usage: scanbaud 9600 | 19200 | 38400 | 57600 | 115200");
    }
  } else if (line.startsWith("nxfont ")) {
    int f = line.substring(7).toInt();
    uiSetStatusFont(f);
    Serial.printf("Status bar font = %d (saved). Look at the screen; try 0, 1, 2... or -1 for no text.\n", f);
  } else if (line == "sd") {
    sdPrintStatus();
  } else if (line == "nxpages") {
    nextion.printPages();
  } else if (line == "wifiscan") {
    Serial.println("Scanning (2.4 GHz only - 5 GHz networks are invisible to the ESP32)...");
    int n = WiFi.scanNetworks();
    for (int i = 0; i < n; i++)
      Serial.printf("  %-32s  signal %d dBm%s\n", WiFi.SSID(i).c_str(), WiFi.RSSI(i),
                    WiFi.SSID(i) == WIFI_SSID ? "   <-- matches secrets.h" : "");
    if (n <= 0) Serial.println("  no networks found");
    WiFi.scanDelete();
  } else if (line.startsWith("nxraw ")) {
    // send any Nextion instruction directly, e.g.  nxraw t_msg.font=1
    nextion.raw(line.substring(6).c_str());
    Serial.printf("sent to display: %s\n", line.substring(6).c_str());
  } else if (line == "nxdebug") {
    nextion.setDebug(!nextion.debug());
    Serial.printf("Display debug %s\n", nextion.debug() ? "ON (shows every command + display errors)" : "OFF");
  } else if (line == "nxlearn") {
    nextion.learnPages();  // after loading a new .tft onto the display
  } else if (line == "sync") {
    cloudRequestProductSync();
    Serial.println("Product sync requested");
  } else if (line == "log") {
    File f = LittleFS.open("/sync.log", "r");
    if (f) {
      while (f.available()) Serial.write(f.read());
      f.close();
    }
  } else if (line.length()) {
    Serial.printf("Unknown command: '%s' (commands are lowercase, one per line)\n", line.c_str());
    Serial.println("Commands: scan <code> | nx <COMMAND> | state | status | sync | log | sd | scanbaud <n> | nxfont <n> | nxpages | nxlearn | nxdebug | nxraw <instr> | wifiscan");
  }
}

// Wait up to 4 s for the Nextion to answer. The first time (or after "nxlearn"),
// open each page once so the ESP32 can recognize pages the HMI opens by itself.
static void waitForDisplay() {
  char cmd[NextionParser::MAX_LEN];
  bool hasNum;
  int32_t num;
  uint32_t t0 = millis();
  while (!nextion.alive() && millis() - t0 < 4000) {
    nextion.poll(cmd, sizeof(cmd), &hasNum, &num);
    nextion.keepAlive();
    delay(10);
  }
  if (!nextion.alive()) {
    Serial.println("[NX] display not answering yet");
    return;
  }
  nextion.takeRestart();  // the normal power-on message is not a "glitch"
  // (Page learning is only needed for diagnostics now: type "nxlearn".)
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.printf("\n=== CartPunch firmware %s - device %s ===\n", FIRMWARE_VERSION, DEVICE_ID);

  storageBegin();       // 1. flash file system
  sdBegin();            //    + microSD backup card (optional)
  productDb.begin();    // 2. offline product list
  sdCheckProducts();    //    restore it from the SD card if flash lost it
  nextion.begin();      // 3. touch screen (UART2)
  waitForDisplay();     //    and learn its page numbers once (first start only)
  scanner.begin();      // 4. barcode scanner (UART1)
  battery.begin();      // 5. battery voltage
  cloudBegin();         // 6. Wi-Fi + Firebase in the background (never blocks)
  uiBegin();            // 7. restore an unfinished session, if any

  Serial.println("Ready. Type 'status' or 'scan <barcode>' in this monitor.");

  // Safety net: if the screen/scanner loop ever freezes for 15 s, the ESP32
  // restarts by itself and the shopping session is restored from flash.
  esp_task_wdt_init(15, true);
  esp_task_wdt_add(NULL);
}

void loop() {
  esp_task_wdt_reset();  // "still alive" for the watchdog
  uiLoop();
  nextion.keepAlive();
  battery.update();
  sdLoop();

  static String serialLine;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (serialLine.length()) handleSerialLine(serialLine);
      serialLine = "";
    } else if (serialLine.length() < 80) {
      serialLine += c;
    }
  }
  delay(2);
}
