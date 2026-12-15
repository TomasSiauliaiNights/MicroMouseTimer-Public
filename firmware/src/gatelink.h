#pragma once
#include <Arduino.h>

struct MMDisp;

// Link between the two gates. One is the HUB (owns the timer, the display and the PC link): the end gate by
// default, the start gate with DIP4 on (set DIP4 the same on both gates). The other is the REMOTE gate, which
// reports its sensor to the hub. Which sensor is which (start / finish) is DIP1.
//
//  Wired (DIP3 off): two wires that idle HIGH, every signal a short LOW pulse (GPIO2 is a boot strapping
//            pin and must not be held LOW while a board resets). Outputs are open-drain with pull-ups, so a
//            DIP mismatch cannot short two outputs.
//              remote -> hub: 0.3 ms heartbeat every second, 3 ms = sensor trigger (driven from the sensor
//                interrupt, timestamped on the falling edge), 100 / 250 ms = reset button 1 s / 3 s.
//              hub -> remote: every 250 ms, 0.4 ms = READY, 1.5 ms = not ready.
//            The hub finds the trigger wire by its heartbeats, so a crossed cable works too. Each side knows
//            the wire works while the other side's pulses arrive.
//            ESP-NOW runs as well (setting "fallback", on by default) and carries the same triggers and
//            reset requests: if the wire fails, the radio copy is used; if both arrive, the wire wins.
//  Wireless (DIP3 on): ESP-NOW only (common/mmproto/mmproto.h). The hub broadcasts pings; the remote gate
//            locks onto the first hub it hears on its net id (or the one set with "SET peer") and talks to it
//            by unicast. The remote gate sends its own microsecond timestamp of the trigger and repeats it
//            until acknowledged. The hub converts it with the clock offset from the ping/pong exchange; if
//            the clock is not synced yet it holds the trigger until it is (up to 1 s).
//
// All timestamps are esp_timer_get_time() microseconds.
namespace gatelink {

// remote = this board is the remote gate (not the hub); startGate = its sensor is the start gate (DIP1).
void begin(bool remote, bool startGate, bool wirelessOnly);  // safe to call again when DIPs or settings change
void loop();

// remote gate side
void sendTrigger(int64_t localTs);
bool peerArmed();          // the hub is READY
int8_t peerState();        // hub timer state (0..3), -1 unknown (no radio)
bool takeTriggerLost();    // true once when a trigger was never acknowledged (3 s of retries)
// Reset button held on the remote gate: ask the hub to reset (longHold = held 3 s, also resets a run).
// Over the wire (a 100 / 250 ms LOW pulse) and the radio (MM_CMD_RESET).
void requestReset(bool longHold);
// A command for the hub over the radio (MM_CMD_*), acknowledged and repeated for up to 1 s. One at a
// time: a new one replaces one still waiting. False if the radio gate link is off (wired, fallback 0).
enum : uint8_t { FROM_BUTTON = 0, FROM_PC = 1 };
bool sendCommand(uint8_t cmd, uint8_t arg, uint8_t origin);
// The hub's answer to the last command, once. result: 1 = done, 0 = refused, -2 = no answer.
// (A reset button press that the wire delivered gives no result when the radio fails.)
struct CmdResult { int8_t result; uint8_t cmd, origin; };
bool takeCmdResult(CmdResult &r);
// Remote gate: the hub's latest display packet (its timer state), and when it arrived. False until one did.
bool mirror(MMDisp &p, int64_t &at);

// hub side
bool pollTrigger(int64_t &hubTs, bool &synced, bool &wired);  // wired = came over the wire (exact)
void setHubState(uint8_t state, bool armed);
// Runs a command from the remote gate (MM_CMD_*, wire reset pulses arrive as MM_CMD_RESET); returns whether
// it was carried out.
void setCommandHandler(bool (*fn)(uint8_t cmd, uint8_t arg));
void sendDisplay(MMDisp &pkt, bool changed);  // broadcast to ESP-NOW displays (if the radio is on)

// both
bool connected();          // the wire or the radio works
bool wireOk();             // the other gate's pulses arrive on the wire
bool clockSynced();
int32_t offsetUs();        // remote gate clock minus hub clock
int32_t rttUs();
int32_t syncErrUs();       // spread of the best offset samples: a rough bound on the start time error
uint16_t peerBattMv();     // 0 = unknown
void setLocalBatt(uint16_t mv);
const char *modeName();    // "wired" / "espnow"
void applyTxPower();       // after a txpwr change

struct Diag {
  bool up;                // esp_now_init succeeded
  int initErr;            // esp_now_init result (0 = ok)
  uint32_t txOk, txFail;  // send results from the WiFi driver (unicast: failed = no ACK after retries)
  uint32_t rx, rxDrop;    // packets accepted / rejected (bad size, magic, version or net id)
  uint32_t foreign;       // valid packets from boards we are not locked to
  bool conflict;          // another board with our hub / remote role is on the same net id (DIP4 mismatch?)
  bool roleClash;         // the other gate has the same sensor role (both start or both end gates: DIP1)
  uint32_t trigTx, trigAck, trigLost, trigRx;  // remote: sent / acknowledged / given up;  hub: received
  uint8_t channel;
  char mac[18];           // this board
  char peer[18];          // locked peer, "" = none
  bool wire, wireOk;      // wire in use / the other side's pulses arrive
  bool radio, radioOk;    // ESP-NOW gate link in use / the other gate heard within the last second
  bool wireCrossed;       // hub: the trigger wire is on LINK_B (crossed cable)
  bool peerWireOk;        // remote: the hub reports our heartbeats arriving (from its pings)
  int32_t wireAgeMs;      // since the last pulse from the other side, -1 = never
};
Diag diag();

}  // namespace gatelink
