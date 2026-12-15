#pragma once
#include "timer.h"

// State shared between main.cpp and host.cpp.
struct Dips {
  bool startGate = false;  // DIP1
  bool led = true;         // DIP2
  bool wireless = true;    // DIP3
  bool hubStart = false;   // DIP4: the start gate is the hub (set the same on both gates)
};

extern RunTimer runTimer;
extern TrialClock trial;
extern Dips dips;

// The hub owns the timer, the display and the PC link: the end gate, or the start gate when DIP4 is on.
inline bool isHub() { return dips.startGate == dips.hubStart; }

// Push changed settings into the running link / sensor / timer. `key` is the setting that changed.
void applyConfig(const String &key);
void resetTimerFromHost();
