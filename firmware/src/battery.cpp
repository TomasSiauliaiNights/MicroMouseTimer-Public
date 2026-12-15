#include "battery.h"
#include "config.h"

namespace battery {

static float s_mv = 0;
static uint32_t s_last = 0;
static bool s_init = false;

// Open-circuit LiPo cell voltage (mV) -> percent.
static const struct { uint16_t mv; uint8_t pct; } CURVE[] = {
    {3270, 0},  {3610, 5},  {3690, 10}, {3710, 15}, {3730, 20}, {3750, 25}, {3770, 30},
    {3790, 35}, {3800, 40}, {3820, 45}, {3840, 50}, {3850, 55}, {3870, 60}, {3910, 65},
    {3950, 70}, {3980, 75}, {4020, 80}, {4080, 85}, {4110, 90}, {4150, 95}, {4200, 100}};

static float sample() {
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(PIN_VBAT);
  float pin_mv = sum / 16.0f;
  return pin_mv * (BATT_R_TOP_K + BATT_R_BOT_K) / BATT_R_BOT_K;
}

void begin() {
  analogSetPinAttenuation(PIN_VBAT, ADC_11db);
  s_mv = sample();
  s_init = true;
}

void update() {
  if (!s_init || millis() - s_last < 100) return;
  s_last = millis();
  s_mv += (sample() - s_mv) * 0.1f;  // light smoothing
}

uint16_t millivolts() { return (uint16_t)s_mv; }

uint8_t percent() { return percentFromMv((uint16_t)s_mv); }

uint8_t percentFromMv(uint16_t mv) {
  float cell = (float)mv / BATT_CELLS;
  const int n = sizeof(CURVE) / sizeof(CURVE[0]);
  if (cell <= CURVE[0].mv) return 0;
  if (cell >= CURVE[n - 1].mv) return 100;
  for (int i = 1; i < n; i++) {
    if (cell <= CURVE[i].mv) {
      float f = (cell - CURVE[i - 1].mv) / (float)(CURVE[i].mv - CURVE[i - 1].mv);
      return (uint8_t)(CURVE[i - 1].pct + f * (CURVE[i].pct - CURVE[i - 1].pct) + 0.5f);
    }
  }
  return 100;
}

}  // namespace battery
