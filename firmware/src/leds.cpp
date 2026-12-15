#include "leds.h"
#include "config.h"
#include "settings.h"
#include <Adafruit_NeoPixel.h>

namespace leds {

static Adafruit_NeoPixel strip(LED_COUNT, PIN_LED, NEO_GRB + NEO_KHZ800);
static bool s_enabled = true;
static Status s_status = READY;
static uint32_t s_flashRgb = 0, s_flashUntil = 0;
static uint8_t s_battPct = 0;
static uint32_t s_battUntil = 0;
static uint32_t s_lastDraw = 0;

static inline bool before(uint32_t until) { return (int32_t)(millis() - until) < 0; }

static uint32_t scale(uint8_t r, uint8_t g, uint8_t b, float k) {
  return strip.Color(r * k, g * k, b * k);
}

// Battery colour: green above 60 %, yellow to 30 %, red below.
static uint32_t battColor(uint8_t pct) {
  if (pct > 60) return strip.Color(0, 255, 0);
  if (pct > 30) return strip.Color(255, 160, 0);
  return strip.Color(255, 0, 0);
}

void begin() {
  strip.begin();
  strip.setBrightness(cfg.ledBright);
  strip.clear();
  strip.show();
}

void setEnabled(bool on) { s_enabled = on; }
void setStatus(Status s) { s_status = s; }

void flash(uint32_t rgb, uint16_t ms) {
  s_flashRgb = rgb;
  s_flashUntil = millis() + ms;
}

void showBattery(uint8_t pct, uint16_t ms) {
  s_battPct = pct;
  s_battUntil = millis() + ms;
}

void update() {
  if (millis() - s_lastDraw < 20) return;  // 50 fps is plenty
  s_lastDraw = millis();
  strip.setBrightness(cfg.ledBright);
  uint32_t now = millis();

  if (before(s_battUntil)) {
    // One pixel per 25 %, rounded up. Below 10 % the first pixel blinks.
    int lit = (s_battPct + 24) / 25;
    if (lit < 1) lit = 1;
    uint32_t c = battColor(s_battPct);
    bool blink = s_battPct < 10 && ((now / 250) & 1);
    for (int i = 0; i < LED_COUNT; i++) strip.setPixelColor(i, (i < lit && !blink) ? c : 0);
  } else if (before(s_flashUntil)) {
    for (int i = 0; i < LED_COUNT; i++) strip.setPixelColor(i, s_flashRgb);
  } else if (!s_enabled) {
    strip.clear();
  } else {
    switch (s_status) {
      case READY: {  // slow green breathing
        float k = 0.35f + 0.65f * (0.5f + 0.5f * sinf(now / 1500.0f * TWO_PI));
        for (int i = 0; i < LED_COUNT; i++) strip.setPixelColor(i, scale(0, 255, 0, k));
        break;
      }
      case RUNNING:  // blue chase
        for (int i = 0; i < LED_COUNT; i++)
          strip.setPixelColor(i, i == (int)((now / 90) % LED_COUNT) ? strip.Color(0, 80, 255) : strip.Color(0, 6, 20));
        break;
      case STOPPED:
        for (int i = 0; i < LED_COUNT; i++) strip.setPixelColor(i, strip.Color(255, 0, 0));
        break;
      case PAUSED: {
        bool on = (now / 500) & 1;
        for (int i = 0; i < LED_COUNT; i++) strip.setPixelColor(i, on ? strip.Color(255, 140, 0) : 0);
        break;
      }
      case NO_LINK: {
        bool on = (now / 250) & 1;
        for (int i = 0; i < LED_COUNT; i++) strip.setPixelColor(i, on ? strip.Color(160, 0, 200) : 0);
        break;
      }
    }
  }
  strip.show();
}

}  // namespace leds
