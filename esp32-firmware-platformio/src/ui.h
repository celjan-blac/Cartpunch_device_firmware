// =============================================================================
// CartPunch - shopping logic: Nextion commands, scanning, budget, sessions
// =============================================================================
#pragma once

#include <Arduino.h>

void uiBegin();   // restore an unfinished session after a restart
void uiLoop();    // call from loop(): reads Nextion + scanner, runs timers

// Used by the Serial Monitor test commands in main.cpp
void uiSimulateScan(const char* barcode);
void uiSimulateNextion(const char* command);
void uiPrintState();
void uiSetStatusFont(int font);  // Serial: nxfont <n>
