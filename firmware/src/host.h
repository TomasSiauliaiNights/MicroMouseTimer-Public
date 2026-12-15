#pragma once
#include "timer.h"

// PC link (USB serial, line commands in / JSON lines out) and the HUB75 display link (UART0).
// Protocol is documented in the project README.
namespace host {
void begin();
void reopenDisplay();  // after a disp_pin change
void loop(int64_t now);
void onTimerEvent(RunTimer::Ev ev, int64_t us);  // forwards to PC + display
// Every raw gate trigger, hub clock (audit / link test). src: "local", "wire" or "radio".
void onTrigger(const char *src, int64_t ts, bool synced);
void onCommandResult(uint8_t cmd, int8_t result);  // remote gate: the hub's answer to a relayed PC command
const char *resetReason(bool *abnormal = nullptr);  // why this board last started
}
