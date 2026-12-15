#pragma once

// ---- Pins (ESP32-C3 SuperMini, schematic U7) -------------------------------
#define PIN_VBAT   0    // battery divider 100k / 68k
#define PIN_DIP3   1
#define PIN_LINK_B 2    // "RX_2": wired gate link, armed line (master -> start gate)
#define PIN_DIP2   3
#define PIN_DIP1   4
#define PIN_LINK_A 5    // "RX_1": wired gate link, trigger line (start gate -> master)
#define PIN_DIP4   6
#define PIN_BTN    7    // external reset push button, to GND
#define PIN_BUZZ   8
#define PIN_LED    9    // NeoPixel data
#define PIN_SENS   10   // gate sensor SIG (digital output, or half-duplex serial)
// The C3's default UART0 pins: TX = GPIO21, RX = GPIO20. The connector nets are named from the display's
// side (net "TX" = display TX -> GPIO20). If the display gets nothing: "SET disp_swap 1" swaps them.
#define PIN_DISP_TX 20
#define PIN_DISP_RX 21

// ---- DIP switches: ON = switch closed to GND = logic 1 ---------------------
//   DIP1 ON  = START gate      OFF = END gate (master: owns the clock, display, PC link)
//   DIP2 ON  = status LEDs on
//   DIP3 ON  = wireless (ESP-NOW)  OFF = wired (pulse lines on LINK_A / LINK_B)
//   DIP4     = spare, read and reported only

// ---- Battery ---------------------------------------------------------------
#define BATT_R_TOP_K 100.0f
#define BATT_R_BOT_K 68.0f
#define BATT_CELLS   1        // LiPo cells in series. ADC tops out near 3.1 V, so 1S only with this divider.

// ---- LEDs ------------------------------------------------------------------
#define LED_COUNT 4

// ---- Display link (minirace-timer HUB75 firmware protocol) -----------------
#define DISP_BAUD 115200

// ---- Button ----------------------------------------------------------------
#define BTN_DEBOUNCE_MS 30
#define BTN_LONG_MS     1000  // hold to reset the timer
#define BTN_LONG_RUN_MS 3000  // hold to reset while a run is in progress
#define BATT_SHOW_MS    2500

// ---- Wireless gate link ----------------------------------------------------
#define LINK_PING_MS 200
#define LINK_LOST_MS 1000

#define FW_VERSION "2.0"
