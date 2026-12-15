# Timing accuracy and failure modes

How exact the times are, what the wireless link does to keep them exact, and what happens when something
other than the mouse sets off a gate or a button.

## Short version

* **The sensor is what limits accuracy, not the radio.** The TOF sensor measures every 33 ms by default and
  its output only changes at the end of a measurement. Each gate therefore adds a random delay of 0 to one
  sample period. With the default 33 ms, a run time can be off by up to about ±33 ms (typically ±13 ms).
  **Set the sampling time to 10 ms on both sensors** (GUI Sensor tab, or `SENS APPLY 10 <from> <to>`) to get about ±10 ms (typically ±4 ms).
* The wireless clock sync adds about ±0.1–1 ms on top, and the wired link adds microseconds.
* If you need millisecond timing, replace the TOF sensors with IR break-beams (photo-interrupters, µs response).
  The digital input works with any open-drain, active-high or active-low sensor.
* Both start and finish end up on **one clock** (the hub's). A radio delay, a retry or a late packet
  does not change the result, because the start time travels inside the message.

## Where each timestamp comes from

| Event | Timestamped by | When |
|---|---|---|
| Start, wired | end gate, falling edge of LINK_A, in an interrupt | the start gate drives LINK_A LOW from inside its own sensor interrupt, so loop delays do not count |
| Start, wireless | start gate, in its sensor interrupt, on its own clock | converted to end-gate time with the measured clock offset |
| Finish | end gate, its own sensor interrupt | |
| PC START / STOP | end gate, when the command arrives | flagged `manual` (GUI) and `*` (display) |

## Error budget (digital sensor mode)

| Source | Wired | Wireless | Notes |
|---|---|---|---|
| Sensor sampling, per gate | 0 … T<sub>s</sub> | 0 … T<sub>s</sub> | T<sub>s</sub> = 33 ms default, 10 ms recommended (5 ms possible, "not guaranteed" by the datasheet) |
| Difference of the two gates | ±T<sub>s</sub>, σ ≈ 0.41·T<sub>s</sub> | same | the average delay cancels because both gates have it; the spread does not |
| Where in the cone the mouse is detected | a few mm → ~1–3 ms at 2 m/s | same | mount both sensors at the same distance and angle |
| Interrupt latency | < 10 µs | < 10 µs | |
| Link | < 10 µs | ≤ RTT/2, typically 0.1–0.5 ms | shown in the GUI as `synced ±x ms` |
| Clock drift since the last sync sample | – | ≤ 2 s × 40 ppm = 80 µs | samples older than 2 s are not used |
| End gate crystal rate | ~20 ppm × run time | same | 0.2 ms on a 10 s run |

**Serial sensor mode is worse.** The board has to ask for every reading: about 11 ms per request/reply at 9600
baud, on top of the sampling delay. Use serial mode to set the sensor up and to watch the distance, and digital mode to race.
If you do race in serial mode, raise the speed with `SENS BAUD 115200`.

## Which gate is the hub (DIP4)

The hub owns the clock: its own sensor is timestamped directly and the other gate's arrives over the wire (or the radio). Whether
the hub is the end gate (default) or the start gate (DIP4 on, on both gates) makes no difference to the accuracy; put it where the
display and the PC are.

The rest of this page describes the default arrangement (end gate = hub, start gate = remote). With DIP4 on, read "start gate"
and "end gate" the other way round: then the start is the hub's own exact timestamp and the finish travels over the wire or radio,
with the same mechanisms (retries, acknowledgements, clock sync, wire-before-radio) applied to the finish instead.

## Wired with ESP-NOW fallback (DIP3 off)

The wire is the main path: the start gate drives the trigger wire from inside its sensor interrupt and the end gate timestamps the
falling edge, so the start is exact to microseconds with no clock sync. The radio runs alongside with everything described below
and carries a second copy of every start. If both copies arrive (the normal case) the wire's timestamp is kept; the radio copy is
used only when the wire did not deliver (unplugged, broken, crossed before it was detected). Both sides see whether the wire works
from the other side's pulses (a heartbeat every second one way, a status pulse every 250 ms the other), and the GUI shows it.

## How the wireless link keeps the time exact

1. **Clock sync.** The end gate broadcasts a ping 5 times a second with its time t0. The start gate replies with its receive
   time t1 and send time t2, and the end gate notes the reply's arrival t3. The offset is ((t1−t0)+(t2−t3))/2 and the true value
   lies within ±RTT/2 of it. The end gate keeps the samples from the last 2 s and uses the one with the smallest round trip,
   because that sample had the least queueing delay. The GUI shows ±RTT/2 as `sync_err_us`.
2. **The start time travels with the message.** The start gate stamps the trigger in its interrupt. However late the
   message arrives, the end gate converts that stamp, so radio delay only affects when the display starts counting.
3. **Delivery is confirmed.** Once paired, the boards use unicast, which the radio acknowledges and retries in hardware. On top of
   that, the start gate repeats the trigger every 20 ms until the end gate's software acknowledges it (`TRIG_ACK`), for up to 3 s.
   Duplicates are recognised by the start gate's boot id and sequence number. If no acknowledgement arrives, the start gate plays the
   error sound and flashes red, so the operator knows that start was not recorded.
4. **No early "unsynced" starts.** If a trigger arrives while the clock is not synced (just powered on, or the start gate just
   rebooted), the end gate holds it, pings 50 times a second, and converts it as soon as the sync is good. Only if there is no sync
   within 1 s does it fall back to an estimate (`synced:0` in the GUI, `~` on the display).
5. **Late or out-of-order messages.**
   * If the finish happened before the start message arrived (the radio was busy), the end gate remembers its own triggers
     while READY. When the start arrives it stops the run at the remembered finish.
   * If an earlier start trigger arrives after a later one, the earlier one becomes the start (`start_adj` event).
   * A start trigger stamped before the last reset is ignored, so a retry that was still in flight cannot start a run in the past.
6. **Right partner only.** Every packet carries a magic byte, a protocol version, the net id and the sender's role.
   Each gate locks onto the first board of the other role it hears and ignores other boards until its partner has been silent
   for 3 s. Alternatively, `SET peer <MAC>` pins the partner permanently. A second end gate or start gate on the same net id shows
   as a conflict in the GUI. **Give every timing set its own `net` id**, and its own `chan` if possible.
7. **Reboots.** Each board picks a random boot id at power-up. When the end gate sees a new one, it discards the old clock samples,
   because the start gate's clock has restarted from zero.

What the link **cannot** do: if the radio is completely blocked for more than 3 s around the start, that run is not recorded.
The start gate beeps an error, and the end gate stays READY, or shows the run as approximate if the trigger arrived without a
sync. Re-run it. A link drop *during* a run does not matter, because the finish is timed locally on the end gate.

## What happens when …

| Event | Result | Protection / what to do |
|---|---|---|
| Hand or object crosses the **start** gate while READY | a run starts | cannot be told apart from the mouse. Reset (hold the button 1 s, or the PC) |
| Hand crosses the **finish** gate while READY | ignored (two-gate mode) | remembered only in case a delayed start arrives that is earlier than it |
| Something crosses the finish within `minrun` (500 ms) of the start | ignored | raise `minrun` if your shortest real run allows it |
| Something crosses the finish later during a run | the run stops (false finish) | keep people away from the finish gate. The time is final, so re-run |
| The mouse breaks the same beam twice (wheels, body, tail) | ignored for `holdoff` (250 ms) | |
| The mouse goes back through the start gate during a run | ignored | only an *earlier* start can change the start time |
| Reset button bumped during a run (either gate) | nothing | a reset needs a 3 s hold while RUNNING (1 s otherwise). A short press only shows the battery |
| PC START / STOP during a run | applied | flagged as manual |
| DIP switch moved during a run | applied after the run ends | |
| Start gate battery dies / start gate reboots | link lost (purple LEDs) | after a reboot it re-pairs and re-syncs automatically. A run in progress is unaffected |
| End gate reboots during a run | the run is lost | the end gate holds the state in RAM only. The display shows NO SIGNAL, then READY |
| Two timing sets on the same net id / channel | each gate locks onto one partner; conflict warning | different `net` per set |
| Busy WiFi channel | retries and larger RTT; the sync stays usable because the best sample is chosen | move to another `chan` (1, 6, 11 are usually busiest with WiFi) |
| Cable between the gates unplugged or broken (wired mode) | the start goes over ESP-NOW instead; the GUI says "WIRE: no signal" | fix the cable; timing stays within the radio's ±1 ms meanwhile |
| Cable crossed | detected from the heartbeats; works | nothing |
| ESP-NOW does not connect at all on a C3 SuperMini | | TX power ≤ 8.5 dBm (now the default). Power the board well: WiFi transmit draws 300 mA peaks, add 100–470 µF on 3V3 |
| Display misses packets | keeps counting from its last update, says NO SIGNAL after 3 s | the display never decides a time: the final time is the end gate's `FINISH` |
| TOF sensor in sunlight / on a shiny surface | invalid readings, which give no detection in window mode | shield the sensor; `SENS INFO` shows ambient and signal levels |

## Checking it yourself

**Link error only.** The end gate reports every raw trigger it handles (`{"evt":"trig","src":"local"|"remote","t_us":…}`)
on its own clock. Use wireless mode, `SET sensor digital` and `SET active low` on both gates, then wire one push button
(to GND) to the SIG inputs of **both** gates, with both boards' GND joined. Each press is seen by both gates at the same instant,
and the GUI console prints `local - remote trigger = ±x ms` for it, which is purely the link and sync error. Expect well under
1 ms. Repeat the test with the boards far apart and with people walking between them.

The same `trig` lines are an audit log: every start and finish behind a recorded time is in the console and can be checked later.

**Whole system.** Drop an object through both gates set up next to each other (same distance from the sensors), or run the same
mouse many times. The spread of the times shows the sensor sampling error described above.
