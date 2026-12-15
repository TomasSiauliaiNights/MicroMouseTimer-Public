# Micromouse timing gate (ESP32-C3 SuperMini)

One firmware for both gates. DIP1 decides whether a board's sensor is the **start gate** or the **end gate**.
One of the two is the **hub**: it owns the clock, drives the display and is the main PC link. The other is the **remote gate**
and reports its sensor to the hub. By default the end gate is the hub; with **DIP4 on (on both gates)** the start gate is.
Put the hub where the display and the PC are. Timing is equally exact either way.

```
firmware/   gate firmware, ESP32-C3 SuperMini (PlatformIO)
display/    HUB75 LED matrix display, ESP32-S3 (PlatformIO), wired (UART) or wireless (ESP-NOW)
common/     ESP-NOW packet format shared by both
gui/        Python control panel + big-screen timer (tkinter + pyserial)
tools/      make_logo.py: SoBotz logo -> display bitmap + GUI images
TIMING.md   how exact the times are, how the wireless sync works, what happens when something else triggers a gate
```

## DIP switches (ON = closed to GND = 1)

| DIP | GPIO | Function |
|---|---|---|
| 1 | 4 | ON = start gate, OFF = end gate |
| 2 | 3 | ON = status LEDs on |
| 3 | 1 | ON = wireless only (ESP-NOW), OFF = wired, with ESP-NOW as the fallback |
| 4 | 6 | OFF = the end gate is the hub, ON = the start gate is the hub. **Set it the same on both gates** |

DIPs are polled, so changing one takes effect within ~0.2 s without a reboot. During a run the change waits until the run ends.
A DIP mismatch is reported in the GUI: DIP4 set differently gives two hubs or two remote gates ("ANOTHER HUB / REMOTE GATE ON THIS
NET ID"), DIP1 set alike gives "BOTH GATES ARE START / END GATES". The wire outputs are open-drain, so a mismatch cannot short them.

## Reset button (GPIO7, to GND, on both gates)

* **Quick press**: the 4 LEDs show the battery, 1 pixel per 25 %, green > 60 %, amber > 30 %, red below (blinks under 10 %). This works even with DIP2 off.
* **Hold 1 s**: timer reset to READY. **During a run, hold 3 s**, so a bump does not lose the run.
  This works on either gate: the remote gate's button asks the hub, which applies the same rule. The request goes over
  the wire (a 100 ms / 250 ms LOW pulse) and over ESP-NOW (acknowledged: the remote gate beeps when the reset is done, or plays
  the error sound if neither path reached the hub). A request that arrives both ways is carried out once.
* After every finish the timer waits for a reset before it accepts a new start.

Battery: GPIO0 through 100k/68k, read with the calibrated ADC, 1S LiPo curve (`BATT_CELLS` in `config.h`).
Full charge gives 1.7 V at the pin. A 2S pack would clip the ADC, so this divider is 1S only.

## Timer states

`READY` (armed) -> `RUNNING` -> `STOPPED` (needs reset). `PAUSED` freezes the clock and ignores the gates; it is entered from the PC (from READY or RUNNING) and the time spent paused does not count.
LEDs: READY green breathing, RUNNING blue chase, STOPPED red, PAUSED amber blink, link lost (remote gate) purple blink.
The remote gate mirrors the hub (its full state over ESP-NOW, or READY / not ready from the wire's status pulses):
green = READY, red = waiting for a reset, purple blink = neither the wire nor the radio reaches the hub.
A trigger that reached the hub by neither path: error sound and a long red flash on the remote gate.
After a crash, watchdog or brownout reset a board plays the error sound instead of the boot tune; `STATUS` shows `"reset"`.

Two-gate mode: the start gate's sensor starts the run, the end gate's stops it, whichever of them is the hub.
`single 1` (Settings, on the hub): the hub's own sensor does both, first trigger starts, second stops.
`minrun` (500 ms) ignores a stop trigger right after the start, `holdoff` (250 ms) ignores re-triggers of the same sensor.

## Trial countdown

Micromouse rules (robochallenge 4.2 / 6.1): every robot gets **10 minutes** of maze time for all its runs, adjustments between
runs included. The hub keeps that countdown next to the run timer: **Start trial** / **Reset trial** in the GUI
(`TRIAL START`, `TRIAL RESET`). It shows in the GUI, in the top-right corner of the big screen and of the HUB75 display,
turns amber in the last minute (with a beep) and flashes when time is up (error sound). It never stops a run; the referee decides.
The length is `SET trial <seconds>` (600 by default, e.g. 180 for a 3-minute round).

## Gate link

**Wired** (DIP3 off): two wires plus GND. ESP-NOW runs at the same time as a fallback (`SET fallback 0` turns it off).

Both wires idle HIGH and every signal is a short LOW pulse. GPIO2 is a boot strapping pin of the C3: the old design held it LOW
whenever the timer was not READY, so a board that reset in that moment could fail to start.

| Wire | Driven by | Pulses |
|---|---|---|
| trigger | remote gate (GPIO5) | 0.3 ms heartbeat every second · 3 ms = sensor trigger (from the sensor interrupt, timestamped on the falling edge) · 100 / 250 ms = reset button 1 s / 3 s |
| status | hub | every 250 ms: 0.4 ms = READY, 1.5 ms = not ready |

* The hub listens on both of its link pins until the remote gate's heartbeats show which one is the trigger wire, then uses
  the other for status. A crossed cable works (the GUI says "crossed cable"). After 5 s without heartbeats it searches again.
* Each gate knows the wire works while the other side's pulses arrive (`peer.wire.ok`, "WIRE OK" in the GUI).
* With the fallback on, every trigger and reset request also goes over ESP-NOW. While the wire works the hub holds a radio copy
  for 30 ms; the wire's exact copy (microseconds) normally arrives within ~3 ms and replaces it. The radio copy only counts when
  the wire did not deliver.
* The wire needs no clock sync. Both outputs are open-drain with pull-ups at both ends. Fit ~100 ohm in series on both wires; for
  long cables a 4.7k pull-up to 3.3 V on each wire sharpens the rising edges (timing uses the falling edges either way).

**Wireless only** (DIP3 on): ESP-NOW on channel `chan`, only between boards with the same `net` id. See [TIMING.md](TIMING.md) for the details.

* The hub broadcasts a ping 5 times a second. The remote gate locks onto the first hub it hears and talks to it by unicast
  (acknowledged and retried by the radio). Another board only takes over after 3 s of silence. `SET peer <MAC>` pins the partner;
  `SET peer auto` undoes it. Each board's MAC is in the GUI link card.
* Clock sync: ping/pong, the lowest-round-trip sample of the last 2 s, error bound ±RTT/2 (shown as `synced ±x ms`).
* The remote gate sends its own trigger timestamp and repeats it every 20 ms until the hub acknowledges it (up to 3 s).
  If the clock is not synced yet, the hub waits up to 1 s for a sync before using it, so a trigger right after power-up is still exact.
* **TX power defaults to 8 dBm.** The C3 SuperMini's antenna does not work reliably at 20 dBm (the old default; boards that still
  have it stored are moved to 8 at the first boot of this firmware). Power each board properly: WiFi transmit peaks at ~300 mA,
  and a supply that dips resets the board (`"reset":"brownout"` in the status). 100-470 µF on 3V3 helps.

**Troubleshooting** (GUI link card / `STATUS`):

| What you see | Meaning |
|---|---|
| "WIRE: no signal from the other gate" | no pulses over the cable: check it (and that the other gate is on DIP3 off too) |
| `espnow.up 0` | ESP-NOW failed to start (`err`) |
| `rx 0` on both | not hearing anything: different `chan`, TX power, power supply, distance |
| `rx_drop` rising | packets from other ESP-NOW devices, or a board with old firmware / other `net` |
| `foreign` rising | a second board of the partner role on this `net`: give each set its own `net` |
| `conflict 1` | another board with *this* board's role on the same `net` |
| remote gate `trig_lost` > 0 | triggers the hub never acknowledged over the radio (fine if the wire works) |
| `conflict 1` / `role_clash 1` | DIP4 / DIP1 set wrong on one of the gates |
| `"reset"` other than power on / restart | the board crashed or its supply dipped |

## Sensor (TOF distance sensor, github.com/Mindaugas1207/TOF-Distance-sensor)

One open-drain SIG wire on GPIO10: **fit a 4.7k pull-up to 3.3 V** next to the board.
Register map: `firmware/src/tof.h` (from the sensor's datasheet). IO mode register `80`: **0 = serial, 1 = digital (factory), 2 = PWM**.

* **Digital mode** (factory default, use this to race): SIG is HIGH while something is inside the detection window. `active high` is the default. The edge is timestamped in an interrupt.
  The default sample time is 33 ms, which dominates the timing error. Set it to 10 ms (below).
* **Serial mode** (for setup and live distance): half-duplex ASCII registers, polled every ~10 ms; triggers when distance < `thresh`.
  UART1 TX and RX both go to GPIO10 through the GPIO matrix with the pin open-drain; the board ignores its own echo and uses it
  to check the wiring (`echo` in the status: 0 = our bytes do not reach the wire).

> Fixed in 2.0: serial mode never worked because configuring the RX side of the shared pin disconnected the UART TX from it,
> so the sensor never received a command. The digital input also used a pull-down for `active high`, which fights an open-drain output.

Setting the sensor up (GUI > Sensor tab, three steps; the commands work whatever `sensor` is set to):

1. **Catch sensor** (`SENS CATCH`): a sensor in digital mode (factory default) ignores commands. It enters setup (serial) mode,
   9600 baud, id 0, if SIG is LOW while it powers up. Press the button, unplug the sensor and plug it back in within 20 s. The board
   holds SIG LOW and confirms when the sensor answers.
2. **Save to sensor** (`SENS APPLY 10 20 150`): writes sampling 10 ms and detection window 20-150 mm (registers B0, BA=2, BB=0,
   BC, BD, B8), sets IO mode 1 (digital), reads every register back, saves and restarts the sensor. Any register that does not
   read back correctly is named and nothing is saved.
3. **Check**: the sensor is back in digital mode with the new window; the Sensor tab shows BLOCKED / clear live.

`SENS INFO` (Read sensor settings) shows the registers while the sensor is in setup mode. For serial operation instead
(live distance in the GUI, less exact timing): `SENS MODE 0`, `SENS SAVE`, `SET sensor serial`; `SENS PROBE` / `SENS BAUD` then find or change its speed.

## Buzzer

Passive buzzer on a LEDC PWM pin: the PWM frequency is the pitch, the duty is the volume. `melody 0..3` picks the start/stop tune
(single beep, rising chime, two-tone, retro), `volume 0..100`. `BEEP <hz> <ms>` plays any tone. Pause/resume/reset/battery have their own short sounds.

## Display

The hub drives the display two ways at once: the cable is the main path, ESP-NOW the fallback. Plug the display cable into
the hub gate.

* **UART**, 115200, transmit only. By default the gate sends on **both** display connector pins (GPIO21 and GPIO20), so the cable
  direction does not matter: `RESET`, `TITLE READY`, `SYNC <ms>` every 0.25 s while running (1 s otherwise), `FINISH <ms>`,
  `PAUSE <ms>`, `TRIAL <ms left> <0 idle|1 running|2 expired>`.
  For the older minirace display (it transmits back on one of those pins): `SET disp_pin 1` (GPIO21 only) or `2` (GPIO20 only),
  and `SET disp_pause 0` (it does not know `PAUSE` / `TRIAL`).
* **ESP-NOW**, on by default (`SET dispnow 0` turns it off): one state packet (state, time, trial countdown, link, batteries) 10 times a second while running,
  twice a second otherwise, repeated 3x on every change. Same `chan` and `net` as the gates.

### HUB75 display firmware (`display/`, ESP32-S3)

Shows the state (READY / RUN / FINISH / PAUSED), and a large seven-segment time that fills the rest of the panel.
The trial countdown is in the top-right corner while it is in use.
At power-up: the SoBotz logo (white and blue) wipes in with MICROMOUSE TIMING under it, then the gate icon. If the last reset was
a crash, watchdog or brownout, the first screen says so (`RESET: BROWNOUT`).
The bottom line reads `SOBOTZ X ROBOCHALLENGE 2026`: centred when it fits the panel (it does on 128 px), scrolling as one line
when it does not. `SET ticker <text>` changes the second part, `SET ticker off` removes the line (bigger digits).
`~` after the state = the start time is approximate (no clock sync), `*` = started from the PC. The dot at the top right is green
when fine, amber when the hub cannot hear the remote gate, red when nothing has come from the hub for 3 s (`NO SIGNAL`).
`U` / `W` (top right, when no trial is running) = the data came by UART / wireless. Radio data is only used while nothing has
arrived over the cable for 2.5 s. The display only counts up between updates; every time it shows comes from the hub.

* Panel size, chaining and **HUB75 pins**: defaults in `display/include/config.h` (ESP32-S3 DevKitC-1 N8R8 HUB75 board, one
  128x64 panel, 1/32 scan), changeable without reflashing from the console, saved, applied after an automatic restart:
  `SET panel <w> <h> [chain]`, `SET clkphase 0|1`, `SET pin <r1|g1|b1|r2|g2|b2|a|b|c|d|e|lat|oe|clk> <gpio>`, `SET pins default`.
  `STATUS` prints the panel settings.
* **`TEST`** shows red / green / blue / white stripes in each half of the panel and a white frame at the configured size.
  The upper half is driven by the R1/G1/B1 pins, the lower half by R2/G2/B2: a stripe that is black or the wrong colour in one
  half only (e.g. white looks yellow and blue is black on top) means that half's colour pin (B1) is wrong or not connected.
  A frame that is not on the panel's edge, or the picture in bands / repeated, means the panel size or scan is different
  (look at the back of the panel, e.g. `P2.5-80x40-20S` or `P3-64x64-32S`, and use `SET panel`).
* Wired link: the gate's two display pins to GPIO13 and GPIO14, either way round, plus GND. The display only listens, on both
  pins, and follows the one that carries data. It never transmits, so it cannot drive against the gate.
  `STATUS` shows `uart_pin` (which pin the data arrives on, -1 = none) and `uart_age_ms`.
* Console on the DevKit's **UART** USB port (115200; the native USB port is not used): `SET net <n>`, `SET chan <n>`, `SET src auto|uart|now`,
  `SET bright <1-255>`, `SET ticker <text>|off`, `STATUS` (includes the last reset reason), `TEST` (all pixels),
  and the display commands themselves (`SYNC 12345`, `FINISH 12345`, ...) for testing without a gate.

### Logo and icon

`tools/make_logo.py [logo.pdf|png] [--icon icon.png] [--width W] [--height H] [--preview dir]` regenerates `display/src/logo.h`
and the GUI's `gui/sobotz_logo*.png`. On the panel the logo is two 1-bit masks, white and blue, with no blended edge pixels
(LED panels show those as odd colours); the gate icon is one white mask the height of the panel. Copies of the sources are kept
in `tools/`, so later runs need no arguments. Needs `pip install pillow pypdfium2`. The assets are made for 128x64 (`--width 128 --height 64`); use other values for another panel.
The GUI shows the logo in its header, and on the big screen as `[logo] X ROBOCHALLENGE 2026` centred along the bottom.

## PC protocol (USB serial, 115200, one command per line)

The PC (GUI) can be plugged into **either gate**; the hub is the natural place. Plugged into the remote gate, the PC sees the
hub's timer mirrored from its ESP-NOW display packets (same events and status fields, `"relay":1`), and `RESET START STOP PAUSE
RESUME TRIAL` are sent on to the hub (acknowledged; `ERR the hub refused / did not answer ...` otherwise). That needs the radio
between the gates: wireless mode, or wired with `fallback 1` (the default). Settings (`SET`) always apply to the board the PC is
plugged into. The raw `trig` events and the trial length come from the hub only. The status says `"hub":1` on the hub.

Replies are `OK` or `ERR ...`; the board sends JSON lines:

```
{"evt":"start","synced":1,"manual":0,"us":0}   {"evt":"stop","us":12345678}   {"evt":"reset"}
{"evt":"start_adj","why":"wire"|"earlier","us":..}   (start time replaced: the wire's copy of the same start, or an earlier start)
{"evt":"pause","us":..}  {"evt":"resume","us":..}  {"evt":"tick","us":..}   (every 100 ms while running)
{"evt":"trig","src":"local"|"wire"|"radio","t_us":..,"synced":1}   (hub: every raw trigger, hub clock)
{"evt":"trial","state":"idle"|"running"|"expired","left_ms":..,"len_ms":..}   (on start / reset / time up)
{"evt":"status", role, hub, link, state, us, relay, trial{}, reset, vbat_mv, pct, dip[], peer{wire{}, radio{}, ...}, espnow{}, sensor{}, cfg{}}   (every 1 s)
```

Commands: `RESET START STOP PAUSE RESUME STATUS GET`, `TRIAL START|RESET`, `SET <key> <value>`, `PLAY <name>`, `BEEP <hz> <ms>`, `SENS ...`, `DISP <text>`, `REBOOT`, `HELP`.
Settings keys: `net chan peer sensor active thresh sbaud sid holdoff minrun single melody volume ledbr txpwr disp_pause disp_pin dispnow fallback trial` (saved to flash).

## Build and run

```
cd firmware && pio run -t upload          (keep the path short on Windows)
cd display && pio run -t upload
cd gui && pip install -r requirements.txt && python microtimer_gui.py
python microtimer_gui.py --demo           (simulated board, no hardware)
```

On Windows, double-click `gui\install.bat` once: it installs Python 3.12 with winget if no Python is found, and the GUI's
packages into `gui\.venv`. Then start the GUI with `gui\run_gui.bat` (`run_gui.bat --demo` for the simulator).

Flash both gates and the display together: the wire signalling and the ESP-NOW packet format changed, and a board with
older firmware is ignored (counted in `rx_drop`).

GUI: control window (start/stop/pause/reset, battery of both gates, link/sensor status, run list with CSV export, settings, sensor setup, console) and a separate
**display window** (`Open display`), drag it to a second screen and press F11 or double-click for fullscreen.
It opens the port with DTR/RTS low so connecting does not reset the board.

## Not tested on hardware

Both firmwares compile and the GUI was run against the built-in simulator. Nothing has been flashed, so these are unverified on a real board:
ESP-NOW pairing and clock sync, the wire heartbeat / status pulses and the crossed-cable detection, the half-duplex sensor UART on
GPIO10, the HUB75 pin map and panel driver, the logo colours on the panel, buzzer volume scaling and NeoPixel timing.
GPIO9 (NeoPixel data) and GPIO2/GPIO8 are strapping pins: keep the LED data line from being pulled low at power-up.
