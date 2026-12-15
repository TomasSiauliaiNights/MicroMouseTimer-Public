#include "gatelink.h"
#include "config.h"
#include "sensor.h"
#include "settings.h"
#include <WiFi.h>
#include <esp_now.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <mmproto.h>
#include <rom/ets_sys.h>
#include <soc/gpio_reg.h>

namespace gatelink {

// ---- wire timing (LOW pulses on lines that idle HIGH) ----------------------------------------------
// remote gate -> hub ("trigger" wire)
static const int64_t HB_US = 300;                // heartbeat, every HB_EVERY_US
static const int64_t HB_EVERY_US = 1000000;
static const int64_t PULSE_US = 3000;            // sensor trigger
static const int64_t RESET_SHORT_US = 100000, RESET_LONG_US = 250000;  // reset button held 1 s / 3 s
// hub -> remote gate ("status" wire), every ST_EVERY_US
static const int64_t ST_ARMED_US = 400, ST_IDLE_US = 1500, ST_EVERY_US = 250000;
// receivers
static const int64_t W_HB_MIN = 150, W_HB_MAX = 900;           // heartbeat
static const int64_t W_TRIG_MIN = 1000, W_TRIG_MAX = 30000;    // sensor trigger
static const int64_t W_RST_SHORT = 60000, W_RST_LONG = 175000, W_RST_MAX = 400000;
static const int64_t W_ST_SPLIT = 800, W_ST_MAX = 3000;        // status: < split = armed
static const int64_t WIRE_OK_US = 2500000;       // a wire is "up" if the other side's pulses arrived this recently
static const int64_t WIRE_LOST_US = 5000000;     // hub: forget which pin is the input after this much silence

// ---- radio timing ------------------------------------------------------------------------------------------
static const int64_t CMD_RETRY_US = 50000, CMD_GIVEUP_US = 1000000;
static const int64_t TRIG_RETRY_US = 20000;      // remote gate: resend an unacknowledged trigger
static const int64_t TRIG_GIVEUP_US = 3000000;
static const int64_t RELOCK_US = 3000000;        // silence before another board may take over the link
static const int64_t DEFER_US = 1000000;         // hub: wait this long for a clock sync before using an unsynced trigger
static const int64_t FAST_PING_US = 20000;       // hub: ping interval while a trigger waits for a sync
static const int64_t ONE_WAY_US = 1000;          // unsynced fallback: assumed radio latency
static const int64_t SYNC_WINDOW_US = 2000000;   // clock samples older than this are not used (crystal drift)
static const int64_t MAX_RTT_US = 30000;
static const int64_t CONFLICT_US = 5000000;
static const int64_t DISP_REPEAT_US = 30000;

static const uint8_t BCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static const uint8_t PINS[2] = {PIN_LINK_A, PIN_LINK_B};

static bool s_remote = false, s_up = false;
static bool s_wire = false;   // the two wires are in use (DIP3 off)
static bool s_link = false;   // ESP-NOW gate link in use: the only link (DIP3 on) or the fallback for the wire
static bool s_nowUp = false;  // ESP-NOW running (gate link and / or display)
static int s_initErr = 0;
static volatile uint32_t s_txOk = 0, s_txFail = 0, s_rxOk = 0, s_rxDrop = 0;
static uint32_t s_foreign = 0, s_trigTx = 0, s_trigAck = 0, s_trigLost = 0, s_trigRx = 0;
static uint16_t s_boot = 0;
static int64_t s_conflictAt = -1000000000000LL;
static int64_t s_clashAt = -1000000000000LL;  // the other gate has the same sensor role (DIP1 set alike)
static bool s_startGate = false;              // this board's sensor is the start gate

static uint8_t s_hubState = 0;
static bool s_hubArmed = false;
static uint16_t s_localBatt = 0, s_peerBatt = 0;
static bool (*s_cmdHandler)(uint8_t cmd, uint8_t arg) = nullptr;

static inline bool IRAM_ATTR pinLow(int pin) { return !((REG_READ(GPIO_IN_REG) >> pin) & 1); }

// ---- triggers handed to the main loop (hub) -------------------------------------------------------
static volatile bool s_wiredPending = false;
static volatile int64_t s_wiredTs = 0;
static volatile uint8_t s_wiredReset = 0;  // 1 / 2 = remote gate reset button (short / long hold)
struct Out { int64_t ts; bool synced; };
static Out s_out[4];
static uint8_t s_outH = 0, s_outT = 0;

static void deliver(int64_t ts, bool synced) {
  int64_t now = esp_timer_get_time();
  if (ts > now + 5000) { ts = now; synced = false; }  // well in the future: the clock estimate is off
  uint8_t n = (s_outH + 1) & 3;
  if (n == s_outT) return;
  s_out[s_outH] = {ts, synced};
  s_outH = n;
}

// ---- wire, hub ---------------------------------------------------------------------------------------------
// Until the remote gate's heartbeats show which pin is the trigger wire, both pins are inputs (pull-up: the
// lines idle HIGH and stay HIGH if nothing is connected). Then the other pin becomes the status output.
struct WireIn { volatile int64_t fallAt, lastHb; volatile uint32_t hb; };
static WireIn s_in[2];
static volatile int8_t s_inPin = -1;  // index into PINS of the trigger wire, -1 = not known yet
static volatile int64_t s_wiredLast = -1000000000LL;
static int64_t s_lastStatus = 0;

static void IRAM_ATTR edge(uint8_t i) {
  if (s_inPin >= 0 && s_inPin != (int8_t)i) return;  // that pin is our output now
  int64_t t = esp_timer_get_time();
  WireIn &w = s_in[i];
  if (pinLow(PINS[i])) {
    w.fallAt = t;
    return;
  }
  int64_t f = w.fallAt;
  w.fallAt = 0;
  if (!f) return;
  int64_t len = t - f;
  if (len >= W_HB_MIN && len < W_HB_MAX) {
    w.hb++;
    w.lastHb = t;
  } else if (len >= W_TRIG_MIN && len < W_TRIG_MAX) {
    if (f - s_wiredLast > 20000) {
      s_wiredLast = f;
      s_wiredTs = f;  // the falling edge is the moment of the trigger
      s_wiredPending = true;
    }
    w.lastHb = t;  // any valid pulse shows the wire works
  } else if (len >= W_RST_SHORT && len < W_RST_MAX) {
    s_wiredReset = len < W_RST_LONG ? 1 : 2;
    w.lastHb = t;
  }
}
static void IRAM_ATTR edgeA() { edge(0); }
static void IRAM_ATTR edgeB() { edge(1); }

static void hubWireListen() {  // both pins inputs, waiting for heartbeats
  s_inPin = -1;
  for (uint8_t i = 0; i < 2; i++) {
    s_in[i] = {0, 0, 0};
    pinMode(PINS[i], INPUT_PULLUP);
  }
  attachInterrupt(digitalPinToInterrupt(PIN_LINK_A), edgeA, CHANGE);
  attachInterrupt(digitalPinToInterrupt(PIN_LINK_B), edgeB, CHANGE);
}

static void hubWireLoop(int64_t now) {
  if (s_inPin < 0) {
    for (uint8_t i = 0; i < 2; i++) {
      if (s_in[i].hb < 2 || now - s_in[i].lastHb > WIRE_OK_US) continue;
      s_inPin = i;  // found the trigger wire: the other one carries our status
      uint8_t out = PINS[1 - i];
      detachInterrupt(digitalPinToInterrupt(out));
      pinMode(out, OUTPUT_OPEN_DRAIN | PULLUP);  // only ever pulls LOW: safe even if the other side drives this wire
      digitalWrite(out, HIGH);
      break;
    }
  } else if (now - s_in[s_inPin].lastHb > WIRE_LOST_US) {
    detachInterrupt(digitalPinToInterrupt(PIN_LINK_A));
    detachInterrupt(digitalPinToInterrupt(PIN_LINK_B));
    hubWireListen();  // cable unplugged or swapped: find it again
  }
  if (s_wiredReset) {
    bool longHold = s_wiredReset == 2;
    s_wiredReset = 0;
    if (s_cmdHandler) s_cmdHandler(MM_CMD_RESET, longHold ? 1 : 0);
  }
  // status pulse: short = READY, long = not ready. Blocks for at most 1.5 ms, the wire is timed by interrupts.
  if (s_inPin >= 0 && now - s_lastStatus >= ST_EVERY_US) {
    s_lastStatus = now;
    uint8_t out = PINS[1 - s_inPin];
    digitalWrite(out, LOW);
    delayMicroseconds(s_hubArmed ? ST_ARMED_US : ST_IDLE_US);
    digitalWrite(out, HIGH);
  }
}

static bool hubWireOk(int64_t now) { return s_inPin >= 0 && now - s_in[s_inPin].lastHb < WIRE_OK_US; }

// ---- wire, remote gate -----------------------------------------------------------------------------------
static volatile bool s_pulsing = false;      // a trigger / reset pulse is on LINK_A
static volatile bool s_resetPulse = false;   // it is a reset request: keep its length
static volatile bool s_hbActive = false;     // a heartbeat pulse is on LINK_A
static volatile int64_t s_pulseEnd = 0, s_hookTs = -1;
static int64_t s_lastHb = 0;
static volatile int64_t s_stFall = 0, s_stAt = -1000000000LL;  // status pulses from the hub
static volatile bool s_stArmed = false;

// Called from the sensor interrupt, so the edge leaves this board with no loop latency.
static void IRAM_ATTR wiredPulseFromIsr(int64_t t) {
  if (s_resetPulse) return;  // shortening a reset pulse could turn it into a start trigger
  if (s_hbActive) {
    // A heartbeat is LOW right now: give the hub a fresh falling edge at the real trigger time.
    REG_WRITE(GPIO_OUT_W1TS_REG, 1u << PIN_LINK_A);
    ets_delay_us(20);
  }
  REG_WRITE(GPIO_OUT_W1TC_REG, 1u << PIN_LINK_A);
  s_pulseEnd = t + PULSE_US;
  s_hookTs = t;
  s_pulsing = true;
}

static void IRAM_ATTR statusEdge() {
  int64_t t = esp_timer_get_time();
  if (pinLow(PIN_LINK_B)) {
    s_stFall = t;
    return;
  }
  int64_t f = s_stFall;
  s_stFall = 0;
  if (!f) return;
  int64_t len = t - f;
  if (len < W_HB_MIN || len > W_ST_MAX) return;
  s_stArmed = len < W_ST_SPLIT;
  s_stAt = t;
}

static bool remoteWireOk(int64_t now) { return now - s_stAt < WIRE_OK_US; }

static void remoteWireLoop(int64_t now) {
  if (s_pulsing && now >= s_pulseEnd) {
    digitalWrite(PIN_LINK_A, HIGH);
    s_pulsing = false;
    s_resetPulse = false;
  }
  if (!s_pulsing && now - s_lastHb >= HB_EVERY_US) {
    s_lastHb = now;
    s_hbActive = true;
    REG_WRITE(GPIO_OUT_W1TC_REG, 1u << PIN_LINK_A);
    delayMicroseconds(HB_US);
    s_hbActive = false;
    if (!s_pulsing) REG_WRITE(GPIO_OUT_W1TS_REG, 1u << PIN_LINK_A);  // a trigger started meanwhile keeps it LOW
  }
}

// ---- ESP-NOW receive queue (filled in the WiFi task) -------------------------------------------------
struct Rx { uint8_t mac[6]; uint8_t len; uint8_t d[48]; int64_t t; };
static Rx s_q[8];
static volatile uint8_t s_qh = 0, s_qt = 0;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static void handleRx(const uint8_t *mac, const uint8_t *d, int len) {
  int64_t t = esp_timer_get_time();
  if (!mmHdrOk(d, len, cfg.netId) || len > (int)sizeof(Rx::d) || mmSizeOf(((const MMHdr *)d)->type) != len) {
    s_rxDrop++;
    return;
  }
  s_rxOk++;
  portENTER_CRITICAL(&s_mux);
  uint8_t n = (s_qh + 1) & 7;
  if (n != s_qt) {
    Rx &r = s_q[s_qh];
    memcpy(r.mac, mac, 6);
    memcpy(r.d, d, len);
    r.len = len;
    r.t = t;
    s_qh = n;
  }
  portEXIT_CRITICAL(&s_mux);
}
#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void onRx(const esp_now_recv_info_t *info, const uint8_t *d, int len) { handleRx(info->src_addr, d, len); }
static void onSent(const wifi_tx_info_t *, esp_now_send_status_t st) { (st == ESP_NOW_SEND_SUCCESS ? s_txOk : s_txFail)++; }
#else
static void onRx(const uint8_t *mac, const uint8_t *d, int len) { handleRx(mac, d, len); }
static void onSent(const uint8_t *, esp_now_send_status_t st) { (st == ESP_NOW_SEND_SUCCESS ? s_txOk : s_txFail)++; }
#endif

static void sendTo(const uint8_t *mac, const void *p, size_t len) {
  if (!s_nowUp) return;
  if (esp_now_send(mac, (const uint8_t *)p, len) != ESP_OK) s_txFail++;
}

static void fillHdr(MMHdr &h, uint8_t type) {
  h.magic = MM_MAGIC;
  h.proto = MM_PROTO;
  h.net = cfg.netId;
  h.type = type;
  h.role = s_remote ? MM_ROLE_REMOTE : MM_ROLE_HUB;
  h.rsv = s_startGate ? MM_HF_START_GATE : 0;
  h.boot = s_boot;
}

// ---- peer lock ----------------------------------------------------------------------------------------
static uint8_t s_peer[6];
static bool s_havePeer = false;
static int64_t s_peerHeard = -1000000000LL;
static uint16_t s_peerBoot = 0;
static bool s_peerBootKnown = false;

static bool sameMac(const uint8_t *a, const uint8_t *b) { return memcmp(a, b, 6) == 0; }
static void resetSync();

static void lockPeer(const uint8_t *mac) {
  if (s_havePeer) esp_now_del_peer(s_peer);
  memcpy(s_peer, mac, 6);
  s_havePeer = true;
  s_peerBootKnown = false;
  esp_now_peer_info_t p = {};
  memcpy(p.peer_addr, mac, 6);
  p.channel = 0;  // current channel
  p.ifidx = WIFI_IF_STA;
  p.encrypt = false;
  esp_now_add_peer(&p);
  resetSync();
}

// True if a packet from `mac` belongs to our link. Locks onto a new board when allowed.
static bool acceptFrom(const uint8_t *mac, int64_t now) {
  if (!cfg.peerAuto()) {
    if (!sameMac(mac, cfg.peerMac)) { s_foreign++; return false; }
    if (!s_havePeer || !sameMac(mac, s_peer)) lockPeer(mac);
    return true;
  }
  if (s_havePeer && sameMac(mac, s_peer)) return true;
  if (s_havePeer && now - s_peerHeard < RELOCK_US) { s_foreign++; return false; }
  lockPeer(mac);
  return true;
}

static bool radioOk(int64_t now) { return s_link && now - s_peerHeard < (int64_t)LINK_LOST_MS * 1000; }

// ---- hub: clock sync --------------------------------------------------------------------------------
struct Sample { int64_t off, rtt, at; };
static Sample s_samp[16];
static uint8_t s_nSamp = 0, s_sampHead = 0;
static int64_t s_off = 0, s_rtt = 0;
static bool s_synced = false;
static int64_t s_lastPing = 0;

static void resetSync() {
  s_nSamp = s_sampHead = 0;
  s_synced = false;
  s_off = s_rtt = 0;
}

static void addSample(int64_t off, int64_t rtt, int64_t now) {
  s_samp[s_sampHead] = {off, rtt, now};
  s_sampHead = (s_sampHead + 1) & 15;
  if (s_nSamp < 16) s_nSamp++;
  // Trust the recent sample with the lowest round trip: it had the least queueing delay, and the
  // true offset is within +-rtt/2 of its estimate.
  int64_t best = INT64_MAX;
  int n = 0;
  for (uint8_t i = 0; i < s_nSamp; i++) {
    if (now - s_samp[i].at > SYNC_WINDOW_US) continue;
    n++;
    if (s_samp[i].rtt < best) { best = s_samp[i].rtt; s_off = s_samp[i].off; s_rtt = best; }
  }
  s_synced = n >= 2;
}

static bool syncFresh(int64_t now) {
  if (!s_synced) return false;
  for (uint8_t i = 0; i < s_nSamp; i++) if (now - s_samp[i].at <= SYNC_WINDOW_US) return true;
  return false;
}

// hub: a trigger waiting for the clock sync
static struct { bool active; int64_t ts, txAt, rxAt, until; } s_defer = {};
// hub: recently handled triggers (boot << 16 | seq), for de-duplication of the retries
static uint32_t s_seen[8];
static uint8_t s_seenN = 0;

static void notePeerBoot(uint16_t boot) {
  if (s_peerBootKnown && boot == s_peerBoot) return;
  if (s_peerBootKnown) resetSync();  // the remote gate rebooted: its clock restarted
  s_peerBoot = boot;
  s_peerBootKnown = true;
}

static void hubRx(const Rx &r, int64_t now) {
  const MMHdr &h = *(const MMHdr *)r.d;
  if (h.role == MM_ROLE_HUB) { s_conflictAt = now; return; }  // another hub on our net id (DIP4 set differently?)
  if (h.role != MM_ROLE_REMOTE) return;
  if (!acceptFrom(r.mac, now)) return;
  s_peerHeard = now;
  if (((h.rsv & MM_HF_START_GATE) != 0) == s_startGate) s_clashAt = now;  // two start gates or two end gates

  if (h.type == MM_PONG) {
    const MMPong &p = *(const MMPong *)r.d;
    s_peerBatt = p.mv;
    notePeerBoot(h.boot);
    int64_t t0 = p.t0, t1 = p.t1, t2 = p.t2, t3 = r.t;
    int64_t rtt = (t3 - t0) - (t2 - t1);
    if (rtt < 0 || rtt > MAX_RTT_US || t3 - t0 > 1000000) return;  // stale or nonsense
    addSample(((t1 - t0) + (t2 - t3)) / 2, rtt, now);
  } else if (h.type == MM_CMD) {
    const MMCmd &c = *(const MMCmd *)r.d;
    static uint32_t lastKey = 0;
    static uint8_t lastDone = 0;
    uint32_t key = ((uint32_t)h.boot << 16) | c.seq;
    if (key != lastKey) {  // not a retry of the command we just handled
      lastKey = key;
      lastDone = s_cmdHandler && s_cmdHandler(c.cmd, c.arg);
    }
    MMCmdAck a = {};
    fillHdr(a.h, MM_CMD_ACK);
    a.seq = c.seq;
    a.done = lastDone;
    a.state = s_hubState;
    sendTo(s_peer, &a, sizeof a);
  } else if (h.type == MM_TRIG) {
    const MMTrig &p = *(const MMTrig *)r.d;
    MMTrigAck a = {};
    fillHdr(a.h, MM_TRIG_ACK);
    a.seq = p.seq;
    a.state = s_hubState;
    sendTo(s_peer, &a, sizeof a);

    uint32_t key = ((uint32_t)h.boot << 16) | p.seq;
    for (uint32_t k : s_seen) if (k == key) return;  // a retry we already handled (boot is never 0, so neither is key)
    s_seen[s_seenN++ & 7] = key;
    s_trigRx++;

    notePeerBoot(h.boot);
    if (syncFresh(now)) {
      deliver(p.ts - s_off, true);
    } else if (!s_defer.active || p.ts < s_defer.ts) {
      s_defer = {true, p.ts, p.txAt, r.t, now + DEFER_US};
      s_lastPing = 0;  // ping right away
    }
  }
}

static void hubLoop(int64_t now) {
  if (s_defer.active) {
    if (syncFresh(now)) {
      deliver(s_defer.ts - s_off, true);
      s_defer.active = false;
    } else if (now >= s_defer.until) {
      // No sync: place the trigger by how long ago the remote gate said it happened when it sent this copy.
      deliver(s_defer.rxAt - (s_defer.txAt - s_defer.ts) - ONE_WAY_US, false);
      s_defer.active = false;
    }
  }
  int64_t every = s_defer.active ? FAST_PING_US : (int64_t)LINK_PING_MS * 1000;
  if (now - s_lastPing >= every) {
    s_lastPing = now;
    MMPing p = {};
    fillHdr(p.h, MM_PING);
    p.t0 = esp_timer_get_time();
    p.state = s_hubState;
    p.flags = (s_hubArmed ? 1 : 0) | (hubWireOk(now) ? 2 : 0);
    p.mv = s_localBatt;
    sendTo(BCAST, &p, sizeof p);  // broadcast: lets the remote gate find us; no MAC retries to skew the timing
  }
}

// ---- remote gate (radio) -----------------------------------------------------------------------------------
static uint8_t s_peerState = 0;
static bool s_peerArmed = false, s_havePeerState = false, s_peerWireOk = false;
static bool s_lostFlag = false;
static uint16_t s_seq = 0;
static struct { bool active; uint16_t seq; uint8_t cmd, arg, origin; int64_t first, next; } s_cmd = {};
static CmdResult s_cmdResult = {-1, 0, 0};
static struct { bool have; MMDisp p; int64_t at; } s_mirror = {};
struct Pending { bool active; uint16_t seq; int64_t ts, first, next; };
static Pending s_pend[4];

static void sendCmd() {
  MMCmd c = {};
  fillHdr(c.h, MM_CMD);
  c.seq = s_cmd.seq;
  c.cmd = s_cmd.cmd;
  c.arg = s_cmd.arg;
  sendTo(s_havePeer ? s_peer : BCAST, &c, sizeof c);
}

static void remoteRx(const Rx &r, int64_t now) {
  const MMHdr &h = *(const MMHdr *)r.d;
  if (h.role == MM_ROLE_REMOTE) { s_conflictAt = now; return; }  // another remote gate on our net id (DIP4?)
  if (h.role != MM_ROLE_HUB) return;
  if (h.type == MM_DISP) {  // the hub's timer, for a PC plugged into this gate; only from our own hub
    if (s_havePeer && sameMac(r.mac, s_peer)) s_mirror = {true, *(const MMDisp *)r.d, r.t};
    return;
  }
  if (h.type != MM_PING && h.type != MM_TRIG_ACK && h.type != MM_CMD_ACK) return;
  if (!acceptFrom(r.mac, now)) return;
  s_peerHeard = now;
  if (((h.rsv & MM_HF_START_GATE) != 0) == s_startGate) s_clashAt = now;

  if (h.type == MM_PING) {
    const MMPing &p = *(const MMPing *)r.d;
    s_peerState = p.state;
    s_peerArmed = p.flags & 1;
    s_peerWireOk = p.flags & 2;
    s_havePeerState = true;
    s_peerBatt = p.mv;
    MMPong o = {};
    fillHdr(o.h, MM_PONG);
    o.t0 = p.t0;
    o.t1 = r.t;
    o.mv = s_localBatt;
    o.t2 = esp_timer_get_time();
    sendTo(s_peer, &o, sizeof o);
  } else if (h.type == MM_CMD_ACK) {
    const MMCmdAck &a = *(const MMCmdAck *)r.d;
    s_peerState = a.state;
    if (s_cmd.active && a.seq == s_cmd.seq) {
      s_cmd.active = false;
      s_cmdResult = {(int8_t)(a.done ? 1 : 0), s_cmd.cmd, s_cmd.origin};
    }
  } else {
    const MMTrigAck &a = *(const MMTrigAck *)r.d;
    s_peerState = a.state;
    for (Pending &p : s_pend)
      if (p.active && p.seq == a.seq) { p.active = false; s_trigAck++; }
  }
}

static void sendTrig(Pending &p) {
  MMTrig t = {};
  fillHdr(t.h, MM_TRIG);
  t.seq = p.seq;
  t.ts = p.ts;
  t.txAt = esp_timer_get_time();
  sendTo(s_havePeer ? s_peer : BCAST, &t, sizeof t);
  s_trigTx++;
}

static void remoteLoop(int64_t now) {
  bool wireCovers = s_wire && remoteWireOk(now);  // the wire delivered it: a radio failure is not an error
  if (s_cmd.active) {
    if (now - s_cmd.first > CMD_GIVEUP_US) {
      s_cmd.active = false;
      bool wireSent = s_cmd.cmd == MM_CMD_RESET && s_cmd.origin == FROM_BUTTON && wireCovers;
      s_cmdResult = {(int8_t)(wireSent ? -1 : -2), s_cmd.cmd, s_cmd.origin};
    } else if (now >= s_cmd.next) {
      sendCmd();
      s_cmd.next = now + CMD_RETRY_US;
    }
  }
  for (Pending &p : s_pend) {
    if (!p.active) continue;
    if (now - p.first > TRIG_GIVEUP_US) {
      p.active = false;
      s_trigLost++;
      if (!wireCovers) s_lostFlag = true;
    } else if (now >= p.next) {
      sendTrig(p);
      p.next = now + TRIG_RETRY_US;
    }
  }
}

// ---- display broadcast (hub) ------------------------------------------------------------------------------
static MMDisp s_disp;
static uint8_t s_dispLeft = 0;
static int64_t s_dispAt = 0, s_dispMade = 0;

void sendDisplay(MMDisp &pkt, bool changed) {
  if (!s_nowUp || s_remote) return;
  fillHdr(pkt.h, MM_DISP);
  sendTo(BCAST, &pkt, sizeof pkt);
  if (changed) {  // broadcasts are not acknowledged: repeat state changes
    s_disp = pkt;
    s_dispLeft = 2;
    s_dispMade = s_dispAt = esp_timer_get_time();
  }
}

static void dispLoop(int64_t now) {
  if (!s_dispLeft || now - s_dispAt < DISP_REPEAT_US) return;
  s_dispAt = now;
  s_dispLeft--;
  MMDisp p = s_disp;
  if (p.state == MM_RUNNING) p.elapsedMs += (uint32_t)((now - s_dispMade) / 1000);
  sendTo(BCAST, &p, sizeof p);
}

// ---- public ---------------------------------------------------------------------------------------------
void begin(bool remote, bool startGate, bool wirelessOnly) {
  if (s_up) {
    if (s_nowUp) {
      s_nowUp = false;
      esp_now_deinit();
      WiFi.mode(WIFI_OFF);
    }
    detachInterrupt(digitalPinToInterrupt(PIN_LINK_A));
    detachInterrupt(digitalPinToInterrupt(PIN_LINK_B));
    sensor::setIsrHook(nullptr);
    pinMode(PIN_LINK_A, INPUT_PULLUP);
    pinMode(PIN_LINK_B, INPUT_PULLUP);
  }
  if (!s_boot) s_boot = (uint16_t)(esp_random() | 1);
  s_remote = remote;
  s_startGate = startGate;
  s_wire = !wirelessOnly;
  s_link = wirelessOnly || cfg.radioFallback;
  s_up = true;
  s_wiredPending = false;
  s_wiredReset = 0;
  s_outH = s_outT = 0;
  s_qh = s_qt = 0;
  resetSync();
  s_havePeer = false;
  s_peerBootKnown = false;
  s_havePeerState = false;
  s_peerWireOk = false;
  s_peerHeard = -1000000000LL;
  s_defer.active = false;
  s_pulsing = s_resetPulse = s_hbActive = false;
  s_stAt = -1000000000LL;
  s_dispLeft = 0;
  for (Pending &p : s_pend) p.active = false;
  s_cmd.active = false;
  s_cmdResult = {-1, 0, 0};
  s_mirror.have = false;

  bool radio = s_link || (!remote && cfg.displayNow);
  if (radio) {
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_promiscuous(true);  // makes the channel change stick while not connected to an AP
    esp_wifi_set_channel(cfg.channel, WIFI_SECOND_CHAN_NONE);
    esp_wifi_set_promiscuous(false);
    s_nowUp = true;  // for applyTxPower
    applyTxPower();
    s_initErr = esp_now_init();
    s_nowUp = s_initErr == ESP_OK;
    if (s_nowUp) {
      esp_now_register_recv_cb(onRx);
      esp_now_register_send_cb(onSent);
      esp_now_peer_info_t peer = {};
      memcpy(peer.peer_addr, BCAST, 6);
      peer.channel = 0;
      peer.ifidx = WIFI_IF_STA;
      peer.encrypt = false;
      esp_now_add_peer(&peer);
    }
  }

  if (!s_wire) return;
  // Both wires idle HIGH and every signal is a short LOW pulse: GPIO2 (LINK_B) is a boot strapping pin and
  // must not be held LOW while either board resets. Outputs are open-drain with pull-ups at both ends.
  if (remote) {
    pinMode(PIN_LINK_A, OUTPUT_OPEN_DRAIN | PULLUP);  // only ever pulls LOW (see above)
    digitalWrite(PIN_LINK_A, HIGH);
    pinMode(PIN_LINK_B, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(PIN_LINK_B), statusEdge, CHANGE);
    sensor::setIsrHook(wiredPulseFromIsr);
    s_lastHb = 0;
  } else {
    hubWireListen();
  }
}

void loop() {
  if (!s_up) return;
  int64_t now = esp_timer_get_time();

  if (s_wire) {
    if (s_remote) remoteWireLoop(now);
    else hubWireLoop(now);
  }
  if (!s_nowUp) return;

  while (s_qt != s_qh) {
    Rx r;
    portENTER_CRITICAL(&s_mux);
    r = s_q[s_qt];
    s_qt = (s_qt + 1) & 7;
    portEXIT_CRITICAL(&s_mux);
    if (!s_link) {  // radio is only on for the display; still notice a second hub
      if (((const MMHdr *)r.d)->role == MM_ROLE_HUB && !s_remote) s_conflictAt = now;
      continue;
    }
    if (s_remote) remoteRx(r, now);
    else hubRx(r, now);
  }
  dispLoop(now);

  if (!s_link) return;
  if (s_remote) remoteLoop(now);
  else hubLoop(now);
}

void sendTrigger(int64_t localTs) {
  if (!s_up || !s_remote) return;
  if (s_link) {  // the radio copy: the only path wireless, the fallback when wired
    Pending *slot = nullptr;
    for (Pending &p : s_pend) if (!p.active) { slot = &p; break; }
    if (!slot) {  // all busy: replace the newest, keep the oldest (it is the one that starts the run)
      slot = &s_pend[0];
      for (Pending &p : s_pend) if (p.first > slot->first) slot = &p;
    }
    int64_t now = esp_timer_get_time();
    *slot = {true, ++s_seq, localTs, now, now + TRIG_RETRY_US};
    sendTrig(*slot);
  }
  if (s_wire && localTs != s_hookTs && !s_resetPulse) {  // not already sent from the sensor interrupt
    digitalWrite(PIN_LINK_A, LOW);
    s_pulseEnd = esp_timer_get_time() + PULSE_US;
    s_pulsing = true;
  }
}

void requestReset(bool longHold) {
  if (!s_up || !s_remote) return;
  int64_t now = esp_timer_get_time();
  sendCommand(MM_CMD_RESET, longHold ? 1 : 0, FROM_BUTTON);
  if (s_wire) {
    s_resetPulse = true;
    digitalWrite(PIN_LINK_A, LOW);  // overrides a trigger pulse in progress: the button wins
    s_pulseEnd = now + (longHold ? RESET_LONG_US : RESET_SHORT_US);
    s_pulsing = true;
  }
}

bool sendCommand(uint8_t cmd, uint8_t arg, uint8_t origin) {
  if (!s_up || !s_remote || !s_link || !s_nowUp) return false;
  int64_t now = esp_timer_get_time();
  s_cmd = {true, ++s_seq, cmd, arg, origin, now, now + CMD_RETRY_US};
  sendCmd();
  return true;
}

bool takeCmdResult(CmdResult &r) {
  if (s_cmdResult.result == -1) return false;
  r = s_cmdResult;
  s_cmdResult.result = -1;
  return true;
}

bool mirror(MMDisp &p, int64_t &at) {
  if (!s_mirror.have) return false;
  p = s_mirror.p;
  at = s_mirror.at;
  return true;
}

void setCommandHandler(bool (*fn)(uint8_t cmd, uint8_t arg)) { s_cmdHandler = fn; }

bool takeTriggerLost() {
  bool l = s_lostFlag;
  s_lostFlag = false;
  return l;
}

bool peerArmed() {
  int64_t now = esp_timer_get_time();
  if (s_wire && remoteWireOk(now)) return s_stArmed;  // the wire is the main source
  return radioOk(now) && s_havePeerState && s_peerArmed;
}

int8_t peerState() {
  int64_t now = esp_timer_get_time();
  return (radioOk(now) && s_havePeerState) ? (int8_t)s_peerState : -1;
}

bool pollTrigger(int64_t &hubTs, bool &synced, bool &wired) {
  if (s_wiredPending) {
    noInterrupts();
    hubTs = s_wiredTs;
    s_wiredPending = false;
    interrupts();
    synced = wired = true;
    return true;
  }
  if (s_outT == s_outH) return false;
  hubTs = s_out[s_outT].ts;
  synced = s_out[s_outT].synced;
  wired = false;
  s_outT = (s_outT + 1) & 3;
  return true;
}

void setHubState(uint8_t state, bool armed) {
  s_hubState = state;
  s_hubArmed = armed;
}

bool wireOk() {
  if (!s_wire) return false;
  int64_t now = esp_timer_get_time();
  return s_remote ? remoteWireOk(now) : hubWireOk(now);
}

bool connected() { return wireOk() || radioOk(esp_timer_get_time()); }

bool clockSynced() { return s_link ? syncFresh(esp_timer_get_time()) : true; }
int32_t offsetUs() { return (int32_t)s_off; }
int32_t rttUs() { return (int32_t)s_rtt; }
int32_t syncErrUs() { return s_link ? (int32_t)(s_rtt / 2) : 0; }
uint16_t peerBattMv() { return radioOk(esp_timer_get_time()) ? s_peerBatt : 0; }
void setLocalBatt(uint16_t mv) { s_localBatt = mv; }

const char *modeName() {
  if (s_wire && s_link) return "wired+espnow";
  return s_wire ? "wired" : "espnow";
}

void applyTxPower() {
  if (s_nowUp) esp_wifi_set_max_tx_power(cfg.txPower * 4);  // units of 0.25 dBm
}

static void macStr(char *out, const uint8_t *m) {
  snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

Diag diag() {
  Diag d = {};
  int64_t now = esp_timer_get_time();
  d.up = s_nowUp;
  d.initErr = s_initErr;
  d.txOk = s_txOk;
  d.txFail = s_txFail;
  d.rx = s_rxOk;
  d.rxDrop = s_rxDrop;
  d.foreign = s_foreign;
  d.conflict = now - s_conflictAt < CONFLICT_US;
  d.trigTx = s_trigTx;
  d.trigAck = s_trigAck;
  d.trigLost = s_trigLost;
  d.trigRx = s_trigRx;
  uint8_t ch = 0;
  wifi_second_chan_t sc;
  uint8_t m[6] = {};
  if (s_nowUp) {
    esp_wifi_get_channel(&ch, &sc);
    esp_wifi_get_mac(WIFI_IF_STA, m);
  }
  d.channel = ch;
  macStr(d.mac, m);
  if (s_havePeer) macStr(d.peer, s_peer);
  d.wire = s_wire;
  d.wireOk = wireOk();
  d.radio = s_link;
  d.radioOk = radioOk(now);
  d.wireCrossed = !s_remote && s_inPin == 1;
  d.roleClash = now - s_clashAt < CONFLICT_US;
  d.peerWireOk = s_peerWireOk;
  int64_t last = s_remote ? s_stAt : (s_inPin >= 0 ? s_in[s_inPin].lastHb : -1000000000LL);
  d.wireAgeMs = s_wire && last > 0 ? (int32_t)((now - last) / 1000) : -1;
  return d;
}

}  // namespace gatelink
