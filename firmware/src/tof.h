#pragma once
#include <Arduino.h>

// TOF distance sensor (github.com/Mindaugas1207/TOF-Distance-sensor, "TOF distance sensor.pdf").
// SIG is one open-drain wire. In serial mode (IO mode 0) it is a half-duplex UART, ASCII, numbers in hex,
// every packet ends with '\n':
//   Read register   "R<id:2><reg:2>\n"          -> "<value, 1..4 hex digits>\n"   (reg 01 = distance mm, FFF = invalid)
//   Write register  "W<id:2><reg:2><value>\n"   -> "A\n" ok / "F\n" failed
//   Save / restart / reset config: "S<id:2>\n" / "U<id:2>\n" / "Z<id:2>\n" -> "A\n"
// TX and RX share the wire, so everything we send comes back to our own RX. Our commands start with
// one of R W S U Z; replies are hex digits (or A / F), so a line that starts with a command letter is our echo.
struct TofLine {
  char buf[12];
  char out[12];
  uint8_t len = 0;
  bool echo = false;  // the last completed line was our own command

  // Feed one received byte. Returns the line when one completes (reply or echo, see `echo`), else nullptr.
  const char *feed(uint8_t b) {
    if (b == '\r' || b == 0) return nullptr;
    if (b != '\n') {
      if (len < sizeof(buf) - 1) buf[len++] = (char)b;
      else len = 0;  // garbage, start over
      return nullptr;
    }
    if (len == 0) return nullptr;
    memcpy(out, buf, len);
    out[len] = 0;
    len = 0;
    echo = strchr("RWSUZ", out[0]) != nullptr;
    return out;
  }
  void clear() { len = 0; }
};

namespace tof {
// read-only
static const uint8_t REG_STATUS = 0x00, REG_DIST_MM = 0x01, REG_SIGNAL = 0x02, REG_AMBIENT = 0x03;
static const uint8_t REG_SIGMA = 0x04, REG_DIST_CM = 0x06, REG_DETECT = 0x07;
// configuration (IO mode / id / baud apply after a sensor restart)
static const uint8_t REG_IO_MODE = 0x80;  // 0 serial, 1 digital (factory default), 2 PWM
static const uint8_t REG_ID = 0x81, REG_BAUD = 0x82;  // REG_BAUD is an index into BAUDS
static const uint8_t REG_SAMPLE_MS = 0xB0;  // 5..50, default 33, below 10 not guaranteed
static const uint8_t REG_CHECKS = 0xB4, REG_MAX_MM = 0xB8;
static const uint8_t REG_DET_MODE = 0xBA;   // 0 valid, 1 above BC, 2 between BC and BD
static const uint8_t REG_DET_INVERT = 0xBB, REG_DET_LOW = 0xBC, REG_DET_HIGH = 0xBD;
static const uint16_t INVALID_MM = 0xFFF;

static const uint32_t BAUDS[8] = {9600, 19200, 38400, 57600, 74880, 115200, 230400, 250000};
inline int baudIndex(uint32_t baud) {
  for (int i = 0; i < 8; i++) if (BAUDS[i] == baud) return i;
  return -1;
}
}  // namespace tof
