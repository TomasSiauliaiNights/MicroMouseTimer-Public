#pragma once
#include <stdint.h>

// ESP-NOW wire format shared by the gate firmware (ESP32-C3) and the HUB75 display (ESP32-S3).
// One gate is the HUB (owns the timer, the display and the PC link: the end gate by default, the start gate
// with DIP4 on), the other is the REMOTE gate that reports its sensor to the hub.
// Every packet starts with MMHdr. A receiver drops anything with the wrong magic, protocol
// version, network id or size, so a board with older firmware is ignored instead of misread.
//
//   hub    -> broadcast  MM_PING     every 200 ms: clock sync + hub state (remote gate LEDs)
//   remote -> hub        MM_PONG     reply to a ping, carries the remote gate's clock
//   remote -> hub        MM_TRIG     the remote gate's sensor trigger, repeated every 20 ms until acknowledged
//   hub    -> remote     MM_TRIG_ACK acknowledges one trigger (by seq)
//   hub    -> broadcast  MM_DISP     display state, 10/s while running, 2/s otherwise, 3x burst on change
//                                    (the remote gate reads it too, to show the timer on a PC plugged into it)
//   remote -> hub        MM_CMD      reset button on the remote gate, or a PC command relayed by it; repeated
//                                    until acknowledged
//   hub    -> remote     MM_CMD_ACK  acknowledges one command and says whether it was carried out
//
// All clocks are esp_timer_get_time() microseconds of the SENDER.

static const uint8_t MM_MAGIC = 0xA7;
static const uint8_t MM_PROTO = 3;

enum : uint8_t { MM_ROLE_HUB = 0, MM_ROLE_REMOTE = 1, MM_ROLE_DISPLAY = 2 };
enum : uint8_t { MM_HF_START_GATE = 1 };  // MMHdr.rsv: the sender's sensor is the start gate (DIP1 on)
enum : uint8_t { MM_PING = 1, MM_PONG = 2, MM_TRIG = 3, MM_TRIG_ACK = 4, MM_DISP = 5, MM_CMD = 6, MM_CMD_ACK = 7 };

// Timer states, same numbering as the gate firmware's TState.
enum : uint8_t { MM_READY = 0, MM_RUNNING = 1, MM_STOPPED = 2, MM_PAUSED = 3 };

struct __attribute__((packed)) MMHdr {
  uint8_t magic, proto, net, type, role, rsv;  // rsv: MM_HF_* flags
  uint16_t boot;  // random per power-up: a change means the sender rebooted and its clock restarted
};

struct __attribute__((packed)) MMPing {
  MMHdr h;
  int64_t t0;     // hub send time
  uint8_t state;  // hub timer state
  uint8_t flags;  // bit0 = armed (READY)
  uint16_t mv;    // hub battery
};

struct __attribute__((packed)) MMPong {
  MMHdr h;
  int64_t t0;  // echoed from the ping
  int64_t t1;  // remote gate receive time
  int64_t t2;  // remote gate send time
  uint16_t mv;
};

struct __attribute__((packed)) MMTrig {
  MMHdr h;
  uint16_t seq;
  int64_t ts;    // trigger time, remote gate clock
  int64_t txAt;  // when this copy was sent, remote gate clock (fallback if the clock is not synced yet)
};

struct __attribute__((packed)) MMTrigAck {
  MMHdr h;
  uint16_t seq;
  uint8_t state;  // hub state after handling the trigger
};

enum : uint8_t {
  MM_CMD_RESET = 1,        // reset button rule: arg 1 = held 3 s (resets a run in progress), 0 = held 1 s
  MM_CMD_FORCE_RESET = 2,  // PC "RESET": always
  MM_CMD_START = 3, MM_CMD_STOP = 4, MM_CMD_PAUSE = 5, MM_CMD_RESUME = 6,
  MM_CMD_TRIAL_START = 7, MM_CMD_TRIAL_RESET = 8,
};

struct __attribute__((packed)) MMCmd {
  MMHdr h;
  uint16_t seq;
  uint8_t cmd;  // MM_CMD_*
  uint8_t arg;  // MM_CMD_RESET: 1 = button held long (3 s), which also resets a run in progress
};

struct __attribute__((packed)) MMCmdAck {
  MMHdr h;
  uint16_t seq;
  uint8_t done;   // 1 = carried out, 0 = refused (e.g. START while not READY, short reset hold during a run)
  uint8_t state;  // hub state afterwards
};

enum : uint8_t { MM_DF_SYNCED = 1, MM_DF_LINK = 2, MM_DF_MANUAL = 4 };
enum : uint8_t { MM_TRIAL_IDLE = 0, MM_TRIAL_RUNNING = 1, MM_TRIAL_EXPIRED = 2 };

struct __attribute__((packed)) MMDisp {
  MMHdr h;
  uint8_t state;
  uint8_t flags;       // MM_DF_*: start was clock-synced, gate link up, run was started by hand
  uint16_t seq;        // increments on every state change
  uint32_t elapsedMs;  // run time at the moment this was sent
  uint8_t trialState;  // MM_TRIAL_*
  uint32_t trialLeftMs;  // trial time left at the moment this was sent
  uint8_t battPct;     // hub battery, 255 = unknown
  uint8_t peerPct;     // remote gate battery, 255 = unknown
};

static inline bool mmHdrOk(const uint8_t *d, int len, uint8_t net) {
  if (len < (int)sizeof(MMHdr)) return false;
  const MMHdr *h = (const MMHdr *)d;
  return h->magic == MM_MAGIC && h->proto == MM_PROTO && h->net == net;
}

static inline int mmSizeOf(uint8_t type) {
  switch (type) {
    case MM_PING: return sizeof(MMPing);
    case MM_PONG: return sizeof(MMPong);
    case MM_TRIG: return sizeof(MMTrig);
    case MM_TRIG_ACK: return sizeof(MMTrigAck);
    case MM_DISP: return sizeof(MMDisp);
    case MM_CMD: return sizeof(MMCmd);
    case MM_CMD_ACK: return sizeof(MMCmdAck);
  }
  return -1;
}
