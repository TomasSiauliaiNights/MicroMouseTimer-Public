#pragma once
#include <Arduino.h>

namespace buzzer {
enum Sound : uint8_t { START, STOP, PAUSE, RESUME, RESET, BATTERY, ERROR, BOOT };

void begin();
void update();                            // non-blocking note sequencer, call every loop
void play(Sound s);                       // uses the melody chosen in settings
void beep(uint16_t hz, uint16_t ms);      // single tone
void stop();
}
