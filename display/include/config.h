#pragma once

// ---- Panel -----------------------------------------------------------------
// 128x64 panel (1/32 scan, uses the E address line). Chain panels side by side with PANEL_CHAIN; the layout scales.
// Changeable without reflashing: "SET panel <w> <h> [chain]" on the display console.
#define PANEL_W     128
#define PANEL_H     64
#define PANEL_CHAIN 1
// Some panels need a different driver chip init (FM6126A, ICN2038S, ...) or the other clock phase.
// If the picture is shifted by one pixel or garbled, flip PANEL_CLKPHASE.
#define PANEL_DRIVER HUB75_I2S_CFG::SHIFTREG
#define PANEL_CLKPHASE false

// ---- HUB75 pins (ESP32-S3 DevKitC-1 N8R8 board, schematic U1) ----------------
#define HUB_R1 4
#define HUB_G1 5
#define HUB_B1 6
#define HUB_R2 7
#define HUB_G2 15
#define HUB_B2 16
#define HUB_A  18
#define HUB_B  8
#define HUB_C  3
#define HUB_D  42
#define HUB_E  46   // 40-row panel = 20 scan rows, needs the 5th address line
#define HUB_LAT 40
#define HUB_OE  2
#define HUB_CLK 41

// ---- Link from the END gate (wired) ----------------------------------------
// The two wires of the gate's display connector, plus a common GND. The display only listens, on both
// pins (two UARTs), and follows whichever one carries the gate's data, so the cable cannot be crossed
// and two outputs can never drive the same wire.
#define LINK_PIN_A 13
#define LINK_PIN_B 14
#define LINK_BAUD 115200

// ---- Behaviour ---------------------------------------------------------------
#define DATA_LOST_MS  3000   // no data from the end gate for this long: "NO SIGNAL"
#define UART_PREF_MS  2500   // auto source: ESP-NOW is ignored while UART data is this fresh
#define FINISH_BLINK_MS 1500
#define FW_VERSION "2.0"
