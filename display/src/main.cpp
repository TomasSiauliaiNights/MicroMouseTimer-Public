// HUB75 display for the micromouse timer (ESP32-S3).
//
// Shows what the END gate (master) says; it never times anything itself, it only counts up between
// updates so the digits run smoothly. Two inputs, either or both:
//   UART     line commands from the gate's display port: RESET, TITLE <text>, SYNC <ms>, FINISH <ms>,
//            PAUSE <ms>, TRIAL <ms> <state>. Received on both link pins (see config.h); never sent.
//   ESP-NOW  MM_DISP state packets (common/mmproto/mmproto.h) on the gate's channel and net id.
// With "src auto" the wire is the main input and ESP-NOW the fallback: radio data is only used while
// nothing valid has come over the wire for UART_PREF_MS.
// The same line commands, plus SET / STATUS / TEST / HELP, are accepted on Serial (the DevKit "UART" USB port).
#include <Arduino.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <mmproto.h>

#include <Fonts/TomThumb.h>

#include "config.h"
#include "logo.h"

// ---- settings ---------------------------------------------------------------------------------------
enum Src : uint8_t { SRC_AUTO = 0, SRC_UART = 1, SRC_NOW = 2 };
static const char *SRC_NAMES[] = {"auto", "uart", "now"};

// HUB75 pin order as the DMA library wants it, with their console names.
static const char *PIN_NAMES[14] = {"r1", "g1", "b1", "r2", "g2", "b2", "a", "b", "c", "d", "e", "lat", "oe", "clk"};
static const int8_t PIN_DEFAULTS[14] = {HUB_R1, HUB_G1, HUB_B1, HUB_R2, HUB_G2, HUB_B2, HUB_A,
                                        HUB_B,  HUB_C,  HUB_D,  HUB_E,  HUB_LAT, HUB_OE, HUB_CLK};

static struct {
  uint8_t net = 1, chan = 1, src = SRC_AUTO, bright = 96;
  // Panel: defaults from config.h, changeable with SET panel / SET pin / SET clkphase (applied after a restart)
  uint16_t panelW = PANEL_W, panelH = PANEL_H;
  uint8_t chain = PANEL_CHAIN;
  bool clkphase = PANEL_CLKPHASE;
  int8_t pins[14];
  char ticker[49] = "ROBOCHALLENGE 2026";  // scrolls along the bottom; "" = no bottom line
} cfg;
static Preferences prefs;

static void loadCfg() {
  prefs.begin("mmdisp", true);
  cfg.net = prefs.getUChar("net", cfg.net);
  cfg.chan = prefs.getUChar("chan", cfg.chan);
  cfg.src = prefs.getUChar("src", cfg.src);
  cfg.bright = prefs.getUChar("bright", cfg.bright);
  cfg.panelW = prefs.getUShort("pw", cfg.panelW);
  cfg.panelH = prefs.getUShort("ph", cfg.panelH);
  cfg.chain = prefs.getUChar("pc", cfg.chain);
  cfg.clkphase = prefs.getBool("clkph", cfg.clkphase);
  memcpy(cfg.pins, PIN_DEFAULTS, sizeof cfg.pins);
  if (prefs.getBytesLength("pins") == sizeof cfg.pins) prefs.getBytes("pins", cfg.pins, sizeof cfg.pins);
  if (prefs.isKey("ticker")) prefs.getString("ticker", cfg.ticker, sizeof cfg.ticker);
  prefs.end();
}

static void saveCfg() {
  prefs.begin("mmdisp", false);
  prefs.putUChar("net", cfg.net);
  prefs.putUChar("chan", cfg.chan);
  prefs.putUChar("src", cfg.src);
  prefs.putUChar("bright", cfg.bright);
  prefs.putUShort("pw", cfg.panelW);
  prefs.putUShort("ph", cfg.panelH);
  prefs.putUChar("pc", cfg.chain);
  prefs.putBool("clkph", cfg.clkphase);
  prefs.putBytes("pins", cfg.pins, sizeof cfg.pins);
  prefs.putString("ticker", cfg.ticker);
  prefs.end();
}

// ---- what is shown ------------------------------------------------------------------------------------
enum From : uint8_t { FROM_NONE, FROM_UART, FROM_NOW };

static struct {
  uint8_t state = MM_READY;
  uint32_t baseMs = 0, baseAt = 0;  // run time baseMs was valid at millis() == baseAt
  bool gateLink = true, synced = true, manual = false;
  uint8_t battPct = 255, peerPct = 255;
  char title[16] = "READY";
  uint32_t changedAt = 0;
  uint8_t trialSt = MM_TRIAL_IDLE;
  uint32_t trialLeftMs = 0, trialAt = 0;  // trialLeftMs was valid at millis() == trialAt
  From from = FROM_NONE;
} v;

static uint32_t s_lastUart = 0, s_lastNow = 0;  // millis() of the last data from each input
static bool s_test = false;
static volatile uint32_t s_rxOk = 0, s_rxDrop = 0;  // ESP-NOW display packets accepted / rejected
static uint8_t s_uartPin = 0;  // which link pin carries the gate's data: 0 none yet, 1 = LINK_PIN_A, 2 = LINK_PIN_B
static uint32_t s_pinSeen[3] = {};  // millis() of the last valid line per pin

// Why the board last started. Anything but power-on / reset button / software restart is worth showing.
static const char *resetReason(bool *abnormal = nullptr) {
  const char *r = "?";
  bool bad = true;
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: r = "POWER ON"; bad = false; break;
    case ESP_RST_EXT: r = "RESET PIN"; bad = false; break;
    case ESP_RST_SW: r = "RESTART"; bad = false; break;
    case ESP_RST_PANIC: r = "CRASH"; break;
    case ESP_RST_INT_WDT: r = "INT WDT"; break;
    case ESP_RST_TASK_WDT: r = "TASK WDT"; break;
    case ESP_RST_WDT: r = "WDT"; break;
    case ESP_RST_BROWNOUT: r = "BROWNOUT"; break;
    case ESP_RST_DEEPSLEEP: r = "SLEEP"; bad = false; break;
    default: break;
  }
  if (abnormal) *abnormal = bad;
  return r;
}

static void setTrial(uint8_t st, uint32_t leftMs) {
  v.trialSt = st;
  v.trialLeftMs = leftMs;
  v.trialAt = millis();
}

static uint32_t trialLeft() {
  if (v.trialSt != MM_TRIAL_RUNNING) return v.trialSt == MM_TRIAL_EXPIRED ? 0 : v.trialLeftMs;
  uint32_t gone = millis() - v.trialAt;
  return gone >= v.trialLeftMs ? 0 : v.trialLeftMs - gone;
}

static uint32_t shownMs() {
  return v.state == MM_RUNNING ? v.baseMs + (millis() - v.baseAt) : v.baseMs;
}

static void setTitle(const char *t) { strlcpy(v.title, t, sizeof v.title); }

static void setState(uint8_t st, uint32_t ms) {
  uint32_t now = millis();
  if (st != v.state) {
    v.state = st;
    v.changedAt = now;
    v.baseMs = ms;
    v.baseAt = now;
    return;
  }
  if (st != MM_RUNNING) {
    v.baseMs = ms;
    return;
  }
  // Running: follow the gate's clock without visible jumps for small differences.
  int32_t diff = (int32_t)(ms - shownMs());
  if (abs(diff) > 40) {
    v.baseMs = ms;
    v.baseAt = now;
  } else {
    v.baseMs += diff / 4;
  }
}

// ---- input: line commands ---------------------------------------------------------------------------
static bool takeUart() {
  if (cfg.src == SRC_NOW) return false;
  s_lastUart = millis();
  v.from = FROM_UART;
  return true;
}

static void reply(Stream &out, const String &s) { out.println(s); }

static void panelLine(Stream &out) {
  String p = "{\"panel\":[" + String(cfg.panelW) + "," + String(cfg.panelH) + "," + String(cfg.chain) +
             "],\"clkphase\":" + String(cfg.clkphase ? 1 : 0) + ",\"pins\":{";
  for (int i = 0; i < 14; i++) p += String(i ? "," : "") + "\"" + PIN_NAMES[i] + "\":" + String(cfg.pins[i]);
  out.println(p + "}}");
}

static void statusLine(Stream &out) {
  uint8_t mac[6] = {};
  if (cfg.src != SRC_UART) esp_wifi_get_mac(WIFI_IF_STA, mac);
  char b[380];
  uint32_t now = millis();
  snprintf(b, sizeof b,
           "{\"fw\":\"" FW_VERSION "\",\"net\":%u,\"chan\":%u,\"src\":\"%s\",\"bright\":%u,\"from\":\"%s\","
           "\"uart_age_ms\":%ld,\"now_age_ms\":%ld,\"state\":%u,\"ms\":%lu,\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
           "\"ticker\":\"%s\",\"uart_pin\":%d,\"reset\":\"%s\",\"rx_now\":%lu,\"drop_now\":%lu}",
           cfg.net, cfg.chan, SRC_NAMES[cfg.src], cfg.bright, v.from == FROM_UART ? "uart" : v.from == FROM_NOW ? "now" : "none",
           s_lastUart ? (long)(now - s_lastUart) : -1L, s_lastNow ? (long)(now - s_lastNow) : -1L, v.state,
           (unsigned long)shownMs(), mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], cfg.ticker,
           s_uartPin == 1 ? LINK_PIN_A : s_uartPin == 2 ? LINK_PIN_B : -1, resetReason(),
           (unsigned long)s_rxOk, (unsigned long)s_rxDrop);
  out.println(b);
  panelLine(out);
}

static void startRadio();
static void applyBrightness();

// Returns true if the line was one of the gate's display commands.
static bool handleLine(String line, Stream &out, bool fromUsb) {
  line.trim();
  if (line.isEmpty()) return false;
  int sp = line.indexOf(' ');
  String cmd = sp < 0 ? line : line.substring(0, sp);
  String arg = sp < 0 ? String() : line.substring(sp + 1);
  arg.trim();
  cmd.toUpperCase();
  long n = arg.toInt();

  // display commands (from the gate, or typed on USB for testing)
  if (cmd == "RESET") { if (takeUart()) { setTitle("READY"); setState(MM_READY, 0); } return true; }
  if (cmd == "TITLE") {
    if (!takeUart()) return true;
    String t = arg;
    t.toUpperCase();
    if (t == "READY") setState(MM_READY, 0);
    else if (t == "PAUSED") setState(MM_PAUSED, 0);
    setTitle(arg.c_str());
    return true;
  }
  if (cmd == "SYNC") { if (takeUart()) { setState(MM_RUNNING, n); setTitle("RUN"); } return true; }
  if (cmd == "FINISH") { if (takeUart()) { setState(MM_STOPPED, n); setTitle("FINISH"); } return true; }
  if (cmd == "PAUSE") { if (takeUart()) { setState(MM_PAUSED, n); setTitle("PAUSED"); } return true; }
  if (cmd == "TRIAL") {  // TRIAL <ms left> <0 idle | 1 running | 2 expired>
    int sp2 = arg.indexOf(' ');
    if (takeUart()) setTrial(sp2 < 0 ? MM_TRIAL_RUNNING : arg.substring(sp2 + 1).toInt(), n);
    return true;
  }
  if (!fromUsb) return false;  // the gate never sends anything else; ignore noise

  if (cmd == "SET") {
    int s2 = arg.indexOf(' ');
    String k = s2 < 0 ? arg : arg.substring(0, s2), val = s2 < 0 ? String() : arg.substring(s2 + 1);
    k.toLowerCase();
    val.trim();
    String raw = val;
    val.toLowerCase();
    long x = val.toInt();
    bool radio = false;
    if (k == "net" && x >= 0 && x <= 255) { cfg.net = x; }
    else if (k == "chan" && x >= 1 && x <= 13) { cfg.chan = x; radio = true; }
    else if (k == "bright" && x >= 1 && x <= 255) { cfg.bright = x; applyBrightness(); }
    else if (k == "panel") {  // SET panel <width> <height> [chain]
      int w = 0, h = 0, c = 1;
      if (sscanf(val.c_str(), "%d %d %d", &w, &h, &c) < 2 || w < 16 || w > 256 || h < 8 || h > 128 || c < 1 || c > 8) {
        reply(out, "ERR SET panel <width 16-256> <height 8-128> [chain 1-8]");
        return false;
      }
      cfg.panelW = w;
      cfg.panelH = h;
      cfg.chain = c;
      radio = true;  // restart to apply
    }
    else if (k == "clkphase" && (val == "0" || val == "1")) { cfg.clkphase = x; radio = true; }
    else if (k == "pin" || k == "pins") {  // SET pin <name> <gpio> | SET pins default
      if (val == "default") {
        memcpy(cfg.pins, PIN_DEFAULTS, sizeof cfg.pins);
      } else {
        char name[8] = "";
        int gpio = -2;
        sscanf(val.c_str(), "%7s %d", name, &gpio);
        int i = 0;
        while (i < 14 && strcmp(name, PIN_NAMES[i])) i++;
        if (i == 14 || gpio < -1 || gpio > 48) {
          reply(out, "ERR SET pin <r1|g1|b1|r2|g2|b2|a|b|c|d|e|lat|oe|clk> <gpio>   or   SET pins default");
          return false;
        }
        cfg.pins[i] = gpio;
      }
      radio = true;  // restart to apply
    }
    else if (k == "ticker") {
      raw.toUpperCase();  // the 3x5 font reads better in capitals
      strlcpy(cfg.ticker, val == "off" ? "" : raw.c_str(), sizeof cfg.ticker);
    }
    else if (k == "src" && (val == "auto" || val == "uart" || val == "now")) {
      cfg.src = val == "auto" ? SRC_AUTO : val == "uart" ? SRC_UART : SRC_NOW;
      radio = true;
    }
    else { reply(out, "ERR SET net <0-255> | chan <1-13> | src auto|uart|now | bright <1-255> | ticker <text>|off"); return false; }
    saveCfg();
    if (radio) { reply(out, "OK (restarting)"); delay(50); ESP.restart(); }
    reply(out, "OK");
  } else if (cmd == "STATUS" || cmd == "GET") {
    statusLine(out);
  } else if (cmd == "TEST") {
    s_test = !s_test;
    reply(out, s_test ? "OK test pattern on" : "OK test pattern off");
  } else if (cmd == "REBOOT") {
    reply(out, "OK");
    delay(50);
    ESP.restart();
  } else if (cmd == "HELP") {
    reply(out, "RESET | TITLE <t> | SYNC <ms> | FINISH <ms> | PAUSE <ms>   (what the gate sends)\n"
               "SET net|chan|src|bright|ticker <v> | STATUS | TEST | REBOOT\n"
               "SET panel <w> <h> [chain] | SET clkphase 0|1 | SET pin <name> <gpio> | SET pins default   (restarts)");
  } else {
    reply(out, "ERR " + line);
  }
  return false;
}

// Line assembly for one input. For the link pins `pin` is 1 / 2: the display follows the first pin that
// delivers valid commands and ignores the other (the gate may drive both) until that one goes quiet.
struct LineReader {
  String buf;
  void pump(Stream &in, uint8_t pin) {
    while (in.available()) {
      char c = in.read();
      if (c != '\n') {
        if (c != '\r' && buf.length() < 80) buf += c;
        continue;
      }
      if (!pin) {
        handleLine(buf, Serial, true);
      } else {
        uint32_t now = millis();
        bool mine = !s_uartPin || s_uartPin == pin || now - s_pinSeen[s_uartPin] > 2000;
        if (mine && handleLine(buf, Serial, false)) {
          s_uartPin = pin;
          s_pinSeen[pin] = now;
        }
      }
      buf = "";
    }
  }
};
static LineReader s_usb, s_linkA, s_linkB;

// ---- input: ESP-NOW ---------------------------------------------------------------------------------------
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static MMDisp s_pkt;
static uint8_t s_pktMac[6];
static uint32_t s_pktAt = 0;
static volatile bool s_pktNew = false;
static uint8_t s_master[6];
static bool s_haveMaster = false;

static void handleRx(const uint8_t *mac, const uint8_t *d, int len) {
  if (!mmHdrOk(d, len, cfg.net) || len != (int)sizeof(MMDisp)) { s_rxDrop++; return; }
  const MMHdr *h = (const MMHdr *)d;
  if (h->type != MM_DISP || h->role != MM_ROLE_HUB) { s_rxDrop++; return; }
  s_rxOk++;
  portENTER_CRITICAL(&s_mux);
  memcpy(&s_pkt, d, sizeof s_pkt);
  memcpy(s_pktMac, mac, 6);
  s_pktAt = millis();
  s_pktNew = true;
  portEXIT_CRITICAL(&s_mux);
}
#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void onRx(const esp_now_recv_info_t *info, const uint8_t *d, int len) { handleRx(info->src_addr, d, len); }
#else
static void onRx(const uint8_t *mac, const uint8_t *d, int len) { handleRx(mac, d, len); }
#endif

static void startRadio() {
  if (cfg.src == SRC_UART) return;
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(cfg.chan, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init failed");
    return;
  }
  esp_now_register_recv_cb(onRx);
}

static void pollNow() {
  if (!s_pktNew) return;
  MMDisp p;
  uint8_t mac[6];
  uint32_t at;
  portENTER_CRITICAL(&s_mux);
  p = s_pkt;
  memcpy(mac, s_pktMac, 6);
  at = s_pktAt;
  s_pktNew = false;
  portEXIT_CRITICAL(&s_mux);

  uint32_t now = millis();
  // Follow one end gate: another one on the same net id is ignored until ours has been silent for 3 s.
  if (s_haveMaster && memcmp(mac, s_master, 6) != 0 && now - s_lastNow < 3000) return;
  memcpy(s_master, mac, 6);
  s_haveMaster = true;
  s_lastNow = now;
  if (cfg.src == SRC_AUTO && s_lastUart && now - s_lastUart < UART_PREF_MS) return;  // UART is live: it wins
  v.from = FROM_NOW;

  uint32_t ms = p.elapsedMs + (p.state == MM_RUNNING ? now - at : 0);
  v.gateLink = p.flags & MM_DF_LINK;
  v.synced = p.flags & MM_DF_SYNCED;
  v.manual = p.flags & MM_DF_MANUAL;
  v.battPct = p.battPct;
  v.peerPct = p.peerPct;
  setTrial(p.trialState, p.trialState == MM_TRIAL_RUNNING && p.trialLeftMs > now - at ? p.trialLeftMs - (now - at)
                                                                                     : p.trialLeftMs);
  static const char *TITLES[] = {"READY", "RUN", "FINISH", "PAUSED"};
  if (p.state <= MM_PAUSED) {
    setState(p.state, ms);
    setTitle(TITLES[p.state]);
  }
}

// ---- drawing ------------------------------------------------------------------------------------------
static MatrixPanel_I2S_DMA *dma = nullptr;
static int W = PANEL_W * PANEL_CHAIN, H = PANEL_H;  // set from cfg in setup()

static uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) { return dma->color565(r, g, b); }

static void applyBrightness() {
  if (dma) dma->setBrightness8(cfg.bright);
}

// Seven-segment digits: scale to any panel, read well from across a room.
static const uint8_t SEG[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};

static void drawDigit(int x, int y, int w, int h, int t, uint8_t d, uint16_t c) {
  uint8_t m = SEG[d];
  int hm = (h - t) / 2;
  if (m & 0x01) dma->fillRect(x, y, w, t, c);                   // a
  if (m & 0x02) dma->fillRect(x + w - t, y, t, hm + t, c);      // b
  if (m & 0x04) dma->fillRect(x + w - t, y + hm, t, h - hm, c); // c
  if (m & 0x08) dma->fillRect(x, y + h - t, w, t, c);           // d
  if (m & 0x10) dma->fillRect(x, y + hm, t, h - hm, c);         // e
  if (m & 0x20) dma->fillRect(x, y, t, hm + t, c);              // f
  if (m & 0x40) dma->fillRect(x, y + hm, w, t, c);              // g
}

// Draws "12.345" / "1:23.45" centred in the box (bx, by, bw, bh).
static void drawTime(const char *s, int bx, int by, int bw, int bh, uint16_t c) {
  int nd = 0, ns = 0;
  for (const char *p = s; *p; p++) (*p >= '0' && *p <= '9') ? nd++ : ns++;
  int h = bh;
  int t = max(1, (h + 4) / 9);
  int gap = max(1, t / 2 + 1);
  int dw = min((int)(h * 0.6f), (bw - ns * (t + gap) - (nd - 1) * gap) / max(1, nd));
  dw = max(dw, 3);
  h = min(h, dw * 2 + t);  // keep the digits from getting thin and tall
  int total = nd * dw + (nd - 1) * gap + ns * (t + gap);
  int x = bx + (bw - total) / 2, y = by + (bh - h) / 2;
  for (const char *p = s; *p; p++) {
    if (*p >= '0' && *p <= '9') {
      drawDigit(x, y, dw, h, t, *p - '0', c);
      x += dw + gap;
    } else if (*p == '.') {
      dma->fillRect(x, y + h - t, t, t, c);
      x += t + gap;
    } else if (*p == ':') {
      dma->fillRect(x, y + h / 3 - t / 2, t, t, c);
      dma->fillRect(x, y + (2 * h) / 3 - t / 2, t, t, c);
      x += t + gap;
    }
  }
}

static void fmtTime(uint32_t ms, char *out, size_t n) {
  if (ms < 60000UL) snprintf(out, n, "%lu.%03lu", ms / 1000, ms % 1000);
  else if (ms < 600000UL) snprintf(out, n, "%lu:%02lu.%02lu", ms / 60000, (ms / 1000) % 60, (ms % 1000) / 10);
  else snprintf(out, n, "%lu:%02lu.%lu", ms / 60000, (ms / 1000) % 60, (ms % 1000) / 100);
}

static void textAt(int x, int y, const char *s, uint16_t c) {
  dma->setTextColor(c);
  dma->setCursor(x, y);
  dma->print(s);
}

// ---- branding ------------------------------------------------------------------------------------------
static const int FOOT_H = 7;  // bottom line height (TomThumb: 5 px glyphs + gap)
static const uint8_t BLUE_R = 0, BLUE_G = 190, BLUE_B = 180;  // the logo's blue

// Draws the first `cols` columns of a 1-bit mask (Adafruit drawBitmap layout) in one colour.
static void drawMask(const uint8_t *bits, int w, int h, int x0, int y0, int cols, uint16_t c) {
  int stride = (w + 7) / 8;
  for (int y = 0; y < h; y++)
    for (int x = 0; x < cols && x < w; x++)
      if (pgm_read_byte(&bits[y * stride + x / 8]) & (0x80 >> (x & 7))) dma->drawPixel(x0 + x, y0 + y, c);
}

static int smallTextW(const char *s) {
  int16_t bx, by;
  uint16_t w, h;
  dma->setFont(&TomThumb);
  dma->getTextBounds(s, 0, 10, &bx, &by, &w, &h);
  dma->setFont(nullptr);
  return w;
}

static void smallText(int x, int baseline, const char *s, uint16_t c) {
  dma->setFont(&TomThumb);
  dma->setTextColor(c);
  dma->setCursor(x, baseline);
  dma->print(s);
  dma->setFont(nullptr);
}

// Boot: the SoBotz logo wipes in with MICROMOUSE TIMING under it, then the gate icon. An abnormal last
// reset (crash, watchdog, brownout) is shown at the bottom of the first screen.
static void splash() {
  bool bad;
  const char *why = resetReason(&bad);
  char rst[24];
  snprintf(rst, sizeof rst, "RESET: %s", why);

  const char *sub = "MICROMOUSE TIMING";
  int x0 = (W - LOGO_W) / 2, y0 = (H - LOGO_H - 8) / 2;
  uint32_t t0 = millis();
  for (uint32_t t = 0; t < (bad ? 4000u : 2600u); t = millis() - t0) {
    dma->clearScreen();
    int cols = (int)(t * LOGO_W / 600);
    drawMask(LOGO_WHITE, LOGO_W, LOGO_H, x0, y0, cols, rgb(255, 255, 255));
    drawMask(LOGO_BLUE, LOGO_W, LOGO_H, x0, y0, cols, rgb(BLUE_R, BLUE_G, BLUE_B));
    if (t > 700) smallText((W - smallTextW(sub)) / 2, y0 + LOGO_H + 7, sub, rgb(200, 200, 200));
    if (bad) smallText((W - smallTextW(rst)) / 2, H - 1, rst, rgb(255, 60, 0));
    dma->flipDMABuffer();
    delay(20);
  }
  int ix = (W - ICON_W) / 2, iy = (H - ICON_H) / 2;
  t0 = millis();
  for (uint32_t t = 0; t < 2000; t = millis() - t0) {
    dma->clearScreen();
    drawMask(ICON, ICON_W, ICON_H, ix, iy, (int)(t * ICON_W / 500), rgb(255, 255, 255));
    dma->flipDMABuffer();
    delay(20);
  }
}

// Bottom line: "SOBOTZ  X  <ticker>". Centred when it fits the panel, otherwise the whole line scrolls.
static const int FOOT_GAP = 5;  // space around the X

static int footerW() {
  return smallTextW("SOBOTZ") + FOOT_GAP + smallTextW("X") + FOOT_GAP + smallTextW(cfg.ticker);
}

static void drawFooterAt(int x) {
  int base = H - 1;  // TomThumb draws upwards from the baseline
  smallText(x, base, "SO", rgb(255, 255, 255));
  x += smallTextW("SO") + 1;
  smallText(x, base, "BOTZ", rgb(BLUE_R, BLUE_G, BLUE_B));
  x += smallTextW("BOTZ") + FOOT_GAP;
  smallText(x, base, "X", rgb(110, 110, 110));
  x += smallTextW("X") + FOOT_GAP;
  smallText(x, base, cfg.ticker, rgb(190, 190, 190));
}

static void drawFooter(uint32_t now) {
  int w = footerW();
  if (w <= W) {
    drawFooterAt((W - w) / 2);
    return;
  }
  int period = w + W / 2;  // one copy follows the other with half a panel of space
  int x = -(int)((now / 45) % period);
  drawFooterAt(x);
  drawFooterAt(x + period);
}

static void render() {
  uint32_t now = millis();
  dma->clearScreen();

  if (s_test) {
    // Each half of the panel (upper rows use the R1/G1/B1 pins, lower rows R2/G2/B2) gets red, green, blue
    // and white stripes, and a white frame shows the configured size:
    //  - a stripe black or a colour wrong in one half only: that half's colour pin (e.g. no blue on top = B1)
    //  - the frame not on the panel's edge, picture in bands or repeated: the panel size / scan is different
    static const uint8_t RGBW[4][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255}};
    int sw = (W - 2) / 4;
    for (int i = 0; i < 4; i++) {
      uint16_t c = rgb(RGBW[i][0], RGBW[i][1], RGBW[i][2]);
      dma->fillRect(1 + i * sw, 1, sw, H / 2 - 1, c);
      dma->fillRect(1 + i * sw, H / 2, sw, H - H / 2 - 1, c);
    }
    dma->drawRect(0, 0, W, H, rgb(255, 255, 255));
    dma->drawFastHLine(0, H / 2 - 1, W, 0);  // a dark line where the halves meet
    dma->flipDMABuffer();
    return;
  }

  uint32_t lastData = max(s_lastUart, s_lastNow);
  bool noData = !lastData || now - lastData > DATA_LOST_MS;

  uint16_t cWhite = rgb(255, 255, 255), cGreen = rgb(0, 255, 60), cAmber = rgb(255, 150, 0), cRed = rgb(255, 0, 0);
  uint16_t cDim = rgb(90, 90, 90), cBlue = rgb(40, 120, 255);

  // header: state text left, link state right
  char title[24];
  if (noData) strcpy(title, "NO SIGNAL");
  else {
    strlcpy(title, v.title, sizeof title);
    if (v.state != MM_READY && !v.synced) strlcat(title, "~", sizeof title);   // start time approximate
    if (v.state != MM_READY && v.manual) strlcat(title, "*", sizeof title);    // started by hand
  }
  uint16_t cTitle = noData ? cRed : v.state == MM_READY ? cGreen : v.state == MM_RUNNING ? cBlue
                  : v.state == MM_STOPPED ? cGreen : cAmber;
  // link dot: green = fine, amber = end gate cannot hear the start gate, red = nothing from the end gate
  uint16_t cDot = noData ? cRed : (v.from == FROM_NOW && !v.gateLink) ? cAmber : cGreen;
  dma->fillRect(W - 3, 1, 3, 3, cDot);
  // top right: trial countdown while it is in use, otherwise where the data comes from (U = UART, W = wireless)
  int rightX = W - 5;
  if (!noData && v.trialSt != MM_TRIAL_IDLE) {
    uint32_t left = trialLeft();
    uint32_t sec = (left + 999) / 1000;
    char tb[8];
    snprintf(tb, sizeof tb, "%lu:%02lu", (unsigned long)(sec / 60), (unsigned long)(sec % 60));
    rightX = W - 5 - (int)strlen(tb) * 6;
    bool up = left == 0;
    if (!up || (now / 400) % 2) textAt(rightX, 0, tb, up ? cRed : left <= 60000 ? cAmber : cWhite);
  } else if (!noData) {
    rightX = W - 10;
    textAt(rightX, 0, v.from == FROM_UART ? "U" : "W", cDim);
  }
  int maxChars = max(1, (rightX - 2) / 6);
  if ((int)strlen(title) > maxChars) title[maxChars] = 0;
  textAt(0, 0, title, cTitle);

  // big time
  uint16_t c;
  bool on = true;
  switch (v.state) {
    case MM_RUNNING: c = cWhite; break;
    case MM_STOPPED: c = cGreen; on = now - v.changedAt > FINISH_BLINK_MS || ((now - v.changedAt) / 250) % 2 == 0; break;
    case MM_PAUSED: c = cAmber; on = (now / 500) % 2 == 0; break;
    default: c = cGreen; break;
  }
  if (noData) c = cDim;
  char t[16];
  fmtTime(shownMs(), t, sizeof t);
  int foot = cfg.ticker[0] ? FOOT_H : 0;
  if (on) drawTime(t, 0, 10, W, H - 11 - foot, c);
  if (foot) drawFooter(now);

  dma->flipDMABuffer();
}

// ---- Arduino ----------------------------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  loadCfg();
  // Receive only, on both link pins: crossed wiring still works and this board never drives the cable.
  Serial1.begin(LINK_BAUD, SERIAL_8N1, LINK_PIN_A, -1);
  Serial2.begin(LINK_BAUD, SERIAL_8N1, LINK_PIN_B, -1);

  const int8_t *p = cfg.pins;
  HUB75_I2S_CFG::i2s_pins pins = {p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11], p[12], p[13]};
  W = cfg.panelW * cfg.chain;
  H = cfg.panelH;
  HUB75_I2S_CFG mx(cfg.panelW, cfg.panelH, cfg.chain, pins);
  mx.driver = PANEL_DRIVER;
  mx.clkphase = cfg.clkphase;
  mx.double_buff = true;
  dma = new MatrixPanel_I2S_DMA(mx);
  if (!dma->begin()) {
    // Not enough DMA memory for two frames (big panel / long chain): one frame, drawn while shown.
    Serial.println("HUB75: no memory for double buffering, using one frame");
    delete dma;
    mx.double_buff = false;
    dma = new MatrixPanel_I2S_DMA(mx);
    if (!dma->begin()) Serial.println("HUB75 init failed (memory or pins)");
  }
  dma->setTextWrap(false);
  dma->setTextSize(1);
  applyBrightness();

  startRadio();
  splash();
  Serial.printf("MMDISP " FW_VERSION " ready (last reset: %s), HELP for commands\n", resetReason());
}

void loop() {
  s_usb.pump(Serial, 0);
  s_linkA.pump(Serial1, 1);
  s_linkB.pump(Serial2, 2);
  pollNow();

  static uint32_t lastFrame = 0;
  uint32_t now = millis();
  if (now - lastFrame >= 20) {
    lastFrame = now;
    render();
  }
}
