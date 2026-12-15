#include "sensor.h"
#include "config.h"
#include "settings.h"
#include "tof.h"
#include <driver/gpio.h>
#include <esp_rom_gpio.h>
#include <esp_timer.h>
#include <soc/gpio_sig_map.h>

namespace sensor {

static const int64_t POLL_US = 8000;      // serial mode: request interval
static const int64_t REPLY_TIMEOUT_US = 40000;

static volatile bool s_pending = false;
static volatile int64_t s_ts = 0;
static volatile int64_t s_lastTrig = -10000000000LL;
static volatile int64_t s_holdoffUs = 250000;
static volatile int64_t s_quietUntil = 0;  // ignore the line until then (just (re)configured, sensor restarting)
static IsrHook s_hook = nullptr;

static bool s_serial = false;
static bool s_temp = false;  // UART opened only for configuration commands while in digital mode
static bool s_attached = false;
static int32_t s_mm = -1;
static bool s_below = false;
static uint32_t s_timeouts = 0, s_replies = 0;
static bool s_echo = false;
static TofLine s_line;
static bool s_waiting = false;
static int64_t s_reqAt = 0;

static void IRAM_ATTR isr() {
  int64_t t = esp_timer_get_time();
  if (t >= s_quietUntil && t - s_lastTrig >= s_holdoffUs) {
    s_lastTrig = t;
    s_ts = t;
    s_pending = true;
    if (s_hook) s_hook(t);
  }
}

void setIsrHook(IsrHook fn) { s_hook = fn; }

// UART1 on one open-drain pin. Serial1.begin() with RX == TX is not enough: configuring the RX side
// (and any later gpio_set_direction) routes the pad back to the plain GPIO output, which silently
// disconnects the UART TX, so the sensor never hears a command. Make the pad open-drain with its input
// enabled, then connect the UART signals to it through the GPIO matrix again.
static void attachHalfDuplex() {
  gpio_num_t pin = (gpio_num_t)PIN_SENS;
  gpio_set_pull_mode(pin, GPIO_PULLUP_ONLY);
  gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT_OD);
  esp_rom_gpio_connect_out_signal(PIN_SENS, U1TXD_OUT_IDX, false, false);
  esp_rom_gpio_connect_in_signal(PIN_SENS, U1RXD_IN_IDX, false);
}

static void openUart(uint32_t baud) {
  Serial1.begin(baud, SERIAL_8N1, PIN_SENS, PIN_SENS);
  attachHalfDuplex();
}

static void detachDigital() {
  if (s_attached) {
    detachInterrupt(digitalPinToInterrupt(PIN_SENS));
    s_attached = false;
  }
}

static void attachDigital() {
  // SIG is open drain in every mode: always pull up (a pull-down would fight the external pull-up).
  pinMode(PIN_SENS, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_SENS), isr, cfg.activeLow ? FALLING : RISING);
  s_attached = true;
}

void begin() {
  detachDigital();
  if (s_serial || s_temp) Serial1.end();
  s_temp = false;

  s_holdoffUs = (int64_t)cfg.holdoffMs * 1000;
  s_pending = false;
  s_below = false;
  s_waiting = false;
  s_echo = false;
  s_mm = -1;
  s_line.clear();
  s_serial = cfg.sensorMode == 1;
  s_quietUntil = esp_timer_get_time() + 500000;

  if (s_serial) openUart(cfg.sensorBaud);
  else attachDigital();
}

void configBegin() {
  if (s_serial || s_temp) return;
  detachDigital();
  openUart(cfg.sensorBaud);
  s_temp = true;
}

void configEnd() {
  if (!s_temp) return;
  s_temp = false;
  Serial1.end();
  s_quietUntil = esp_timer_get_time() + 500000;
  s_pending = false;
  attachDigital();
}

static void sendRead(uint8_t reg) {
  char b[8];
  snprintf(b, sizeof b, "R%02X%02X\n", cfg.sensorId, reg);
  Serial1.write((const uint8_t *)b, strlen(b));
}

static void onDistance(uint16_t raw, int64_t t) {
  bool valid = raw != tof::INVALID_MM;
  s_mm = valid ? raw : -1;
  bool below = valid && raw < cfg.thresholdMm;
  bool released = !valid || raw > cfg.thresholdMm + 20;  // small hysteresis
  if (below && !s_below) {
    s_below = true;
    if (t - s_lastTrig >= s_holdoffUs) {
      s_lastTrig = t;
      s_ts = t;
      s_pending = true;
    }
  } else if (released) {
    s_below = false;
  }
}

// Feed received bytes to the line parser. Returns a reply line, or nullptr (echoes are only noted).
static const char *readLine() {
  while (Serial1.available()) {
    const char *r = s_line.feed(Serial1.read());
    if (!r) continue;
    if (s_line.echo) { s_echo = true; continue; }
    return r;
  }
  return nullptr;
}

static void pumpSerial() {
  int64_t now = esp_timer_get_time();
  const char *r;
  while ((r = readLine())) {
    if (!s_waiting) continue;
    s_waiting = false;
    s_replies++;
    onDistance((uint16_t)strtol(r, nullptr, 16), esp_timer_get_time());
  }
  if (s_waiting && now - s_reqAt > REPLY_TIMEOUT_US) {
    s_waiting = false;
    s_timeouts++;
    s_mm = -1;
  }
  if (!s_waiting && now - s_reqAt >= POLL_US) {
    s_line.clear();
    sendRead(tof::REG_DIST_MM);
    s_waiting = true;
    s_reqAt = now;
  }
}

bool poll(int64_t &ts_us) {
  if (s_serial) pumpSerial();
  noInterrupts();
  bool p = s_pending;
  int64_t t = s_ts;
  s_pending = false;
  interrupts();
  if (p) ts_us = t;
  return p;
}

bool beamBroken() {
  if (s_serial) return s_below;
  return digitalRead(PIN_SENS) == (cfg.activeLow ? LOW : HIGH);
}

int32_t distanceMm() { return s_serial ? s_mm : -1; }
bool serialMode() { return s_serial; }
Diag diag() { return {s_replies, s_timeouts, s_echo}; }

// One blocking request/reply exchange. Drops whatever the poller had in flight.
static bool txn(const char *cmd, char *reply, size_t n, uint32_t timeoutMs = 100) {
  if (!s_serial && !s_temp) return false;
  while (Serial1.available()) Serial1.read();
  s_line.clear();
  s_waiting = false;
  Serial1.write((const uint8_t *)cmd, strlen(cmd));
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (const char *r = readLine()) {
      strlcpy(reply, r, n);
      s_reqAt = esp_timer_get_time();
      return true;
    }
    delay(1);
  }
  return false;
}

static bool readRegId(uint8_t id, uint8_t reg, uint16_t &val, uint32_t timeoutMs = 100) {
  char cmd[8], rep[12];
  snprintf(cmd, sizeof cmd, "R%02X%02X\n", id, reg);
  if (!txn(cmd, rep, sizeof rep, timeoutMs)) return false;
  char *end;
  long v = strtol(rep, &end, 16);
  if (end == rep || *end) return false;  // not a hex number
  val = (uint16_t)v;
  return true;
}

bool readReg(uint8_t reg, uint16_t &val) { return readRegId(cfg.sensorId, reg, val); }

bool writeReg(uint8_t reg, uint16_t v) {
  char cmd[14], rep[12];
  snprintf(cmd, sizeof cmd, "W%02X%02X%X\n", cfg.sensorId, reg, v);
  return txn(cmd, rep, sizeof rep) && strcmp(rep, "A") == 0;
}

bool command(char letter) {
  char cmd[6], rep[12];
  snprintf(cmd, sizeof cmd, "%c%02X\n", letter, cfg.sensorId);
  return txn(cmd, rep, sizeof rep, 200) && strcmp(rep, "A") == 0;
}

uint32_t probe(uint8_t &id) {
  if (!s_serial && !s_temp) return 0;
  uint32_t found = 0;
  for (uint32_t b : tof::BAUDS) {
    Serial1.updateBaudRate(b);
    delay(5);
    uint16_t v;
    if (readRegId(cfg.sensorId, tof::REG_STATUS, v)) { found = b; id = cfg.sensorId; break; }
    // A sensor forced into serial mode (SIG held LOW at power-up) always uses id 0.
    if (cfg.sensorId != 0 && readRegId(0, tof::REG_STATUS, v)) { found = b; id = 0; break; }
  }
  Serial1.updateBaudRate(found ? found : cfg.sensorBaud);
  return found;
}

bool catchSerial(uint32_t timeoutMs) {
  if (!s_serial && !s_temp) return false;
  gpio_num_t pin = (gpio_num_t)PIN_SENS;
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    // Hold SIG LOW (open drain, so this never fights the sensor) for a second: a sensor that powers up
    // now sees it and starts in serial mode. Then release it briefly and ask whether anything answers.
    Serial1.end();
    gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT_OD);
    esp_rom_gpio_connect_out_signal(PIN_SENS, SIG_GPIO_OUT_IDX, false, false);
    gpio_set_level(pin, 0);
    delay(1000);
    gpio_set_level(pin, 1);
    openUart(9600);
    delay(5);
    Serial1.write('\n');  // ends whatever the sensor made of the long LOW
    delay(3);
    uint16_t v;
    if (readRegId(0, tof::REG_STATUS, v, 60)) {
      cfg.set("sbaud", "9600");
      cfg.set("sid", "0");
      return true;
    }
  }
  Serial1.updateBaudRate(cfg.sensorBaud);
  return false;
}

bool changeBaud(uint32_t baud, String &err) {
  int idx = tof::baudIndex(baud);
  if (idx < 0) { err = "sensor supports 9600 19200 38400 57600 74880 115200 230400 250000"; return false; }
  uint16_t mode;
  if (!readReg(tof::REG_IO_MODE, mode)) { err = "no answer"; return false; }
  if (mode != 0) { err = "the sensor would leave serial mode on restart: SENS MODE 0 first"; return false; }
  if (!writeReg(tof::REG_BAUD, idx)) { err = "write failed"; return false; }
  if (!command('S')) {
    Serial1.updateBaudRate(baud);  // in case the new rate applied immediately
    if (!command('S')) { Serial1.updateBaudRate(cfg.sensorBaud); err = "save failed"; return false; }
  }
  command('U');
  delay(250);  // restart happens ~50 ms after the reply, boot takes up to 50 ms
  Serial1.updateBaudRate(baud);
  uint16_t v;
  if (!readReg(tof::REG_STATUS, v)) {
    Serial1.updateBaudRate(cfg.sensorBaud);
    err = "no answer at the new rate after restart (try SENS PROBE)";
    return false;
  }
  cfg.set("sbaud", String(baud));
  return true;
}

}  // namespace sensor
