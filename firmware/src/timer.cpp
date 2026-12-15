#include "timer.h"
#include <esp_timer.h>

const char *RunTimer::name() const {
  switch (_state) {
    case TState::READY: return "READY";
    case TState::RUNNING: return "RUNNING";
    case TState::STOPPED: return "STOPPED";
    case TState::PAUSED: return "PAUSED";
  }
  return "?";
}

int64_t RunTimer::elapsedUs(int64_t now) const {
  switch (_state) {
    case TState::READY: return 0;
    case TState::RUNNING: return max<int64_t>(0, now - _startAt - _pausedTotal);
    case TState::STOPPED: return _stopAt - _startAt - _pausedTotal;
    case TState::PAUSED: return _pausedFrom == TState::RUNNING ? max<int64_t>(0, _pausedAt - _startAt - _pausedTotal) : 0;
  }
  return 0;
}

// Wire and radio both carry each remote trigger (wired mode with ESP-NOW fallback): copies of one event
// arrive within this window of each other.
static const int64_t SAME_EVENT_US = 100000;

void RunTimer::trigger(int64_t ts, bool isStart, bool exact) {
  if (singleGate) isStart = _state == TState::READY;  // one gate does both: first trigger starts, next stops
  switch (_state) {
    case TState::READY:
      if (ts < _resetAt) break;  // happened before the reset: stale
      if (isStart) {
        _startExact = exact;
        start(ts);
      } else {
        _early[_nEarly++ & 3] = ts;  // a finish before any start: kept in case the start message is late
      }
      break;
    case TState::RUNNING:
      if (!isStart) {
        if (ts - _startAt >= (int64_t)minRunUs) stop(ts);
      } else if (_pausedTotal == 0 && !singleGate) {
        int64_t d = ts - _startAt;
        if (d > -SAME_EVENT_US && d < SAME_EVENT_US) {
          // The other copy of the same start. An exact timestamp replaces a radio one.
          if (exact && !_startExact) {
            _startAt = ts;
            _startExact = true;
            startSynced = true;
            emit(START_ADJ, 1);
          }
        } else if (d < 0 && d > -2000000) {
          // An earlier start trigger arrived after a later one (radio retries): the earlier one is the real start.
          _startAt = ts;
          _startExact = exact;
          emit(START_ADJ, 0);
        }
      }
      break;
    default:
      break;  // STOPPED needs a reset, PAUSED ignores the gates
  }
}

void RunTimer::start(int64_t ts) {
  if (_state != TState::READY) return;
  _startAt = ts;
  _pausedTotal = 0;
  _state = TState::RUNNING;
  emit(STARTED, ts);

  // The finish may already have been seen while we waited for the start message.
  int64_t stopAt = INT64_MAX;
  for (uint8_t i = 0; i < min<uint8_t>(_nEarly, 4); i++)
    if (_early[i] - ts >= (int64_t)minRunUs && _early[i] < stopAt) stopAt = _early[i];
  _nEarly = 0;
  if (stopAt != INT64_MAX) stop(stopAt);
}

void RunTimer::stop(int64_t ts) {
  if (_state != TState::RUNNING) return;
  _stopAt = max(ts, _startAt);
  _state = TState::STOPPED;
  emit(STOPPED_, _stopAt - _startAt - _pausedTotal);
}

void RunTimer::pause(int64_t now) {
  if (_state != TState::RUNNING && _state != TState::READY) return;
  _pausedFrom = _state;
  _pausedAt = now;
  _state = TState::PAUSED;
  emit(PAUSED_, elapsedUs(now));
}

void RunTimer::resume(int64_t now) {
  if (_state != TState::PAUSED) return;
  if (_pausedFrom == TState::RUNNING) _pausedTotal += now - _pausedAt;  // the pause does not count
  _state = _pausedFrom;
  emit(RESUMED, elapsedUs(now));
}

void RunTimer::reset() {
  _state = TState::READY;
  _startAt = _stopAt = _pausedAt = _pausedTotal = 0;
  _nEarly = 0;
  _startExact = false;
  _resetAt = esp_timer_get_time();
  emit(RESET_, 0);
}
