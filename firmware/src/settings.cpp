#include "settings.h"
#include <Preferences.h>

Settings cfg;
static Preferences prefs;
static const uint8_t SETTINGS_VER = 4;

void Settings::load() {
  prefs.begin("mtimer", true);
  uint8_t ver = prefs.getUChar("ver", 1);
  netId = prefs.getUChar("net", netId);
  channel = prefs.getUChar("chan", channel);
  prefs.getBytes("peer", peerMac, sizeof peerMac);
  sensorMode = prefs.getUChar("smode", sensorMode);
  activeLow = prefs.getBool("alow", activeLow);
  thresholdMm = prefs.getUShort("thr", thresholdMm);
  sensorBaud = prefs.getUInt("sbaud", sensorBaud);
  sensorId = prefs.getUChar("sid", sensorId);
  holdoffMs = prefs.getUShort("hold", holdoffMs);
  minRunMs = prefs.getUShort("minrun", minRunMs);
  singleGate = prefs.getBool("single", singleGate);
  melody = prefs.getUChar("mel", melody);
  volume = prefs.getUChar("vol", volume);
  ledBright = prefs.getUChar("ledbr", ledBright);
  txPower = prefs.getUChar("txpwr", txPower);
  displayPause = prefs.getBool("dpause", displayPause);
  displayNow = prefs.getBool("dnow", displayNow);
  trialS = prefs.getUShort("trial", trialS);
  dispPin = prefs.getUChar("dpin", dispPin);
  radioFallback = prefs.getBool("wfb", radioFallback);
  prefs.end();

  // v1 shipped with 20 dBm, which the SuperMini's antenna does not handle (no or flaky ESP-NOW).
  if (ver < 2 && txPower > 8) txPower = 8;
  // v3: the ESP-NOW display is on by default, so the display keeps working when the gates are wired.
  if (ver < 3) displayNow = true;
  // v4: the display never answers any more, so it cannot announce PAUSE support: on by default.
  if (ver < 4) displayPause = true;
  if (ver < SETTINGS_VER) save();
}

void Settings::save() const {
  prefs.begin("mtimer", false);
  prefs.putUChar("ver", SETTINGS_VER);
  prefs.putUChar("net", netId);
  prefs.putUChar("chan", channel);
  prefs.putBytes("peer", peerMac, sizeof peerMac);
  prefs.putUChar("smode", sensorMode);
  prefs.putBool("alow", activeLow);
  prefs.putUShort("thr", thresholdMm);
  prefs.putUInt("sbaud", sensorBaud);
  prefs.putUChar("sid", sensorId);
  prefs.putUShort("hold", holdoffMs);
  prefs.putUShort("minrun", minRunMs);
  prefs.putBool("single", singleGate);
  prefs.putUChar("mel", melody);
  prefs.putUChar("vol", volume);
  prefs.putUChar("ledbr", ledBright);
  prefs.putUChar("txpwr", txPower);
  prefs.putBool("dpause", displayPause);
  prefs.putBool("dnow", displayNow);
  prefs.putUShort("trial", trialS);
  prefs.putUChar("dpin", dispPin);
  prefs.putBool("wfb", radioFallback);
  prefs.end();
}

static bool parseMac(String v, uint8_t out[6]) {
  v.trim();
  v.toLowerCase();
  if (v == "auto" || v == "0") { memset(out, 0, 6); return true; }
  unsigned m[6];
  if (sscanf(v.c_str(), "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) return false;
  for (int i = 0; i < 6; i++) {
    if (m[i] > 255) return false;
    out[i] = m[i];
  }
  return true;
}

bool Settings::peerAuto() const {
  for (uint8_t b : peerMac) if (b) return false;
  return true;
}

String Settings::peerStr() const {
  if (peerAuto()) return "auto";
  char b[18];
  snprintf(b, sizeof b, "%02X:%02X:%02X:%02X:%02X:%02X", peerMac[0], peerMac[1], peerMac[2], peerMac[3], peerMac[4], peerMac[5]);
  return b;
}

bool Settings::set(const String &keyIn, const String &val) {
  String key = keyIn;
  key.toLowerCase();
  long n = val.toInt();
  auto in = [&](long lo, long hi) { return n >= lo && n <= hi; };

  if (key == "net" && in(0, 255)) netId = n;
  else if (key == "chan" && in(1, 13)) channel = n;
  else if (key == "peer") { if (!parseMac(val, peerMac)) return false; }
  else if (key == "sensor") {
    String v = val;
    v.toLowerCase();
    if (v == "digital" || v == "0") sensorMode = 0;
    else if (v == "serial" || v == "1") sensorMode = 1;
    else return false;
  }
  else if (key == "active") {
    String v = val;
    v.toLowerCase();
    if (v == "low" || v == "0") activeLow = true;
    else if (v == "high" || v == "1") activeLow = false;
    else return false;
  }
  else if (key == "thresh" && in(10, 4000)) thresholdMm = n;
  else if (key == "sbaud" && in(1200, 921600)) sensorBaud = n;
  else if (key == "sid" && in(0, 255)) sensorId = n;
  else if (key == "holdoff" && in(0, 10000)) holdoffMs = n;
  else if (key == "minrun" && in(0, 10000)) minRunMs = n;
  else if (key == "single" && in(0, 1)) singleGate = n;
  else if (key == "melody" && in(0, 3)) melody = n;
  else if (key == "volume" && in(0, 100)) volume = n;
  else if (key == "ledbr" && in(1, 255)) ledBright = n;
  else if (key == "txpwr" && in(2, 20)) txPower = n;
  else if (key == "disp_pause" && in(0, 1)) displayPause = n;
  else if (key == "disp_pin" && in(0, 2)) dispPin = n;
  else if (key == "fallback" && in(0, 1)) radioFallback = n;
  else if (key == "dispnow" && in(0, 1)) displayNow = n;
  else if (key == "trial" && in(10, 3600)) trialS = n;
  else return false;

  save();
  return true;
}

String Settings::json() const {
  char b[500];
  snprintf(b, sizeof b,
           "{\"net\":%u,\"chan\":%u,\"peer\":\"%s\",\"sensor\":\"%s\",\"active\":\"%s\",\"thresh\":%u,\"sbaud\":%lu,"
           "\"sid\":%u,\"holdoff\":%u,\"minrun\":%u,\"single\":%u,\"melody\":%u,\"volume\":%u,\"ledbr\":%u,"
           "\"txpwr\":%u,\"disp_pause\":%u,\"disp_pin\":%u,\"dispnow\":%u,\"fallback\":%u,\"trial\":%u}",
           netId, channel, peerStr().c_str(), sensorMode ? "serial" : "digital", activeLow ? "low" : "high",
           thresholdMm, (unsigned long)sensorBaud, sensorId, holdoffMs, minRunMs, singleGate, melody, volume,
           ledBright, txPower, displayPause, dispPin, displayNow, radioFallback, trialS);
  return String(b);
}
