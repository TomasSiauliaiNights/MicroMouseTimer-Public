#pragma once
#include <Arduino.h>

// Gate sensor on PIN_SENS (open-drain SIG line, needs a 2.4k..10k pull-up to 3.3 V).
//  Digital mode: the sensor's own detection output (HIGH while something is in its detection
//                window); the active edge is timestamped in an interrupt.
//  Serial mode:  polls the distance register and triggers when the reading drops below the threshold.
//                Gives the live distance and lets the PC configure the sensor. Slower and less exact than
//                digital mode (see TIMING.md), use it for setup.
// All timestamps are esp_timer_get_time() microseconds.
namespace sensor {
void begin();               // (re)apply settings
bool poll(int64_t &ts_us);  // true once per trigger
bool beamBroken();          // digital: output level; serial: distance below threshold
int32_t distanceMm();       // serial mode only, -1 = none / invalid
bool serialMode();

// Called from the sensor interrupt with the trigger time, after the hold-off check (start gate, wired:
// drives the link line in the same interrupt so the master sees the edge with no loop latency).
using IsrHook = void (*)(int64_t ts);
void setIsrHook(IsrHook fn);

struct Diag {
  uint32_t replies, timeouts;
  bool echo;  // our own TX bytes came back on the wire: the TX path and the pull-up work
};
Diag diag();

// Configuration commands. Wrap them in configBegin() / configEnd(): in digital mode that opens the
// sensor UART for the duration and re-attaches the trigger interrupt afterwards.
void configBegin();
void configEnd();
// Blocking, a few ms each. False on timeout or sensor error (or outside configBegin/End in digital mode).
bool readReg(uint8_t reg, uint16_t &val);
bool writeReg(uint8_t reg, uint16_t val);
bool command(char letter);           // 'S' save, 'U' restart, 'Z' factory reset
uint32_t probe(uint8_t &id);         // tries every baud rate (and id 0), returns the baud that answers, 0 = none
bool changeBaud(uint32_t baud, String &err);  // reconfigure the sensor and this board to a new baud rate
// Puts a sensor that boots in digital / PWM mode into serial mode (9600 baud, id 0) until its next restart:
// holds SIG LOW while the user plugs the sensor in, then checks that it answers. Blocks up to timeoutMs.
bool catchSerial(uint32_t timeoutMs);
}  // namespace sensor
