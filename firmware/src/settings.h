#pragma once
#include <Arduino.h>

// Runtime settings, stored in NVS. Changed from the PC with "SET <key> <value>".
struct Settings {
  uint8_t netId = 1;           // pairs a start gate with an end gate (wireless)
  uint8_t channel = 1;         // WiFi channel for ESP-NOW, 1..13
  uint8_t peerMac[6] = {};     // wireless: only talk to this board. All zero = auto (lock onto the first one heard)
  uint8_t sensorMode = 0;      // 0 = digital output, 1 = serial (register protocol, reads distance)
  bool activeLow = false;      // digital: sensor output is HIGH when the detection window is occupied
  uint16_t thresholdMm = 150;  // serial mode: trigger when distance < this
  uint32_t sensorBaud = 9600;  // serial mode: must match sensor register 82 (default 9600)
  uint8_t sensorId = 0;        // serial mode: sensor register 81
  uint16_t holdoffMs = 250;    // ignore further local triggers for this long
  uint16_t minRunMs = 500;     // ignore a stop trigger sooner than this after the start
  bool singleGate = false;     // END gate board also starts the run (one gate does both)
  uint8_t melody = 1;          // 0..3
  uint8_t volume = 60;         // 0..100
  uint8_t ledBright = 40;      // 1..255
  uint8_t txPower = 8;         // WiFi TX power in dBm (2..20). The C3 SuperMini antenna is unreliable above ~8.5 dBm.
  bool displayPause = true;    // the UART display understands PAUSE / TRIAL (display/ firmware); 0 for the old minirace display
  bool displayNow = true;      // also broadcast the display state over ESP-NOW (keeps the radio on in wired mode)
  uint8_t dispPin = 0;         // display UART output: 0 = both connector pins (GPIO21 + GPIO20), 1 = GPIO21, 2 = GPIO20
  bool radioFallback = true;   // wired mode: also run the ESP-NOW gate link as a fallback
  uint16_t trialS = 600;       // trial countdown length in seconds (micromouse: 10 minutes)

  void load();
  void save() const;
  bool set(const String &key, const String &val);
  String json() const;
  bool peerAuto() const;
  String peerStr() const;
};

extern Settings cfg;
