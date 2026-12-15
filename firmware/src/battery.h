#pragma once
#include <Arduino.h>

namespace battery {
void begin();
void update();        // call often, samples at ~10 Hz
uint16_t millivolts(); // battery voltage (whole pack), smoothed
uint8_t percent();     // 0..100 from a 1S LiPo curve
uint8_t percentFromMv(uint16_t mv);  // same curve, for the other gate's reported voltage
}
