#include <Arduino.h>
#include <esp_timer.h>

#include "app.h"
#include "battery.h"
#include "buzzer.h"
#include "config.h"
#include "gatelink.h"
#include "host.h"
#include "leds.h"
#include "sensor.h"
#include "settings.h"
#include <mmproto.h>

RunTimer runTimer;
TrialClock trial;
Dips dips;

// ---- DIP switches -----------------------------------------------------------------------------
static Dips readDips() {
  Dips d;
  d.startGate = !digitalRead(PIN_DIP1);
  d.led = !digitalRead(PIN_DIP2);
  d.wireless = !digitalRead(PIN_DIP3);
  d.hubStart = !digitalRead(PIN_DIP4);
  return d;
}

static bool sameDips(const Dips &a, const Dips &b) {
  return a.startGate == b.startGate && a.led == b.led && a.wireless == b.wireless && a.hubStart == b.hubStart;
}

static void applyDips() {
  leds::setEnabled(dips.led);
  gatelink::begin(!isHub(), dips.startGate, dips.wireless);
  if (!isHub()) runTimer.reset();
}

static void pollDips(int64_t now) {
  static Dips cand;
  static int64_t since = 0, lastRead = 0;
  if (now - lastRead < 50000) return;
  lastRead = now;
  Dips d = readDips();
  if (!sameDips(d, cand)) { cand = d; since = now; return; }
  // Stable for 150 ms. Not applied during a run: re-initialising the link or the role would lose it.
  bool running = isHub() && runTimer.state() == TState::RUNNING;
  if (!sameDips(cand, dips) && now - since > 150000 && !running) {
    dips = cand;
    applyDips();
    buzzer::play(buzzer::RESET);
  }
}

// ---- settings -----------------------------------------------------------------------------------
void applyConfig(const String &keyIn) {
  String key = keyIn;
  key.toLowerCase();
  runTimer.singleGate = cfg.singleGate;
  runTimer.minRunUs = (uint32_t)cfg.minRunMs * 1000;
  trial.lengthMs = (uint32_t)cfg.trialS * 1000;
  if (key == "net" || key == "chan" || key == "peer" || key == "dispnow" || key == "fallback")
    gatelink::begin(!isHub(), dips.startGate, dips.wireless);
  if (key == "txpwr") gatelink::applyTxPower();
  if (key == "disp_pin") host::reopenDisplay();
  if (key == "sensor" || key == "active" || key == "sbaud" || key == "sid" || key == "holdoff") sensor::begin();
}

void resetTimerFromHost() { runTimer.reset(); }

// ---- reset button -------------------------------------------------------------------------------
// Reset button rule, the same for both gates' buttons: held 1 s resets when no run is in progress,
// held 3 s resets a run in progress (so a bump never loses a run). Runs on the end gate; the start
// gate's button arrives here through gatelink. Returns whether the timer was reset.
static bool resetRequest(bool longHold) {
  if (longHold != (runTimer.state() == TState::RUNNING)) return false;  // short: not running; long: running
  runTimer.reset();
  leds::flash(0xFFFFFF, 150);
  return true;
}

// A command from the start gate: its reset button, or a PC plugged into it. Returns whether it was carried out.
static bool remoteResetRequest(bool longHold);
static bool remoteCommand(uint8_t cmd, uint8_t arg) {
  int64_t now = esp_timer_get_time();
  TState st = runTimer.state();
  switch (cmd) {
    case MM_CMD_RESET: return remoteResetRequest(arg == 1);
    case MM_CMD_FORCE_RESET: runTimer.reset(); return true;
    case MM_CMD_START:
      if (st != TState::READY) return false;
      runTimer.startSynced = true;
      runTimer.manualStart = true;
      runTimer.start(now);
      return true;
    case MM_CMD_STOP: runTimer.stop(now); return st == TState::RUNNING;
    case MM_CMD_PAUSE: runTimer.pause(now); return runTimer.state() == TState::PAUSED && st != TState::PAUSED;
    case MM_CMD_RESUME: runTimer.resume(now); return st == TState::PAUSED;
    case MM_CMD_TRIAL_START: trial.start(now); return true;
    case MM_CMD_TRIAL_RESET: trial.reset(); return true;
  }
  return false;
}

// The start gate's button. Wired with the radio fallback the request arrives twice (wire and radio):
// the second copy within a second gets the first one's answer instead of resetting again.
static bool remoteResetRequest(bool longHold) {
  static int64_t lastAt = -10000000;
  static bool lastLong = false, lastDone = false;
  int64_t now = esp_timer_get_time();
  if (now - lastAt < 1000000 && longHold == lastLong) return lastDone;
  lastAt = now;
  lastLong = longHold;
  lastDone = resetRequest(longHold);
  return lastDone;
}

static void pollButton(int64_t now) {
  static bool down = false;
  static uint8_t stage = 0;  // 0 = pressed, 1 = 1 s reached, 2 = 3 s reached
  static int64_t pressedAt = 0, changedAt = 0;
  bool raw = digitalRead(PIN_BTN) == LOW;

  if (!down && raw && now - changedAt > (int64_t)BTN_DEBOUNCE_MS * 1000) {
    down = true;
    stage = 0;
    pressedAt = changedAt = now;
  } else if (down && raw && stage < 2) {
    int64_t held = now - pressedAt;
    bool longHold = stage == 1 && held >= (int64_t)BTN_LONG_RUN_MS * 1000;
    if ((stage == 0 && held >= (int64_t)BTN_LONG_MS * 1000) || longHold) {
      stage++;
      if (isHub()) {
        resetRequest(longHold);
      } else {
        gatelink::requestReset(longHold);  // the end gate decides with the same rule
        leds::flash(0xFFFFFF, 150);
      }
    }
  } else if (down && !raw && now - changedAt > (int64_t)BTN_DEBOUNCE_MS * 1000) {
    down = false;
    changedAt = now;
    if (stage == 0) {  // quick press: show the battery level on the LEDs
      leds::showBattery(battery::percent(), BATT_SHOW_MS);
      buzzer::play(buzzer::BATTERY);
    }
  }
}

// ---- timer events -> sound / lights / host ------------------------------------------------------
static void onTimerEvent(RunTimer::Ev ev, int64_t us) {
  switch (ev) {
    case RunTimer::STARTED: buzzer::play(buzzer::START); leds::flash(0x00FF00, 120); break;
    case RunTimer::STOPPED_: buzzer::play(buzzer::STOP); leds::flash(0xFF0000, 120); break;
    case RunTimer::RESET_: buzzer::play(buzzer::RESET); break;
    case RunTimer::PAUSED_: buzzer::play(buzzer::PAUSE); break;
    case RunTimer::RESUMED: buzzer::play(buzzer::RESUME); break;
    case RunTimer::START_ADJ: break;
  }
  host::onTimerEvent(ev, us);
}

// ---- gate trigger from our own sensor -------------------------------------------------------------
static void onLocalTrigger(int64_t ts) {
  if (isHub()) {
    if (runTimer.state() == TState::READY) {
      runTimer.startSynced = true;
      runTimer.manualStart = false;
    }
    host::onTrigger("local", ts, true);
    runTimer.trigger(ts, dips.startGate, true);
  } else {
    // Remote gate: always forward, the hub decides. Feedback: a start gate beeps if the hub is armed,
    // a finish gate if a run is in progress.
    int8_t ps = gatelink::peerState();  // full hub state over the radio, -1 without it (then only READY / not)
    bool expected = dips.startGate ? gatelink::peerArmed()
                    : ps >= 0 ? ps == (int8_t)TState::RUNNING : gatelink::connected() && !gatelink::peerArmed();
    gatelink::sendTrigger(ts);
    if (expected) { buzzer::play(dips.startGate ? buzzer::START : buzzer::STOP); leds::flash(0x00FF00, 120); }
    else leds::flash(0xFF0000, 250);  // hub not expecting it (stopped / paused / out of reach)
  }
}

// A trigger from the remote gate (over the wire, or the radio copy).
static void remoteTrigger(int64_t ts, bool synced, bool wired) {
  bool isStart = !dips.startGate;  // the remote gate has the other sensor role
  if (runTimer.state() == TState::READY && isStart) {
    runTimer.startSynced = synced;
    runTimer.manualStart = false;
  } else if (!synced) {
    runTimer.startSynced = false;  // the finish came over an unsynced radio link: the time is approximate
  }
  runTimer.trigger(ts, isStart, wired);
}

static void updateLedStatus() {
  leds::Status st;
  if (isHub()) {
    switch (runTimer.state()) {
      case TState::READY: st = leds::READY; break;
      case TState::RUNNING: st = leds::RUNNING; break;
      case TState::STOPPED: st = leds::STOPPED; break;
      default: st = leds::PAUSED; break;
    }
  } else {
    // Mirror the end gate: its full state over the radio when that works, otherwise READY / not ready
    // from the wire's status pulses (not ready = it needs a reset: red, like STOPPED).
    int8_t ps = gatelink::peerState();
    if (ps >= 0) st = (leds::Status)ps;
    else if (gatelink::connected()) st = gatelink::peerArmed() ? leds::READY : leds::STOPPED;
    else st = leds::NO_LINK;
  }
  leds::setStatus(st);
}

// ---- Arduino ------------------------------------------------------------------------------------
void setup() {
  // Big enough for the ~1.2 KB status line and a burst of commands from the GUI (default is 256 each).
  Serial.setRxBufferSize(2048);
  Serial.setTxBufferSize(4096);
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);  // never stall the loop when no PC is listening; host.cpp writes whole lines only
  cfg.load();

  pinMode(PIN_DIP1, INPUT_PULLUP);
  pinMode(PIN_DIP2, INPUT_PULLUP);
  pinMode(PIN_DIP3, INPUT_PULLUP);
  pinMode(PIN_DIP4, INPUT_PULLUP);
  pinMode(PIN_BTN, INPUT_PULLUP);
  dips = readDips();

  battery::begin();
  buzzer::begin();
  leds::begin();
  runTimer.onEvent(onTimerEvent);
  runTimer.singleGate = cfg.singleGate;
  runTimer.minRunUs = (uint32_t)cfg.minRunMs * 1000;
  trial.lengthMs = (uint32_t)cfg.trialS * 1000;

  gatelink::setCommandHandler(remoteCommand);
  applyDips();
  sensor::begin();
  host::begin();

  leds::showBattery(battery::percent(), BATT_SHOW_MS);
  bool crashed;
  host::resetReason(&crashed);
  buzzer::play(crashed ? buzzer::ERROR : buzzer::BOOT);  // the status JSON says why ("reset")
}

void loop() {
  int64_t now = esp_timer_get_time();

  int64_t ts;
  if (sensor::poll(ts)) onLocalTrigger(ts);  // first, for latency

  gatelink::loop();
  if (!isHub() && gatelink::takeTriggerLost()) {  // the hub got this gate's trigger by neither path
    buzzer::play(buzzer::ERROR);
    leds::flash(0xFF0000, 600);
  }
  gatelink::CmdResult cr;
  if (!isHub() && gatelink::takeCmdResult(cr)) {  // the hub's answer to our reset button / a relayed PC command
    if (cr.origin == gatelink::FROM_PC) host::onCommandResult(cr.cmd, cr.result);
    else if (cr.result == 1) buzzer::play(buzzer::RESET);
    else if (cr.result == -2) { buzzer::play(buzzer::ERROR); leds::flash(0xFF0000, 600); }
  }
  if (isHub()) {
    // While the wire works, a radio copy waits up to 30 ms: the wire's exact copy normally arrives within
    // ~3 ms and replaces it, so a shown time does not have to be corrected afterwards.
    static struct { bool active; int64_t ts, at; bool synced; } hold = {};
    bool synced, wired;
    while (gatelink::pollTrigger(ts, synced, wired)) {
      host::onTrigger(wired ? "wire" : "radio", ts, synced);
      if (!wired && gatelink::wireOk()) {
        if (!hold.active || ts < hold.ts) hold = {true, ts, now, synced};
        continue;
      }
      if (wired && hold.active && llabs(ts - hold.ts) < 100000) hold.active = false;  // the wire delivered it
      remoteTrigger(ts, synced, wired);
    }
    if (hold.active && now - hold.at > 30000) {
      hold.active = false;
      remoteTrigger(hold.ts, hold.synced, false);
    }
    gatelink::setHubState((uint8_t)runTimer.state(), runTimer.state() == TState::READY);
  }

  pollButton(now);
  pollDips(now);
  battery::update();
  static int64_t lastBatt = 0;
  if (now - lastBatt > 1000000) { lastBatt = now; gatelink::setLocalBatt(battery::millivolts()); }

  updateLedStatus();
  leds::update();
  buzzer::update();
  host::loop(now);
}
