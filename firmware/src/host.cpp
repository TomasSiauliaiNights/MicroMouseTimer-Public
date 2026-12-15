#include "host.h"
#include "app.h"
#include "battery.h"
#include "buzzer.h"
#include "config.h"
#include "gatelink.h"
#include "leds.h"
#include "sensor.h"
#include "settings.h"
#include "tof.h"
#include <esp_rom_gpio.h>
#include <esp_system.h>
#include <mmproto.h>
#include <soc/gpio_sig_map.h>

namespace host {

static String s_rx;
static int64_t s_lastTick = 0, s_lastStatus = 0, s_lastDisp = 0, s_lastDispNow = 0;
static uint16_t s_dispSeq = 0;

// ---- display (minirace-timer firmware: RESET / SYNC <ms> / FINISH <ms> / TITLE <text> / PAUSE <ms>) ----
static void disp(const String &line) {
  if (!isHub()) return;
  Serial0.print(line);
  Serial0.print('\n');
}

static void dispState(int64_t now) {
  switch (runTimer.state()) {
    case TState::READY: disp("TITLE READY"); break;
    case TState::RUNNING: disp("SYNC " + String((long)(runTimer.elapsedUs(now) / 1000))); break;
    case TState::STOPPED: disp("FINISH " + String((long)(runTimer.elapsedUs(now) / 1000))); break;
    case TState::PAUSED: {
      long ms = runTimer.elapsedUs(now) / 1000;
      // Elapsed time is 0 when paused from READY: show the status text instead of a time.
      if (ms == 0) disp("TITLE PAUSED");
      else disp((cfg.displayPause ? "PAUSE " : "FINISH ") + String(ms));
      break;
    }
  }
}

// "TRIAL <ms left> <0 idle | 1 running | 2 expired>": display/ firmware only (disp_pause), the older
// minirace display does not know it.
static void dispTrial(int64_t now) {
  if (!cfg.displayPause) return;
  disp("TRIAL " + String((long)trial.leftMs(now)) + " " + String((int)trial.state(now)));
}

// ESP-NOW display (HUB75 firmware in display/): one self-contained state packet, broadcast.
static void dispNow(int64_t now, bool changed) {
  if (!isHub()) return;
  if (changed) s_dispSeq++;
  MMDisp p = {};
  p.state = (uint8_t)runTimer.state();
  p.flags = (runTimer.startSynced ? MM_DF_SYNCED : 0) | (gatelink::connected() ? MM_DF_LINK : 0) |
            (runTimer.manualStart ? MM_DF_MANUAL : 0);
  p.seq = s_dispSeq;
  p.elapsedMs = (uint32_t)(runTimer.elapsedUs(now) / 1000);
  p.trialState = (uint8_t)trial.state(now);
  p.trialLeftMs = (uint32_t)trial.leftMs(now);
  p.battPct = battery::percent();
  uint16_t pmv = gatelink::peerBattMv();
  p.peerPct = pmv ? battery::percentFromMv(pmv) : 255;
  gatelink::sendDisplay(p, changed);
  s_lastDispNow = now;
}

// ---- remote gate: the hub's timer for a PC plugged into this gate -------------------------------------
// Mirrored from the hub's ESP-NOW display packets (needs the radio: wireless, or wired with fallback).
// The PC gets the same events and status fields as from the hub, so the GUI works on either gate.
static const char *STATE_NAMES[] = {"READY", "RUNNING", "STOPPED", "PAUSED"};
static const char *TRIAL_NAMES[] = {"idle", "running", "expired"};
static struct { bool have; MMDisp p; int64_t at; uint8_t state = 255, trial = 255; } s_mir;

static bool mirrorFresh(int64_t now) { return !isHub() && s_mir.have && now - s_mir.at < 3000000; }

static int64_t mirrorUs(int64_t now) {
  int64_t us = (int64_t)s_mir.p.elapsedMs * 1000;
  if (s_mir.p.state == MM_RUNNING) us += now - s_mir.at;
  return us;
}

static int64_t mirrorTrialLeftMs(int64_t now) {
  int64_t left = s_mir.p.trialLeftMs;
  if (s_mir.p.trialState == MM_TRIAL_RUNNING) left = max<int64_t>(0, left - (now - s_mir.at) / 1000);
  return left;
}

// ---- JSON out ---------------------------------------------------------------------------------
static uint32_t s_usbDropped = 0;

// Write a whole line or nothing. A line that does not fit in the USB buffer (PC not reading) is
// dropped rather than split: a split line corrupts the next one too and the GUI loses both.
static void emit(const String &line) {
  if (Serial.availableForWrite() < (int)line.length() + 1) {
    s_usbDropped++;
    return;
  }
  Serial.write((const uint8_t *)line.c_str(), line.length());
  Serial.write('\n');
}

static String statusJson(int64_t now) {
  String s;
  s.reserve(900);
  s += "{\"evt\":\"status\",\"fw\":\"" FW_VERSION "\",\"role\":\"";
  s += dips.startGate ? "start" : "end";
  s += "\",\"hub\":";
  s += isHub() ? "1" : "0";
  s += ",\"link\":\"";
  s += gatelink::modeName();
  s += "\",\"state\":\"";
  bool mir = mirrorFresh(now);
  if (isHub()) s += runTimer.name();
  else s += mir && s_mir.p.state <= MM_PAUSED ? STATE_NAMES[s_mir.p.state] : "GATE";  // GATE = remote gate without timer data
  s += "\",\"us\":";
  s += String((long)(isHub() ? runTimer.elapsedUs(now) : mir ? mirrorUs(now) : 0));
  s += ",\"relay\":" + String(mir ? 1 : 0);
  s += ",\"vbat_mv\":" + String(battery::millivolts());
  s += ",\"pct\":" + String(battery::percent());
  s += ",\"dip\":[" + String(dips.startGate) + "," + String(dips.led) + "," + String(dips.wireless) + "," + String(dips.hubStart) + "]";
  s += ",\"peer\":{\"ok\":" + String(gatelink::connected() ? 1 : 0);
  s += ",\"vbat_mv\":" + String(gatelink::peerBattMv());
  s += ",\"synced\":" + String(gatelink::clockSynced() ? 1 : 0);
  s += ",\"armed\":" + String(gatelink::peerArmed() ? 1 : 0);  // remote gate: the hub is READY
  s += ",\"offset_us\":" + String(gatelink::offsetUs());
  s += ",\"rtt_us\":" + String(gatelink::rttUs());
  s += ",\"sync_err_us\":" + String(gatelink::syncErrUs());
  gatelink::Diag dg = gatelink::diag();
  s += String(",\"mac\":\"") + dg.peer + "\",\"conflict\":" + String(dg.conflict ? 1 : 0);
  s += ",\"role_clash\":" + String(dg.roleClash ? 1 : 0);
  s += ",\"wire\":{\"on\":" + String(dg.wire ? 1 : 0) + ",\"ok\":" + String(dg.wireOk ? 1 : 0) +
       ",\"age_ms\":" + String(dg.wireAgeMs) + ",\"crossed\":" + String(dg.wireCrossed ? 1 : 0) +
       ",\"peer_ok\":" + String(dg.peerWireOk ? 1 : 0) + "}";
  s += ",\"radio\":{\"on\":" + String(dg.radio ? 1 : 0) + ",\"ok\":" + String(dg.radioOk ? 1 : 0) + "}";
  s += ",\"trig_tx\":" + String(dg.trigTx) + ",\"trig_ack\":" + String(dg.trigAck) + ",\"trig_lost\":" + String(dg.trigLost) +
       ",\"trig_rx\":" + String(dg.trigRx) + "}";
  s += ",\"espnow\":{\"up\":" + String(dg.up ? 1 : 0) + ",\"err\":" + String(dg.initErr) + ",\"tx_ok\":" + String(dg.txOk) +
       ",\"tx_fail\":" + String(dg.txFail) + ",\"rx\":" + String(dg.rx) + ",\"rx_drop\":" + String(dg.rxDrop) +
       ",\"foreign\":" + String(dg.foreign) + ",\"ch\":" + String(dg.channel) + ",\"mac\":\"" + dg.mac + "\"}";
  sensor::Diag sd = sensor::diag();
  s += ",\"sensor\":{\"mode\":\"" + String(sensor::serialMode() ? "serial" : "digital") + "\"";
  s += ",\"mm\":" + String(sensor::distanceMm());
  s += ",\"broken\":" + String(sensor::beamBroken() ? 1 : 0);
  s += ",\"replies\":" + String(sd.replies) + ",\"echo\":" + String(sd.echo ? 1 : 0);
  s += ",\"timeouts\":" + String(sd.timeouts) + "}";
  s += ",\"reset\":\"" + String(resetReason()) + "\"";
  s += ",\"usb_drop\":" + String(s_usbDropped);
  if (isHub())
    s += ",\"trial\":{\"state\":\"" + String(trial.name(now)) + "\",\"left_ms\":" + String((long)trial.leftMs(now)) +
         ",\"len_ms\":" + String((long)trial.lengthMs) + "}";
  else if (mir && s_mir.p.trialState <= MM_TRIAL_EXPIRED)
    s += ",\"trial\":{\"state\":\"" + String(TRIAL_NAMES[s_mir.p.trialState]) + "\",\"left_ms\":" +
         String((long)mirrorTrialLeftMs(now)) + "}";
  s += ",\"cfg\":" + cfg.json() + "}";
  return s;
}

void onTimerEvent(RunTimer::Ev ev, int64_t us) {
  int64_t now = esp_timer_get_time();
  switch (ev) {
    case RunTimer::STARTED:
      emit(String("{\"evt\":\"start\",\"synced\":") + (runTimer.startSynced ? 1 : 0) +
           ",\"manual\":" + (runTimer.manualStart ? 1 : 0) + ",\"us\":" + String((long)(runTimer.elapsedUs(now))) + "}");
      break;
    case RunTimer::STOPPED_:
      emit("{\"evt\":\"stop\",\"us\":" + String((long)us) + "}");
      break;
    case RunTimer::RESET_:
      emit("{\"evt\":\"reset\"}");
      break;
    case RunTimer::PAUSED_:
      emit("{\"evt\":\"pause\",\"us\":" + String((long)us) + "}");
      break;
    case RunTimer::RESUMED:
      emit("{\"evt\":\"resume\",\"us\":" + String((long)us) + "}");
      break;
    case RunTimer::START_ADJ:  // us: 0 = an earlier start arrived late, 1 = the wire's timestamp replaced the radio's
      emit(String("{\"evt\":\"start_adj\",\"why\":\"") + (us ? "wire" : "earlier") + "\",\"us\":" +
           String((long)runTimer.elapsedUs(now)) + "}");
      break;
  }
  if (ev == RunTimer::RESET_) disp("RESET");
  dispState(now);
  s_lastDisp = now;
  dispNow(now, true);
  s_lastStatus = 0;  // send a fresh status right away
}

void onTrigger(const char *src, int64_t ts, bool synced) {
  char b[96];
  snprintf(b, sizeof b, "{\"evt\":\"trig\",\"src\":\"%s\",\"t_us\":%lld,\"synced\":%d}", src, (long long)ts,
           synced ? 1 : 0);
  emit(b);
}

const char *resetReason(bool *abnormal) {
  const char *r = "?";
  bool bad = true;
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: r = "power on"; bad = false; break;
    case ESP_RST_EXT: r = "reset pin"; bad = false; break;
    case ESP_RST_SW: r = "restart"; bad = false; break;
    case ESP_RST_DEEPSLEEP: r = "sleep"; bad = false; break;
    case ESP_RST_PANIC: r = "crash"; break;
    case ESP_RST_INT_WDT: r = "interrupt watchdog"; break;
    case ESP_RST_TASK_WDT: r = "task watchdog"; break;
    case ESP_RST_WDT: r = "watchdog"; break;
    case ESP_RST_BROWNOUT: r = "brownout (supply dipped)"; break;
    default: break;
  }
  if (abnormal) *abnormal = bad;
  return r;
}

// Remote gate: turn the hub's state changes into the same PC events the hub sends.
static void mirrorLoop(int64_t now) {
  MMDisp p;
  int64_t at;
  if (isHub() || !gatelink::mirror(p, at) || (s_mir.have && at == s_mir.at)) return;
  uint8_t prev = s_mir.state;
  s_mir.have = true;
  s_mir.p = p;
  s_mir.at = at;
  long us = (long)mirrorUs(now);
  if (p.state != prev && prev != 255) {  // the first packet only sets the scene (the status does that for the GUI)
    switch (p.state) {
      case MM_RUNNING:
        if (prev == MM_PAUSED) emit("{\"evt\":\"resume\",\"us\":" + String(us) + "}");
        else emit(String("{\"evt\":\"start\",\"synced\":") + ((p.flags & MM_DF_SYNCED) ? 1 : 0) + ",\"manual\":" +
                  ((p.flags & MM_DF_MANUAL) ? 1 : 0) + ",\"us\":" + String(us) + "}");
        break;
      case MM_STOPPED: emit("{\"evt\":\"stop\",\"us\":" + String(us) + "}"); break;
      case MM_PAUSED: emit("{\"evt\":\"pause\",\"us\":" + String(us) + "}"); break;
      case MM_READY: emit(prev == MM_PAUSED ? String("{\"evt\":\"resume\",\"us\":0}") : String("{\"evt\":\"reset\"}")); break;
    }
    s_lastStatus = 0;
  }
  if (p.trialState != s_mir.trial && s_mir.trial != 255 && p.trialState <= MM_TRIAL_EXPIRED)
    emit("{\"evt\":\"trial\",\"state\":\"" + String(TRIAL_NAMES[p.trialState]) + "\",\"left_ms\":" +
         String((long)mirrorTrialLeftMs(now)) + "}");
  s_mir.state = p.state;
  s_mir.trial = p.trialState;
}

void onCommandResult(uint8_t cmd, int8_t result) {
  static const char *N[] = {"?", "RESET", "RESET", "START", "STOP", "PAUSE", "RESUME", "TRIAL START", "TRIAL RESET"};
  const char *name = cmd <= MM_CMD_TRIAL_RESET ? N[cmd] : "?";
  if (result == 0) emit(String("ERR the hub refused ") + name + " (not possible in its current state)");
  else if (result == -2) emit(String("ERR the hub did not answer ") + name + " (no radio link)");
}

// ---- commands ---------------------------------------------------------------------------------
static const char HELP[] =
    "RESET | START | STOP | PAUSE | RESUME   timer control (on the remote gate: sent to the hub)\n"
    "STATUS | GET                            status / settings JSON\n"
    "SET <key> <value>                       net chan sensor active thresh sbaud sid holdoff minrun\n"
    "                                        single melody volume ledbr txpwr disp_pause disp_pin dispnow fallback\n"
    "                                        trial peer\n"
    "PLAY START|STOP|PAUSE|RESUME|RESET|BATT|ERROR   BEEP <hz> <ms>\n"
    "SENS R <reg> | W <reg> <val> | SAVE | RESTART | RESET | MODE <0 serial|1 digital|2 pwm>\n"
    "     SETUP <ms> <lo> <hi> | APPLY <ms> <lo> <hi> | PROBE | BAUD <rate> | INFO | CATCH [s]\n"
    "TRIAL START | RESET                     10-minute trial countdown (length: SET trial <s>)\n"
    "DISP <text>                             raw line to the UART display\n"
    "REBOOT";

static String token(String &s) {
  s.trim();
  int sp = s.indexOf(' ');
  String t = sp < 0 ? s : s.substring(0, sp);
  s = sp < 0 ? String() : s.substring(sp + 1);
  s.trim();
  return t;
}

static const char NO_ANSWER[] =
    "ERR the sensor did not answer. A sensor in digital mode (factory default) ignores commands: SENS CATCH, "
    "or SENS PROBE if it is in serial mode at another baud rate";

static void cmdSensInner(String args);
static bool s_sensReinit = false;  // a command changed this board's sensor mode

static void cmdSens(String args) {
  if (runTimer.state() == TState::RUNNING) { emit("ERR busy (a run is in progress)"); return; }
  s_sensReinit = false;
  sensor::configBegin();  // opens the sensor UART for the command even if this board is in digital mode
  cmdSensInner(args);
  sensor::configEnd();
  if (s_sensReinit) sensor::begin();
}

// Write one sensor register and read it back. Reports the failure itself.
static bool writeChecked(uint8_t reg, uint16_t val, const char *what) {
  uint16_t rb = 0;
  if (!sensor::writeReg(reg, val)) {
    emit(String("ERR the sensor did not accept ") + what + " (register " + String(reg, HEX) + "). " +
         "If nothing answers at all, press Catch sensor first");
    return false;
  }
  if (!sensor::readReg(reg, rb) || rb != val) {
    emit(String("ERR ") + what + " reads back as " + String(rb) + " instead of " + String(val));
    return false;
  }
  return true;
}

static void cmdSensInner(String args) {
  String sub = token(args);
  sub.toUpperCase();

  if (sub == "R") {
    uint16_t v;
    if (sensor::readReg(strtol(token(args).c_str(), nullptr, 16), v)) emit("OK " + String(v, HEX));
    else emit(NO_ANSWER);
  } else if (sub == "W") {
    String r = token(args), v = token(args);
    emit(sensor::writeReg(strtol(r.c_str(), nullptr, 16), strtol(v.c_str(), nullptr, 16)) ? "OK" : NO_ANSWER);
  } else if (sub == "SAVE") {
    emit(sensor::command('S') ? "OK saved" : NO_ANSWER);
  } else if (sub == "RESTART") {
    emit(sensor::command('U') ? "OK restarting: the sensor boots into its saved IO mode" : NO_ANSWER);
  } else if (sub == "RESET") {
    emit(sensor::command('Z') ? "OK factory settings (not saved yet: SENS SAVE)" : NO_ANSWER);
  } else if (sub == "CATCH") {
    long s = token(args).toInt();
    if (s <= 0) s = 20;
    emit("OK unplug the sensor and plug it back in within " + String(s) + " s ...");
    emit(sensor::catchSerial(s * 1000) ? "OK sensor caught: serial mode, 9600 baud, id 0 (until it restarts)"
                                       : "ERR no sensor answered: check SIG wiring and the pull-up, then try again");
  } else if (sub == "MODE") {
    long m = token(args).toInt();
    if (m < 0 || m > 2) { emit("ERR usage: SENS MODE 0 (serial) | 1 (digital) | 2 (pwm)"); return; }
    emit(sensor::writeReg(tof::REG_IO_MODE, m) ? "OK (takes effect after SAVE + RESTART)" : NO_ANSWER);
  } else if (sub == "PROBE") {
    uint8_t id = 0;
    uint32_t b = sensor::probe(id);
    if (!b) {
      sensor::Diag d = sensor::diag();
      emit(d.echo ? "ERR no answer at any baud rate (sensor not in serial mode? hold SIG LOW while powering it)"
                            : "ERR no answer, and our own bytes do not come back: check the SIG wiring and the pull-up");
      return;
    }
    if (id != cfg.sensorId) cfg.set("sid", String(id));
    if (b != cfg.sensorBaud) { cfg.set("sbaud", String(b)); sensor::begin(); }
    emit("OK sensor answers at " + String(b) + " baud, id " + String(id));
  } else if (sub == "BAUD") {
    String err;
    long b = token(args).toInt();
    if (sensor::changeBaud(b, err)) { sensor::begin(); emit("OK sensor and board now at " + String(b)); }
    else emit("ERR " + err);
  } else if (sub == "INFO") {
    static const uint8_t regs[] = {tof::REG_STATUS, tof::REG_DIST_MM, tof::REG_SIGNAL, tof::REG_AMBIENT, tof::REG_SIGMA,
                                   tof::REG_DETECT, tof::REG_IO_MODE, tof::REG_ID, tof::REG_BAUD, tof::REG_SAMPLE_MS,
                                   tof::REG_CHECKS, tof::REG_MAX_MM, tof::REG_DET_MODE, tof::REG_DET_INVERT,
                                   tof::REG_DET_LOW, tof::REG_DET_HIGH};
    String out = "{\"evt\":\"sensinfo\"";
    for (uint8_t r : regs) {
      uint16_t v;
      char k[8];
      snprintf(k, sizeof k, "r%02X", r);
      out += String(",\"") + k + "\":" + (sensor::readReg(r, v) ? String(v) : String("null"));
    }
    emit(out + "}");
  } else if (sub == "APPLY") {
    // The whole setup in one go: detection window, sampling time, then make the sensor boot in
    // digital mode, save and restart it. Every write is read back before anything is saved.
    long ms = token(args).toInt(), lo = token(args).toInt(), hi = token(args).toInt();
    if (ms < 5 || ms > 50 || lo < 0 || hi <= lo || hi > 4000) { emit("ERR usage: SENS APPLY <5..50 ms> <from mm> <to mm>"); return; }
    if (!writeChecked(tof::REG_SAMPLE_MS, ms, "the sampling time") ||
        !writeChecked(tof::REG_DET_MODE, 2, "detection mode 2 (window)") ||
        !writeChecked(tof::REG_DET_INVERT, 0, "output not inverted") ||
        !writeChecked(tof::REG_DET_LOW, lo, "the window start") ||
        !writeChecked(tof::REG_DET_HIGH, hi, "the window end") ||
        !writeChecked(tof::REG_MAX_MM, max<long>(500, hi + 50), "the maximum distance") ||
        !writeChecked(tof::REG_IO_MODE, 1, "IO mode 1 (digital)"))
      return;
    if (!sensor::command('S')) { emit("ERR the sensor did not confirm the save"); return; }
    if (!sensor::command('U')) { emit("ERR saved, but the restart was not confirmed: unplug and replug the sensor"); return; }
    delay(300);  // restart ~50 ms after the reply, boot up to 50 ms; keep the trigger input off meanwhile
    if (cfg.sensorMode != 0) cfg.set("sensor", "digital");
    s_sensReinit = true;
    char b[140];
    snprintf(b, sizeof b, "OK saved: sampling %ld ms, window %ld-%ld mm, digital mode. The sensor restarted; "
                          "put a hand in the gate to check it.", ms, lo, hi);
    emit(b);
  } else if (sub == "SETUP") {
    // Detection window for the digital output: HIGH while lo < distance < hi. Fast sampling.
    long ms = token(args).toInt(), lo = token(args).toInt(), hi = token(args).toInt();
    if (ms < 5 || ms > 50 || lo < 0 || hi <= lo || hi > 4095) { emit("ERR usage: SENS SETUP <5..50 ms> <lo mm> <hi mm>"); return; }
    bool ok = sensor::writeReg(tof::REG_SAMPLE_MS, ms) && sensor::writeReg(tof::REG_DET_MODE, 2) &&
              sensor::writeReg(tof::REG_DET_INVERT, 0) && sensor::writeReg(tof::REG_DET_LOW, lo) &&
              sensor::writeReg(tof::REG_DET_HIGH, hi) && sensor::writeReg(tof::REG_MAX_MM, max<long>(500, hi)) &&
              sensor::command('S');
    emit(ok ? "OK saved to the sensor" : NO_ANSWER);
  } else {
    emit("ERR SENS " + sub);
  }
}

static void handleLine(String line) {
  line.trim();
  if (line.isEmpty()) return;
  int64_t now = esp_timer_get_time();
  String rest = line;
  String cmd = token(rest);
  cmd.toUpperCase();

  // On the remote gate, timer commands go to the hub over the radio. True = handled (relayed or refused).
  auto relayed = [&](uint8_t c) {
    if (isHub()) return false;
    if (gatelink::sendCommand(c, 0, gatelink::FROM_PC)) emit("OK (sent to the hub)");
    else emit("ERR no radio link to the hub: plug the PC into the hub gate, or SET fallback 1");
    return true;
  };

  if (cmd == "RESET") { if (!relayed(MM_CMD_FORCE_RESET)) { runTimer.reset(); emit("OK"); } }
  else if (cmd == "START") {
    if (!relayed(MM_CMD_START)) {
      if (runTimer.state() == TState::READY) { runTimer.startSynced = true; runTimer.manualStart = true; }
      runTimer.start(now);
      emit("OK");
    }
  }
  else if (cmd == "TRIAL") {
    String sub = token(rest);
    sub.toUpperCase();
    if (sub != "START" && sub != "RESET") { emit("ERR TRIAL START | RESET"); return; }
    if (relayed(sub == "START" ? MM_CMD_TRIAL_START : MM_CMD_TRIAL_RESET)) return;
    if (sub == "START") trial.start(now);
    else trial.reset();
    emit("OK");
  }
  else if (cmd == "STOP") { if (!relayed(MM_CMD_STOP)) { runTimer.stop(now); emit("OK"); } }
  else if (cmd == "PAUSE") { if (!relayed(MM_CMD_PAUSE)) { runTimer.pause(now); emit("OK"); } }
  else if (cmd == "RESUME") { if (!relayed(MM_CMD_RESUME)) { runTimer.resume(now); emit("OK"); } }
  else if (cmd == "STATUS") emit(statusJson(now));
  else if (cmd == "GET") emit("{\"evt\":\"cfg\",\"cfg\":" + cfg.json() + "}");
  else if (cmd == "SET") {
    String k = token(rest);
    if (cfg.set(k, rest)) { applyConfig(k); emit("OK"); }
    else emit("ERR bad key or value");
  }
  else if (cmd == "PLAY") {
    rest.toUpperCase();
    if (rest == "START") buzzer::play(buzzer::START);
    else if (rest == "STOP") buzzer::play(buzzer::STOP);
    else if (rest == "PAUSE") buzzer::play(buzzer::PAUSE);
    else if (rest == "RESUME") buzzer::play(buzzer::RESUME);
    else if (rest == "RESET") buzzer::play(buzzer::RESET);
    else if (rest == "BATT") buzzer::play(buzzer::BATTERY);
    else if (rest == "ERROR") buzzer::play(buzzer::ERROR);
    else { emit("ERR"); return; }
    emit("OK");
  }
  else if (cmd == "BEEP") {
    long hz = token(rest).toInt(), ms = rest.toInt();
    if (hz < 50 || hz > 20000 || ms < 1 || ms > 5000) { emit("ERR usage: BEEP <hz> <ms>"); return; }
    buzzer::beep(hz, ms);
    emit("OK");
  }
  else if (cmd == "SENS") cmdSens(rest);
  else if (cmd == "DISP") { disp(rest); emit("OK"); }
  else if (cmd == "REBOOT") { emit("OK"); delay(50); ESP.restart(); }
  else if (cmd == "HELP") emit(HELP);
  else emit("ERR " + line);
}

// Transmit only. By default the TX signal goes out on both connector pins, so the cable direction does not
// matter (the display/ firmware only listens, on both of its pins). An old display that transmits back
// must use disp_pin 1 or 2, or its TX would drive against ours.
static void openDisplay() {
  uint8_t tx = cfg.dispPin == 2 ? PIN_DISP_RX : PIN_DISP_TX;
  Serial0.begin(DISP_BAUD, SERIAL_8N1, -1, tx);
  if (cfg.dispPin == 0) {
    pinMode(PIN_DISP_RX, OUTPUT);
    esp_rom_gpio_connect_out_signal(PIN_DISP_RX, U0TXD_OUT_IDX, false, false);
  }
}

void reopenDisplay() {
  Serial0.end();
  pinMode(PIN_DISP_RX, INPUT);
  pinMode(PIN_DISP_TX, INPUT);
  openDisplay();
  if (isHub()) dispState(esp_timer_get_time());
}

void begin() {
  openDisplay();
  s_rx.reserve(96);
  if (isHub()) { disp("RESET"); disp("TITLE READY"); }
}

// Trial clock: report every change (start, reset, time up) and warn a minute before the end.
static void trialLoop(int64_t now) {
  static uint8_t lastSt = 0;
  static bool warned = false;
  if (!isHub()) return;
  uint8_t st = trial.state(now);
  int64_t left = trial.leftMs(now);
  if (st == TrialClock::RUNNING && left <= 60000 && !warned) {
    warned = true;
    buzzer::beep(1800, 250);
  }
  if (st == lastSt) return;
  if (st == TrialClock::EXPIRED) buzzer::play(buzzer::ERROR);
  if (st != TrialClock::RUNNING) warned = false;
  lastSt = st;
  emit("{\"evt\":\"trial\",\"state\":\"" + String(trial.name(now)) + "\",\"left_ms\":" + String((long)left) +
       ",\"len_ms\":" + String((long)trial.lengthMs) + "}");
  dispTrial(now);
  dispNow(now, true);
}

void loop(int64_t now) {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') { handleLine(s_rx); s_rx = ""; }
    else if (c != '\r' && s_rx.length() < 120) s_rx += c;
  }

  mirrorLoop(now);
  bool running = isHub() ? runTimer.state() == TState::RUNNING : mirrorFresh(now) && s_mir.p.state == MM_RUNNING;
  if (running && now - s_lastTick >= 100000) {
    s_lastTick = now;
    emit("{\"evt\":\"tick\",\"us\":" + String((long)(isHub() ? runTimer.elapsedUs(now) : mirrorUs(now))) + "}");
  }
  if (now - s_lastStatus >= 1000000) {
    s_lastStatus = now;
    emit(statusJson(now));
  }
  // Keep the display in step: a small correction while running, a refresh otherwise (covers a display reboot).
  int64_t dispEvery = running ? 250000 : 1000000;
  if (now - s_lastDisp >= dispEvery) {
    s_lastDisp = now;
    dispState(now);
    dispTrial(now);
  }
  trialLoop(now);
  if (now - s_lastDispNow >= (running ? 100000 : 500000)) dispNow(now, false);
}

}  // namespace host
