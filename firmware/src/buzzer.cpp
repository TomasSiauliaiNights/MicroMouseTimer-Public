#include "buzzer.h"
#include "config.h"
#include "settings.h"

// Passive buzzer on a LEDC PWM channel: the PWM frequency is the pitch, the duty is the volume.
// A note with freq 0 is a rest.

namespace buzzer {

struct Note { uint16_t hz, ms; };

// Start / stop melodies for the four selectable sets.
static const Note START0[] = {{2000, 90}};
static const Note STOP0[] = {{1000, 250}};
static const Note START1[] = {{1047, 70}, {1319, 70}, {1568, 120}};
static const Note STOP1[] = {{1568, 70}, {1319, 70}, {1047, 220}};
static const Note START2[] = {{880, 80}, {0, 40}, {1760, 160}};
static const Note STOP2[] = {{1760, 90}, {880, 90}, {440, 260}};
static const Note START3[] = {{1319, 70}, {1319, 70}, {0, 70}, {1319, 70}, {0, 70}, {1047, 70}, {1319, 140}};
static const Note STOP3[] = {{1047, 90}, {784, 90}, {659, 90}, {784, 90}, {1047, 300}};

// Shared sounds, same for every set.
static const Note PAUSE_N[] = {{1200, 60}, {0, 50}, {1200, 60}};
static const Note RESUME_N[] = {{1200, 60}, {1600, 90}};
static const Note RESET_N[] = {{1500, 40}};
static const Note BATT_N[] = {{2400, 50}};
static const Note ERROR_N[] = {{300, 200}};
static const Note BOOT_N[] = {{1047, 60}, {1568, 100}};

struct Seq { const Note *n; uint8_t len; };
#define SEQ(a) {a, (uint8_t)(sizeof(a) / sizeof(a[0]))}
static const Seq STARTS[4] = {SEQ(START0), SEQ(START1), SEQ(START2), SEQ(START3)};
static const Seq STOPS[4] = {SEQ(STOP0), SEQ(STOP1), SEQ(STOP2), SEQ(STOP3)};

static Seq s_cur = {nullptr, 0};
static Note s_single;
static uint8_t s_idx = 0;
static uint32_t s_until = 0;
static bool s_on = false;

#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void hw_init() { ledcAttach(PIN_BUZZ, 2000, 10); ledcWrite(PIN_BUZZ, 0); }
static void hw_tone(uint16_t hz) {
  if (!hz || !cfg.volume) { ledcWrite(PIN_BUZZ, 0); return; }
  ledcWriteTone(PIN_BUZZ, hz);
  ledcWrite(PIN_BUZZ, (512 * cfg.volume) / 100);
}
#else
static const int CH = 4;
static void hw_init() { ledcSetup(CH, 2000, 10); ledcAttachPin(PIN_BUZZ, CH); ledcWrite(CH, 0); }
static void hw_tone(uint16_t hz) {
  if (!hz || !cfg.volume) { ledcWrite(CH, 0); return; }
  ledcWriteTone(CH, hz);
  ledcWrite(CH, (512 * cfg.volume) / 100);
}
#endif

static void startNote() {
  const Note &n = s_cur.n[s_idx];
  hw_tone(n.hz);
  s_until = millis() + n.ms;
  s_on = true;
}

static void run(const Seq &s) {
  s_cur = s;
  s_idx = 0;
  startNote();
}

void begin() { hw_init(); }

void stop() { hw_tone(0); s_on = false; }

void update() {
  if (!s_on || (int32_t)(millis() - s_until) < 0) return;
  if (++s_idx >= s_cur.len) { stop(); return; }
  startNote();
}

void beep(uint16_t hz, uint16_t ms) {
  s_single = {hz, ms};
  run({&s_single, 1});
}

void play(Sound s) {
  uint8_t m = cfg.melody & 3;
  switch (s) {
    case START: run(STARTS[m]); break;
    case STOP: run(STOPS[m]); break;
    case PAUSE: run(SEQ(PAUSE_N)); break;
    case RESUME: run(SEQ(RESUME_N)); break;
    case RESET: run(SEQ(RESET_N)); break;
    case BATTERY: run(SEQ(BATT_N)); break;
    case ERROR: run(SEQ(ERROR_N)); break;
    case BOOT: run(SEQ(BOOT_N)); break;
  }
}

}  // namespace buzzer
