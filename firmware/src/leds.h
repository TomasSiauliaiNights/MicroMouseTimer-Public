#pragma once
#include <Arduino.h>

namespace leds {
enum Status : uint8_t { READY, RUNNING, STOPPED, PAUSED, NO_LINK };

void begin();
void update();                          // call every loop
void setEnabled(bool on);               // DIP2: status lights on/off
void setStatus(Status s);
void flash(uint32_t rgb, uint16_t ms);  // short full-strip flash (trigger feedback)
void showBattery(uint8_t pct, uint16_t ms);  // works even when status lights are off
}
