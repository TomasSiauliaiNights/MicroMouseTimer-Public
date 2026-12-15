#pragma once
#include <Arduino.h>

// Run timer state machine. Pure logic, runs on the END gate (master). Times are
// esp_timer microseconds, so a start timestamp can come from another board (converted to
// master time by gatelink) and still be exact.
enum class TState : uint8_t { READY = 0, RUNNING = 1, STOPPED = 2, PAUSED = 3 };

// Trial countdown: in micromouse every robot gets 10 minutes of maze time for all its runs,
// adjustments included (robochallenge rules 4.2 / 6.1). Started and reset by hand; it only shows the
// time left and never stops a run.
class TrialClock {
public:
  enum St : uint8_t { IDLE = 0, RUNNING = 1, EXPIRED = 2 };
  uint32_t lengthMs = 600000;

  void start(int64_t now) {
    if (_st != IDLE) return;
    _startAt = now;
    _st = RUNNING;
  }
  void reset() { _st = IDLE; }
  St state(int64_t now) {
    if (_st == RUNNING && now - _startAt >= (int64_t)lengthMs * 1000) _st = EXPIRED;
    return _st;
  }
  int64_t leftMs(int64_t now) {
    switch (state(now)) {
      case RUNNING: return (int64_t)lengthMs - (now - _startAt) / 1000;
      case EXPIRED: return 0;
      default: return lengthMs;
    }
  }
  const char *name(int64_t now) {
    static const char *N[] = {"idle", "running", "expired"};
    return N[state(now)];
  }

private:
  St _st = IDLE;
  int64_t _startAt = 0;
};

class RunTimer {
public:
  enum Ev : uint8_t { STARTED, STOPPED_, RESET_, PAUSED_, RESUMED, START_ADJ };
  using EventFn = void (*)(Ev ev, int64_t us);

  bool startSynced = true;   // false if the start or finish of this run came over a not-yet-synced radio link
  bool manualStart = false;  // last start came from the PC, not a gate
  bool singleGate = false;
  uint32_t minRunUs = 500000;

  void onEvent(EventFn fn) { _fn = fn; }

  TState state() const { return _state; }
  const char *name() const;
  int64_t elapsedUs(int64_t now) const;

  // A gate saw the mouse. isStart = it was the start gate (else the finish gate); exact = the hub's own
  // sensor or the wire (a radio copy is converted through the clock sync). Single gate: start, then finish.
  void trigger(int64_t ts, bool isStart, bool exact);

  void start(int64_t ts);    // force start (GUI button, single-gate)
  void stop(int64_t ts);
  void pause(int64_t now);
  void resume(int64_t now);
  void reset();

private:
  void emit(Ev e, int64_t v) { if (_fn) _fn(e, v); }

  TState _state = TState::READY;
  TState _pausedFrom = TState::READY;
  int64_t _startAt = 0, _stopAt = 0, _pausedAt = 0, _pausedTotal = 0;
  int64_t _resetAt = 0;  // a start trigger from before the last reset (late radio retry) must not start a run
  bool _startExact = false;  // the start time is exact (preferred to a radio copy of the same start)
  // Finish gate triggers seen while READY. If the start message arrives late (radio retries), the
  // finish may already have happened; these let the run be stopped retroactively.
  int64_t _early[4] = {};
  uint8_t _nEarly = 0;
  EventFn _fn = nullptr;
};
