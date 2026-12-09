// ESP8266 WiFi clock: shows local time plus live Claude Code / Codex CLI
// working status and usage quota, polled from a small bridge service that
// runs on the developer's Mac (see ../bridge/bridge.py).
//
// Display: 240x240 SPI ST7789 (TFT_eSPI). Pin mapping is set via build_flags
// in platformio.ini - edit those if your wiring differs.

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiManager.h>
#include "wifi_recovery.h"
#include "wifi_retry_settings.h"
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <AnimatedGIF.h>
#include <time.h>

#include "config.h"
#include "quota_windows.h"
#include "img/claude_sprite.h"
#include "img/codex_sprite.h"
#include "img/claude_logo.h"
#include "img/codex_logo.h"
#include "img/logo24.h"
#include "fonts/inter13.h"
#include "fonts/inter32.h"

TFT_eSPI tft = TFT_eSPI();
ESP8266WebServer webServer(80);

// ---------- custom sprite storage (LittleFS) ----------
// Custom uploads replace the compiled-in default animation without needing a
// firmware rebuild. You POST a raw .gif straight to /sprite/claude or
// /sprite/codex (the device serves its own upload page at "/"); the ESP8266
// decodes and rescales the GIF *on-device* (AnimatedGIF, line-by-line so it
// never needs a full-canvas buffer) into the wire format below, which the
// display path then reads back frame-by-frame:
//   [1 byte frame count][frame0 bytes][frame1 bytes]...
// Each frame is exactly CLAUDE_SPRITE_W x H (or CODEX_SPRITE_W x H) RGB565
// pixels, byte order matching tools/convert_sprites.py's to_rgb565() so the
// compiled-in defaults and custom uploads share one draw path.
const char *CLAUDE_SPRITE_FILE = "/c.bin";
const char *CODEX_SPRITE_FILE = "/x.bin";
const char *CLAUDE_GIF_FILE = "/c.gif"; // raw upload, decoded then removed
const char *CODEX_GIF_FILE = "/x.gif";
const int MAX_CUSTOM_FRAMES = 8;
const size_t CLAUDE_FRAME_BYTES = (size_t)CLAUDE_SPRITE_W * CLAUDE_SPRITE_H * 2;
const size_t CODEX_FRAME_BYTES = (size_t)CODEX_SPRITE_W * CODEX_SPRITE_H * 2;

// We never hold a whole sprite frame in RAM. Decoding a GIF needs ~24KB of
// heap for AnimatedGIF's own buffers, which wouldn't fit alongside a static
// full-frame buffer (a 120x120 frame is ~28KB) on the ESP8266's ~80KB. So both
// the display path and the decoder work one screen-row at a time through these
// two small scratch rows (SCREEN_W is the widest we ever need).
uint16_t rowBuf[SCREEN_W];     // current row being drawn / decoded
uint16_t prevRowBuf[SCREEN_W]; // decode only: same row from the previous frame

bool claudeCustom = false;
int claudeCustomFrames = 0;
bool codexCustom = false;
int codexCustomFrames = 0;
uint32_t spriteRev = 0; // bumped on upload/reset so the Mac mirror re-fetches

const int SCREEN_CX = 120, SCREEN_CY = 120;
const int RING_MARGIN = 4;      // inset from screen edge
const int RING_THICKNESS = 10;  // ring bar thickness
const unsigned long ANIM_INTERVAL_MS = 120;  // sprite frame advance
const unsigned long FLASH_INTERVAL_MS = 400; // "urgent" flash speed
const unsigned long SWITCH_BOTH_MS = 2000;   // both apps working: alternate fast
const unsigned long SWITCH_IDLE_MS = 6000;   // neither working: alternate slow

enum ActiveApp { APP_CLAUDE, APP_CODEX };
ActiveApp currentApp = APP_CLAUDE;
unsigned long lastSwitchMs = 0;

// Display override, settable from the Mac app via POST /api/display:
// auto = follow working status, claude/codex = pin that app on screen,
// net/music = show Mac-side telemetry pages instead of the pet,
// dual = both apps' quota on one page (no pet, see the dual quota page below).
enum DisplayMode {
  MODE_AUTO,
  MODE_CLAUDE,
  MODE_CODEX,
  MODE_NET,
  MODE_MUSIC,
  MODE_STOCK,
  MODE_DUAL,
  MODE_SUMMARY
};
DisplayMode displayMode = MODE_AUTO;
bool resetTimeDateTime = false;
bool resetTimeFormatDirty = false;
// Snapshot time, not the device's uptime: works over USB without Wi-Fi/NTP.
time_t statusEpoch = 0;
int statusUtcOffsetMin = 0;
bool statusClockKnown = false;

const char *resetTimeFormatName() { return resetTimeDateTime ? "datetime" : "countdown"; }

bool setResetTimeFormat(String format) {
  format.trim();
  if (format != "countdown" && format != "datetime") return false;
  bool next = format == "datetime";
  if (next != resetTimeDateTime) resetTimeFormatDirty = true;
  resetTimeDateTime = next;
  return true;
}

void saveResetTimeFormat() {
  File f = LittleFS.open(RESET_TIME_FORMAT_FILE, "w");
  if (f) { f.println(resetTimeFormatName()); f.close(); }
}

void loadResetTimeFormat() {
  File f = LittleFS.open(RESET_TIME_FORMAT_FILE, "r");
  if (f) { setResetTimeFormat(f.readStringUntil('\n')); f.close(); }
}

// Prefer the fixed reset instant; older payloads can fall back to minutes.
// Never invent a date before both clock and timezone are supplied.
String resetDateText(int minutes, const char *format, time_t resetAt = 0) {
  if ((minutes < 0 && resetAt == 0) || !statusClockKnown) return "-";
  time_t local = (resetAt > 0 ? resetAt : statusEpoch + (time_t)minutes * 60)
                + (long)statusUtcOffsetMin * 60;
  struct tm parts;
  gmtime_r(&local, &parts);
  char text[24];
  strftime(text, sizeof(text), format, &parts);
  return String(text);
}

const char *displayModeName(DisplayMode m) {
  if (m == MODE_CLAUDE) return "claude";
  if (m == MODE_CODEX) return "codex";
  if (m == MODE_NET) return "net";
  if (m == MODE_MUSIC) return "music";
  if (m == MODE_STOCK) return "stock";
  if (m == MODE_DUAL) return "dual";
  if (m == MODE_SUMMARY) return "summary";
  return "auto";
}

bool setDisplayModeByName(String mode) {
  mode.trim();
  if (mode == "auto") displayMode = MODE_AUTO;
  else if (mode == "claude") displayMode = MODE_CLAUDE;
  else if (mode == "codex") displayMode = MODE_CODEX;
  else if (mode == "net") displayMode = MODE_NET;
  else if (mode == "music") displayMode = MODE_MUSIC;
  else if (mode == "stock") displayMode = MODE_STOCK;
  else if (mode == "dual") displayMode = MODE_DUAL;
  else if (mode == "summary") displayMode = MODE_SUMMARY;
  else return false;
  return true;
}

// Wi-Fi stays available on ordinary power-up, but is switched off after a
// Windows bridge completes the USB handshake when this setting is enabled.
bool usbWifiOffWhenWired = false;
bool wifiDisabledForWiredLink = false;
uint32_t wifiRetrySeconds = WIFI_RETRY_DEFAULT_SECONDS;

// When AUTO and the Mac reports audio playing, the screen auto-switches to the
// music page and back when it stops — same spirit as the Claude/Codex auto
// switch. Only AUTO does this; a pinned mode is always honored as-is.
bool statusMusicPlaying = false;
DisplayMode lastEffectiveMode = MODE_AUTO;

// ---------- net speed mode state ----------
// Rendering is decoupled from the network: pollNet() fetches every 2s and
// only refills a queue of 250ms samples (the bridge samples at 4Hz and tags
// them with a running seq, so nothing is drawn twice or skipped). The sweep
// itself consumes exactly one queued sample every NET_DRAW_INTERVAL_MS, so
// the trace advances at a constant rate no matter how long HTTP takes.
const unsigned long NET_POLL_INTERVAL_MS = 2000; // queue refill cadence
const unsigned long NET_DRAW_INTERVAL_MS = 250;  // one chart step per bridge sample
const int NET_QUEUE = 32;
long netQRx[NET_QUEUE], netQTx[NET_QUEUE]; // ring buffer of pending samples
int netQHead = 0, netQCount = 0;
long netSeq = -1;                          // last bridge sample seq consumed into the queue
long netCurRx = 0, netCurTx = 0;           // smoothed readout for the header
int netCpuPct = -1, netMemPct = -1;        // Mac CPU/MEM row; -1 = bridge sends none (hidden)
String netLastCpuVal, netLastMemVal;       // change detection for the CPU/MEM values
bool netSysLabelsDrawn = false;
unsigned long lastNetPollMs = 0;
unsigned long lastNetDrawMs = 0;
bool netChromeDrawn = false;
bool netHeaderDirty = false;

// Chart layout (task-manager style scrolling area chart, newest at the right)
const int NET_CHART_X = 8, NET_CHART_Y = 60, NET_CHART_W = 224, NET_CHART_H = 128;
long netHistRx[NET_CHART_W], netHistTx[NET_CHART_W]; // one 250ms sample per column
long netScale = 10240;    // current "nice" full-scale value (whole chart shares it)
String netLastDl, netLastUl, netLastScaleText; // change detection for partial redraws

// ---------- music mode state ----------
const int MUSIC_COVER_W = 128;
const int MUSIC_COVER_H = 128;
// Title/artist come as a Mac-rendered bitmap strip (232x44) because the
// panel fonts are ASCII-only and CJK titles would render as blanks.
const int MUSIC_TEXT_W = 232;
const int MUSIC_TEXT_H = 44;
const int MUSIC_TEXT_X = 4, MUSIC_TEXT_Y = 150;
const unsigned long MUSIC_POLL_INTERVAL_MS = 2000;
// ---------- stock watchlist mode state ----------
// Rows come pre-formatted from the bridge (GET /stock or serial #STOCK):
// ASCII code + price/pct strings + up flag, so the firmware just paints.
const unsigned long STOCK_POLL_INTERVAL_MS = 5000;
const int MAX_STOCKS = 4;
struct StockRow {
  String code, price, pct;
  int up = 0; // 1 rising (red, CN convention) / -1 falling (green) / 0 flat
};
StockRow stocks[MAX_STOCKS];
int stockCount = 0;
bool stockEverLoaded = false;
bool stockDirty = false;
bool stockChromeDrawn = false;
String stockLastCode[MAX_STOCKS]; // top line (code + CJK name strip)
String stockLastVal[MAX_STOCKS];  // value line (price + pct)
unsigned long lastStockPollMs = 0;
// CJK names come as Mac-rendered RGB565 strips (GET /stock/names.raw, one
// 156x16 strip per row) - names_rev says when to re-fetch. -1 = not drawn.
const int STOCK_NAME_W = 156, STOCK_NAME_H = 16;
int stockNamesRev = -1;
int stockNamesDrawnRev = -1;

String musicTitle, musicArtist, musicAlbum;
bool musicPlaying = false;
int musicElapsed = 0, musicDuration = 0;
int musicArtworkRev = -1;
int musicTextRev = -1;
bool musicHasArtwork = false;
bool musicChromeDrawn = false;
unsigned long lastMusicPollMs = 0;

int claudeFrame = 0;
int codexFrame = 0;
unsigned long lastAnimMs = 0;

bool flashOn = true;
unsigned long lastFlashMs = 0;

// Bridge host is not asked for during first-time WiFi setup: the Mac/Windows
// bridge discovers the device and pairs automatically (or set via /api/bridge).
String bridgeHost;

struct ClaudeStatus {
  String status = "unknown";
  long tokensToday = 0;
  int sessionMin = 0;
  int sessionWindowMin = 300;
  float fiveHourPct = -1; // real OAuth quota from the bridge, -1 = unknown
  int fiveHourResetMin = -1; // minutes until the 5h window resets
  time_t fiveHourResetAt = 0;
  float sevenDayPct = -1;
  int sevenDayResetMin = -1; // minutes until the 7-day window resets
  time_t sevenDayResetAt = 0;
  bool enabled = false;
  bool needsInput = false; // waiting on a permission/approval prompt
};

struct CodexStatus {
  String status = "unknown";
  long tokensToday = 0;
  float primaryPct = -1;
  int primaryResetMin = -1;
  time_t primaryResetAt = 0;
  int primaryWindowMin = 300;
  float weeklyPct = -1;
  int weeklyResetMin = -1;
  time_t weeklyResetAt = 0;
  bool enabled = false;
  bool needsInput = false;
};

struct AntigravityStatus {
  String status = "offline";
  float primaryPct = -1;
  int primaryResetMin = -1;
  time_t primaryResetAt = 0;
  int primaryWindowMin = 300;
  float weeklyPct = -1;
  int weeklyResetMin = -1;
  time_t weeklyResetAt = 0;
  bool enabled = false;
  bool needsInput = false;
};

ClaudeStatus claudeStatus;
CodexStatus codexStatus;
AntigravityStatus antigravityStatus;

unsigned long lastPollMs = 0;
unsigned long lastSuccessMs = 0;
bool everPolled = false;
bool mainUiShown = false;      // false while the config-portal screen is up
bool webServerStarted = false; // deferred: port 80 clashes with the portal

// ---------- backlight brightness ----------
// The panel backlight (TFT_BL, active LOW) is PWM-dimmable — the vendor's own
// firmware does the same. 0 = off, 100 = full. Persisted so it survives reboot.

int brightness = BRIGHTNESS_DEFAULT; // 0-100

void applyBrightness() {
  // analogWriteRange(100) is set in setup(), so the duty value is just the
  // inverted percentage (active LOW: 0 duty = always LOW = full on).
  analogWrite(TFT_BL, 100 - brightness);
}

void loadBrightness() {
  if (!LittleFS.exists(BRIGHTNESS_FILE)) return;
  File f = LittleFS.open(BRIGHTNESS_FILE, "r");
  if (!f) return;
  int v = f.readStringUntil('\n').toInt();
  f.close();
  if (v >= 0 && v <= 100) brightness = v;
}

void saveBrightness() {
  File f = LittleFS.open(BRIGHTNESS_FILE, "w");
  if (!f) return;
  f.println(brightness);
  f.close();
}

// ---------- persistence for display and wired Wi-Fi settings ----------

void loadDisplayMode() {
  if (!LittleFS.exists(DISPLAY_MODE_FILE)) return;
  File f = LittleFS.open(DISPLAY_MODE_FILE, "r");
  if (!f) return;
  String mode = f.readStringUntil('\n');
  f.close();
  if (!setDisplayModeByName(mode)) displayMode = MODE_AUTO;
}

void saveDisplayMode() {
  File f = LittleFS.open(DISPLAY_MODE_FILE, "w");
  if (!f) return;
  f.println(displayModeName(displayMode));
  f.close();
}

void loadUsbWifiOffWhenWired() {
  if (!LittleFS.exists(USB_WIFI_OFF_FILE)) return;
  File f = LittleFS.open(USB_WIFI_OFF_FILE, "r");
  if (!f) return;
  String value = f.readStringUntil('\n');
  f.close();
  value.trim();
  usbWifiOffWhenWired = (value == "1" || value == "true");
}

void saveUsbWifiOffWhenWired() {
  File f = LittleFS.open(USB_WIFI_OFF_FILE, "w");
  if (!f) return;
  f.println(usbWifiOffWhenWired ? "1" : "0");
  f.close();
}

void loadWifiRetrySeconds() {
  uint32_t seconds;
  if (readWifiRetrySeconds(LittleFS, seconds)) wifiRetrySeconds = seconds;
}

void disableWifiForWiredLink() {
  if (!usbWifiOffWhenWired || wifiDisabledForWiredLink) return;
  wifiDisabledForWiredLink = true;
  if (webServerStarted) {
    webServer.stop();
    webServerStarted = false;
  }
  WiFi.disconnect(false, false); // Keep the saved network for the next power-up.
  WiFi.mode(WIFI_OFF);
  Serial.println("[wifi] disabled for active USB link");
}

// ---------- persistence for the bridge host ----------

void loadBridgeHost() {
  if (LittleFS.exists(WIFI_CONFIG_FILE)) {
    File f = LittleFS.open(WIFI_CONFIG_FILE, "r");
    bridgeHost = f.readStringUntil('\n');
    bridgeHost.trim();
    f.close();
  }
}

void saveBridgeHost(const String &host) {
  File f = LittleFS.open(WIFI_CONFIG_FILE, "w");
  f.println(host);
  f.close();
}

// ---------- custom sprite loading ----------

// Checks LittleFS for a previously-uploaded custom sprite and validates its
// size before trusting it (frame count byte + exact expected byte length).
void loadCustomSpriteState() {
  claudeCustom = false;
  if (LittleFS.exists(CLAUDE_SPRITE_FILE)) {
    File f = LittleFS.open(CLAUDE_SPRITE_FILE, "r");
    if (f && f.size() >= 1) {
      uint8_t cnt = f.read();
      size_t expected = 1 + (size_t)cnt * CLAUDE_FRAME_BYTES;
      if (cnt > 0 && cnt <= MAX_CUSTOM_FRAMES && (size_t)f.size() == expected) {
        claudeCustom = true;
        claudeCustomFrames = cnt;
      }
    }
    if (f) f.close();
  }

  codexCustom = false;
  if (LittleFS.exists(CODEX_SPRITE_FILE)) {
    File f = LittleFS.open(CODEX_SPRITE_FILE, "r");
    if (f && f.size() >= 1) {
      uint8_t cnt = f.read();
      size_t expected = 1 + (size_t)cnt * CODEX_FRAME_BYTES;
      if (cnt > 0 && cnt <= MAX_CUSTOM_FRAMES && (size_t)f.size() == expected) {
        codexCustom = true;
        codexCustomFrames = cnt;
      }
    }
    if (f) f.close();
  }

  Serial.printf("[sprite] claude custom=%d frames=%d | codex custom=%d frames=%d\n", claudeCustom,
                claudeCustomFrames, codexCustom, codexCustomFrames);
}

int claudeFrameCount() { return claudeCustom ? claudeCustomFrames : CLAUDE_SPRITE_FRAMES; }
int codexFrameCount() { return codexCustom ? codexCustomFrames : CODEX_SPRITE_FRAMES; }

// Draws one sprite frame centered on screen, one row at a time so we never
// need a full-frame buffer: each row comes either from the custom LittleFS
// file (streamed) or the compiled-in PROGMEM default (copied row-by-row).
void drawSpriteFrame(bool custom, const char *file, const uint16_t *const *progmemFrames, int frameIdx, int w,
                     int h, size_t frameBytes) {
  int x0 = SCREEN_CX - w / 2, y0 = SCREEN_CY - h / 2;
  size_t rowBytes = (size_t)w * 2;
  if (custom) {
    File f = LittleFS.open(file, "r");
    if (!f) return;
    f.seek(1 + (size_t)frameIdx * frameBytes);
    for (int r = 0; r < h; r++) {
      f.read((uint8_t *)rowBuf, rowBytes);
      tft.pushImage(x0, y0 + r, w, 1, rowBuf);
    }
    f.close();
  } else {
    const uint16_t *frame = progmemFrames[frameIdx];
    for (int r = 0; r < h; r++) {
      memcpy_P(rowBuf, frame + (size_t)r * w, rowBytes);
      tft.pushImage(x0, y0 + r, w, 1, rowBuf);
    }
  }
}

// ---------- helpers ----------

String formatTokens(long tokens) {
  if (tokens >= 1000000) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%.1fM", tokens / 1000000.0);
    return String(buf);
  }
  if (tokens >= 1000) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%.1fk", tokens / 1000.0);
    return String(buf);
  }
  return String(tokens);
}

// ---------- drawing ----------

void drawStaticChrome() {
  tft.fillScreen(TFT_BLACK);
}

// Bridge unreachable / data stale -> flashing red overrides everything else,
// matches the "urgent, look now" state from the reference signal-light design.
bool bridgeStale() {
  if (!everPolled) return true;
  return (millis() - lastSuccessMs) >= 2UL * BRIDGE_POLL_INTERVAL_MS;
}

// True when the app currently on screen is waiting on a permission/approval
// prompt — drives the red "look now, act" border flash.
bool currentAppNeedsInput() {
  return currentApp == APP_CLAUDE ? claudeStatus.needsInput : codexStatus.needsInput;
}

// Working vs idle is now conveyed by the sprite animation itself (moving vs
// still), not by ring color. The ring just stays steady green, except
// bridge-stale which flashes red ("check it now") and overrides everything.
uint16_t currentStatusColor() {
  if (bridgeStale()) return flashOn ? TFT_RED : TFT_BLACK;
  return TFT_GREEN;
}

// The ring is skipped when nothing changed (see drawSquareRing) so the 5s
// poll doesn't visibly blank-and-repaint it. Anything that paints over the
// ring area must invalidate this cache.
float ringLastPct = -1000;
uint16_t ringLastColor = 1;

// Paints the full square border in one color (all four sides), used for the
// attention flash so the whole edge blinks, not just the filled quota arc.
void drawFullBorder(uint16_t color) {
  ringLastPct = -1000; // ring got painted over; next ring draw must repaint
  int x0 = RING_MARGIN, y0 = RING_MARGIN;
  int side = SCREEN_W - 2 * RING_MARGIN;
  tft.fillRect(x0, y0, side, RING_THICKNESS, color);                              // top
  tft.fillRect(x0, SCREEN_H - RING_MARGIN - RING_THICKNESS, side, RING_THICKNESS, color); // bottom
  tft.fillRect(x0, y0, RING_THICKNESS, side, color);                              // left
  tft.fillRect(SCREEN_W - RING_MARGIN - RING_THICKNESS, y0, RING_THICKNESS, side, color); // right
}

// Square progress ring hugging the screen edge. `pct` of the perimeter
// (clockwise from top-left) is drawn in `color`, the rest in dark grey.
void drawSquareRing(float pct, uint16_t color) {
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  if (pct == ringLastPct && color == ringLastColor) return; // nothing changed
  ringLastPct = pct;
  ringLastColor = color;

  int x0 = RING_MARGIN, y0 = RING_MARGIN;
  int x1 = SCREEN_W - RING_MARGIN, y1 = SCREEN_H - RING_MARGIN;
  int side = x1 - x0;
  float perimeter = side * 4.0;

  // Unfilled track is drawn black (not grey) so it blends into the background
  // and only the active quota portion is visible - still needs to be actively
  // repainted each time though, to erase a previously longer fill if the
  // percentage drops (e.g. a quota window reset).
  tft.fillRect(x0, y0, side, RING_THICKNESS, TFT_BLACK);                  // top
  tft.fillRect(x1 - RING_THICKNESS, y0, RING_THICKNESS, side, TFT_BLACK); // right
  tft.fillRect(x0, y1 - RING_THICKNESS, side, RING_THICKNESS, TFT_BLACK); // bottom
  tft.fillRect(x0, y0, RING_THICKNESS, side, TFT_BLACK);                  // left

  // filled portion, clockwise: top -> right -> bottom -> left
  float remaining = perimeter * (pct / 100.0);
  if (remaining <= 0) return;

  float seg = min(remaining, (float)side);
  tft.fillRect(x0, y0, (int)seg, RING_THICKNESS, color);
  remaining -= side;
  if (remaining <= 0) return;

  seg = min(remaining, (float)side);
  tft.fillRect(x1 - RING_THICKNESS, y0, RING_THICKNESS, (int)seg, color);
  remaining -= side;
  if (remaining <= 0) return;

  seg = min(remaining, (float)side);
  tft.fillRect(x1 - (int)seg, y1 - RING_THICKNESS, (int)seg, RING_THICKNESS, color);
  remaining -= side;
  if (remaining <= 0) return;

  seg = min(remaining, (float)side);
  tft.fillRect(x0, y1 - (int)seg, RING_THICKNESS, (int)seg, color);
}

void drawClaudeSprite(int frameIdx) {
  drawSpriteFrame(claudeCustom, CLAUDE_SPRITE_FILE, claude_sprite_frames, frameIdx, CLAUDE_SPRITE_W,
                  CLAUDE_SPRITE_H, CLAUDE_FRAME_BYTES);
}

void drawCodexSprite(int frameIdx) {
  drawSpriteFrame(codexCustom, CODEX_SPRITE_FILE, codex_sprite_frames, frameIdx, CODEX_SPRITE_W, CODEX_SPRITE_H,
                  CODEX_FRAME_BYTES);
}

String pctText(float pct) {
  return pct >= 0 ? String((int)pct) + "%" : "-";
}

// Quota readout below the sprite: two columns ("5h" / "Wk"), small grey label
// over a big font-4 percentage. Values repaint only when their text changes
// (force = after a full-screen clear), so the 5s poll never flashes them.
const int QUOTA_LABEL_Y = 183, QUOTA_VALUE_Y = 199;
const int QUOTA_COL1_X = 70, QUOTA_COL2_X = 170;
String lastQuota5h, lastQuotaWk;

// pushImage() colors must be pre-byte-swapped (this firmware never enables
// setSwapBytes; see the sprite pipeline). Natural RGB565 -> wire order:
inline uint16_t swap565(uint16_t c) { return (uint16_t)((c << 8) | (c >> 8)); }

// ---- Nothing-phone-style dot-matrix font (NDot look) ----
// Every piece of ASCII text on the device renders as round dots on a fixed
// grid with visible gaps. Proportional: each glyph is up to 5 columns wide
// (w), 7 rows tall; rows top->bottom, bit (w-1) = leftmost column.
// Sizes used: pitch 2 / r 0 = small labels (h13), pitch 3 / r 1 = values
// (h21), pitch 4 / r 1 = reset corner (h27), pitch 6 / r 2 = countdown (h41).
struct DotGlyph {
  char c;
  uint8_t w;
  uint8_t rows[7];
};

const DotGlyph dotGlyphs[] = {
    {'0', 5, {0b01110, 0b10001, 0b10011, 0b10101, 0b11001, 0b10001, 0b01110}},
    {'1', 5, {0b00100, 0b01100, 0b00100, 0b00100, 0b00100, 0b00100, 0b01110}},
    {'2', 5, {0b01110, 0b10001, 0b00001, 0b00010, 0b00100, 0b01000, 0b11111}},
    {'3', 5, {0b11111, 0b00010, 0b00100, 0b00010, 0b00001, 0b10001, 0b01110}},
    {'4', 5, {0b00010, 0b00110, 0b01010, 0b10010, 0b11111, 0b00010, 0b00010}},
    {'5', 5, {0b11111, 0b10000, 0b11110, 0b00001, 0b00001, 0b10001, 0b01110}},
    {'6', 5, {0b00110, 0b01000, 0b10000, 0b11110, 0b10001, 0b10001, 0b01110}},
    {'7', 5, {0b11111, 0b00001, 0b00010, 0b00100, 0b01000, 0b01000, 0b01000}},
    {'8', 5, {0b01110, 0b10001, 0b10001, 0b01110, 0b10001, 0b10001, 0b01110}},
    {'9', 5, {0b01110, 0b10001, 0b10001, 0b01111, 0b00001, 0b00010, 0b01100}},
    {'A', 5, {0b01110, 0b10001, 0b10001, 0b11111, 0b10001, 0b10001, 0b10001}},
    {'B', 5, {0b11110, 0b10001, 0b10001, 0b11110, 0b10001, 0b10001, 0b11110}},
    {'C', 5, {0b01110, 0b10001, 0b10000, 0b10000, 0b10000, 0b10001, 0b01110}},
    {'D', 5, {0b11110, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b11110}},
    {'E', 5, {0b11111, 0b10000, 0b10000, 0b11110, 0b10000, 0b10000, 0b11111}},
    {'F', 5, {0b11111, 0b10000, 0b10000, 0b11110, 0b10000, 0b10000, 0b10000}},
    {'G', 5, {0b01110, 0b10001, 0b10000, 0b10111, 0b10001, 0b10001, 0b01111}},
    {'H', 5, {0b10001, 0b10001, 0b10001, 0b11111, 0b10001, 0b10001, 0b10001}},
    {'I', 3, {0b111, 0b010, 0b010, 0b010, 0b010, 0b010, 0b111}},
    {'J', 5, {0b00111, 0b00010, 0b00010, 0b00010, 0b00010, 0b10010, 0b01100}},
    {'K', 5, {0b10001, 0b10010, 0b10100, 0b11000, 0b10100, 0b10010, 0b10001}},
    {'L', 5, {0b10000, 0b10000, 0b10000, 0b10000, 0b10000, 0b10000, 0b11111}},
    {'M', 5, {0b10001, 0b11011, 0b10101, 0b10101, 0b10001, 0b10001, 0b10001}},
    {'N', 5, {0b10001, 0b10001, 0b11001, 0b10101, 0b10011, 0b10001, 0b10001}},
    {'O', 5, {0b01110, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01110}},
    {'P', 5, {0b11110, 0b10001, 0b10001, 0b11110, 0b10000, 0b10000, 0b10000}},
    {'Q', 5, {0b01110, 0b10001, 0b10001, 0b10001, 0b10101, 0b10010, 0b01101}},
    {'R', 5, {0b11110, 0b10001, 0b10001, 0b11110, 0b10100, 0b10010, 0b10001}},
    {'S', 5, {0b01111, 0b10000, 0b10000, 0b01110, 0b00001, 0b00001, 0b11110}},
    {'T', 5, {0b11111, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100}},
    {'U', 5, {0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01110}},
    {'V', 5, {0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01010, 0b00100}},
    {'W', 5, {0b10001, 0b10001, 0b10001, 0b10101, 0b10101, 0b10101, 0b01010}},
    {'X', 5, {0b10001, 0b10001, 0b01010, 0b00100, 0b01010, 0b10001, 0b10001}},
    {'Y', 5, {0b10001, 0b10001, 0b01010, 0b00100, 0b00100, 0b00100, 0b00100}},
    {'Z', 5, {0b11111, 0b00001, 0b00010, 0b00100, 0b01000, 0b10000, 0b11111}},
    {'d', 5, {0b00001, 0b00001, 0b01101, 0b10011, 0b10001, 0b10011, 0b01101}},
    {'h', 5, {0b10000, 0b10000, 0b10110, 0b11001, 0b10001, 0b10001, 0b10001}},
    {'k', 5, {0b10000, 0b10000, 0b10010, 0b10100, 0b11000, 0b10100, 0b10010}},
    {'s', 5, {0b00000, 0b00000, 0b01111, 0b10000, 0b01110, 0b00001, 0b11110}},
    {'%', 5, {0b11001, 0b11010, 0b00010, 0b00100, 0b01000, 0b01011, 0b10011}},
    {':', 1, {0b0, 0b0, 0b1, 0b0, 0b1, 0b0, 0b0}},
    {'.', 1, {0b0, 0b0, 0b0, 0b0, 0b0, 0b0, 0b1}},
    {',', 1, {0b0, 0b0, 0b0, 0b0, 0b0, 0b1, 0b1}},
    {'\'', 1, {0b1, 0b1, 0b0, 0b0, 0b0, 0b0, 0b0}},
    {'!', 1, {0b1, 0b1, 0b1, 0b1, 0b1, 0b0, 0b1}},
    {'?', 5, {0b01110, 0b10001, 0b00001, 0b00010, 0b00100, 0b00000, 0b00100}},
    {'-', 3, {0b000, 0b000, 0b000, 0b111, 0b000, 0b000, 0b000}},
    {'+', 3, {0b000, 0b010, 0b010, 0b111, 0b010, 0b010, 0b000}},
    {'/', 3, {0b001, 0b001, 0b010, 0b010, 0b010, 0b100, 0b100}},
    {' ', 2, {0b0, 0b0, 0b0, 0b0, 0b0, 0b0, 0b0}},
};

const DotGlyph *dotGlyph(char c) {
  for (const DotGlyph &g : dotGlyphs)
    if (g.c == c) return &g;
  if (c >= 'a' && c <= 'z') return dotGlyph(c - 32); // no dedicated lowercase -> caps
  return nullptr;
}

// Advance from one glyph origin to the next (glyph width + one grid gap).
int dotCharAdv(char c, int pitch, int r) {
  const DotGlyph *g = dotGlyph(c);
  int w = g ? g->w : 3; // unknown chars advance like a 3-col blank
  return (w - 1) * pitch + 2 * r + 1 + pitch;
}

int dotTextWidth(const String &s, int pitch, int r) {
  if (s.length() == 0) return 0;
  int w = 0;
  for (unsigned int i = 0; i < s.length(); i++) w += dotCharAdv(s[i], pitch, r);
  return w - pitch; // no gap after the last glyph
}

int dotTextHeight(int pitch, int r) { return 6 * pitch + 2 * r + 1; }

// One glyph, (x, y) = top-left edge. r = dot radius (0 = single pixel).
void drawDotChar(char c, int x, int y, int pitch, int r, uint16_t color) {
  const DotGlyph *g = dotGlyph(c);
  if (!g) return;
  for (int ry = 0; ry < 7; ry++)
    for (int cx = 0; cx < g->w; cx++)
      if (g->rows[ry] & (1 << (g->w - 1 - cx))) {
        if (r <= 0) tft.drawPixel(x + r + cx * pitch, y + r + ry * pitch, color);
        else tft.fillCircle(x + r + cx * pitch, y + r + ry * pitch, r, color);
      }
}

void drawDotText(const String &s, int x, int y, int pitch, int r, uint16_t color) {
  for (unsigned int i = 0; i < s.length(); i++) {
    drawDotChar(s[i], x, y, pitch, r, color);
    x += dotCharAdv(s[i], pitch, r);
  }
}

void drawDotTextC(const String &s, int cx, int y, int pitch, int r, uint16_t color) {
  drawDotText(s, cx - dotTextWidth(s, pitch, r) / 2, y, pitch, r, color);
}

void drawDotTextR(const String &s, int xRight, int y, int pitch, int r, uint16_t color) {
  drawDotText(s, xRight - dotTextWidth(s, pitch, r), y, pitch, r, color);
}

String dotFitText(String s, int maxPx, int pitch, int r) {
  if (dotTextWidth(s, pitch, r) <= maxPx) return s;
  while (s.length() > 0 && dotTextWidth(s + "..", pitch, r) > maxPx) s.remove(s.length() - 1);
  return s + "..";
}

// Square-dot variant on the same 5x7 glyphs: d x d filled squares. With
// d == pitch the strokes fuse solid - bold mini caps to pair with the dotted
// numerals (Nothing does the same: dotted digits, solid small labels).
int sqCharAdv(char c, int pitch, int d) {
  const DotGlyph *g = dotGlyph(c);
  int w = g ? g->w : 3;
  return (w - 1) * pitch + d + pitch;
}

int sqTextWidth(const String &s, int pitch, int d) {
  if (s.length() == 0) return 0;
  int w = 0;
  for (unsigned int i = 0; i < s.length(); i++) w += sqCharAdv(s[i], pitch, d);
  return w - pitch;
}

void drawSqText(const String &s, int x, int y, int pitch, int d, uint16_t color) {
  for (unsigned int i = 0; i < s.length(); i++) {
    const DotGlyph *g = dotGlyph(s[i]);
    if (g)
      for (int ry = 0; ry < 7; ry++)
        for (int cx = 0; cx < g->w; cx++)
          if (g->rows[ry] & (1 << (g->w - 1 - cx)))
            tft.fillRect(x + cx * pitch, y + ry * pitch, d, d, color);
    x += sqCharAdv(s[i], pitch, d);
  }
}

void drawSqTextC(const String &s, int cx, int y, int pitch, int d, uint16_t color) {
  drawSqText(s, cx - sqTextWidth(s, pitch, d) / 2, y, pitch, d, color);
}

// Tiny-bold 3x5 caps (2x2 square dots): denser than the 5x7 face at the
// same height, used where a label must stay narrow but readable.
struct TinyGlyph {
  char c;
  uint8_t rows[5];
};

const TinyGlyph tinyGlyphs[] = {
    {'5', {0b111, 0b100, 0b110, 0b001, 0b110}},
    {'H', {0b101, 0b101, 0b111, 0b101, 0b101}},
    {'W', {0b101, 0b101, 0b101, 0b111, 0b101}},
    {'K', {0b101, 0b101, 0b110, 0b101, 0b101}},
    {'R', {0b110, 0b101, 0b110, 0b101, 0b101}},
    {'E', {0b111, 0b100, 0b110, 0b100, 0b111}},
    {'S', {0b011, 0b100, 0b010, 0b001, 0b110}},
    {'T', {0b111, 0b010, 0b010, 0b010, 0b010}},
};

void drawTinyBoldText(const String &s, int cx, int y, uint16_t color) {
  const int P = 2, D = 2;                                  // grid pitch / square dot size
  int x = cx - ((int)s.length() * (2 * P + D) + ((int)s.length() - 1) * 2) / 2;
  for (unsigned int i = 0; i < s.length(); i++) {
    for (const TinyGlyph &g : tinyGlyphs)
      if (g.c == s[i]) {
        for (int ry = 0; ry < 5; ry++)
          for (int gx = 0; gx < 3; gx++)
            if (g.rows[ry] & (0b100 >> gx)) tft.fillRect(x + gx * P, y + ry * P, D, D, color);
        break;
      }
    x += 2 * P + D + 2;
  }
}

bool currentHasShortWindow() {
  return currentApp == APP_CLAUDE ||
      hasShortQuotaWindow(codexStatus.primaryPct, codexStatus.primaryWindowMin);
}

void drawQuotaText(float hourPct, float weekPct, bool force) {
  // Use the same window selection as the reset labels, including while quota
  // data is unknown. A weekly-only account never gets a placeholder 5h column.
  bool single = !currentHasShortWindow();
  static int8_t lastSingle = -1;
  if ((int8_t)single != lastSingle) {
    lastSingle = (int8_t)single;
    force = true;
    tft.fillRect(0, QUOTA_LABEL_Y, 240, QUOTA_VALUE_Y + 22 - QUOTA_LABEL_Y, TFT_BLACK);
  }
  if (single) {
    if (force) drawSqTextC("Wk", 120, QUOTA_LABEL_Y, 2, 2, TFT_LIGHTGREY);
    String v = pctText(weekPct);
    if (force || v != lastQuotaWk) {
      lastQuotaWk = v;
      lastQuota5h = "";
      tft.fillRect(120 - 50, QUOTA_VALUE_Y, 100, 22, TFT_BLACK);
      drawDotTextC(v, 120, QUOTA_VALUE_Y, 3, 1, TFT_WHITE);
    }
    return;
  }
  if (force) {
    drawSqTextC("5h", QUOTA_COL1_X, QUOTA_LABEL_Y, 2, 2, TFT_LIGHTGREY);
    drawSqTextC("Wk", QUOTA_COL2_X, QUOTA_LABEL_Y, 2, 2, TFT_LIGHTGREY);
  }
  String v1 = pctText(hourPct), v2 = pctText(weekPct);
  if (force || v1 != lastQuota5h) {
    lastQuota5h = v1;
    tft.fillRect(QUOTA_COL1_X - 50, QUOTA_VALUE_Y, 100, 22, TFT_BLACK);
    drawDotTextC(v1, QUOTA_COL1_X, QUOTA_VALUE_Y, 3, 1, TFT_WHITE);
  }
  if (force || v2 != lastQuotaWk) {
    lastQuotaWk = v2;
    tft.fillRect(QUOTA_COL2_X - 50, QUOTA_VALUE_Y, 100, 22, TFT_BLACK);
    drawDotTextC(v2, QUOTA_COL2_X, QUOTA_VALUE_Y, 3, 1, TFT_WHITE);
  }
}

// ---------- quota-exhausted countdown ----------
// When the current app's 5h or weekly window is used up, the pet is replaced
// by a countdown to that window's reset (bridge sends minutes-until-reset).
// A spent weekly window blocks usage even after the 5h one resets, so the
// weekly countdown takes priority when both are exhausted.

enum CdType { CD_NONE, CD_5H, CD_WEEK };

float currentHourPct() {
  return currentApp == APP_CLAUDE ? claudeStatus.fiveHourPct
                                : (currentHasShortWindow() ? codexStatus.primaryPct : -1);
}

int currentHourResetMin() {
  return currentApp == APP_CLAUDE ? claudeStatus.fiveHourResetMin
                                : (currentHasShortWindow() ? codexStatus.primaryResetMin : -1);
}

float currentWeekPct() {
  if (currentApp == APP_CLAUDE) return claudeStatus.sevenDayPct;
  return codexStatus.weeklyPct >= 0 ? codexStatus.weeklyPct
                                  : (codexStatus.primaryWindowMin >= 1440 ? codexStatus.primaryPct : -1);
}

int currentWeekResetMin() {
  if (currentApp == APP_CLAUDE) return claudeStatus.sevenDayResetMin;
  return codexStatus.weeklyPct >= 0 ? codexStatus.weeklyResetMin
                                  : (codexStatus.primaryWindowMin >= 1440 ? codexStatus.primaryResetMin : -1);
}

time_t currentHourResetAt() {
  return currentApp == APP_CLAUDE ? claudeStatus.fiveHourResetAt
      : (currentHasShortWindow() ? codexStatus.primaryResetAt : 0);
}

time_t currentWeekResetAt() {
  if (currentApp == APP_CLAUDE) return claudeStatus.sevenDayResetAt;
  return codexStatus.weeklyPct >= 0 ? codexStatus.weeklyResetAt
      : (codexStatus.primaryWindowMin >= 1440 ? codexStatus.primaryResetAt : 0);
}

CdType desiredCountdown() {
  if (currentWeekPct() >= 99.9f && currentWeekResetMin() >= 0) return CD_WEEK;
  if (currentHourPct() >= 99.9f && currentHourResetMin() >= 0) return CD_5H;
  return CD_NONE;
}

CdType showingCd = CD_NONE; // what's on screen now (vs desiredCountdown())
String lastCountdown;

// The bridge only reports whole minutes, so the seconds tick locally against
// a deadline anchored at millis(). Re-anchor only when the bridge disagrees
// by more than ~a minute (new window, big clock drift), otherwise a poll
// landing mid-minute would make the seconds jump around.
unsigned long cdDeadlineMs = 0; // 0 = not anchored
ActiveApp cdApp = APP_CLAUDE;   // which app/window the anchor belongs to
CdType cdAnchorType = CD_NONE;

void syncCountdownDeadline() {
  int m = showingCd == CD_WEEK ? currentWeekResetMin() : currentHourResetMin();
  if (m < 0) {
    cdDeadlineMs = 0;
    return;
  }
  long bridgeSec = (long)m * 60 + 30; // bridge floors to minutes: assume mid-minute
  long ourSec = (long)(cdDeadlineMs - millis()) / 1000;
  if (cdDeadlineMs == 0 || cdApp != currentApp || cdAnchorType != showingCd || ourSec < 0 ||
      labs(ourSec - bridgeSec) > 90) {
    cdDeadlineMs = millis() + (unsigned long)bridgeSec * 1000UL;
    cdApp = currentApp;
    cdAnchorType = showingCd;
  }
}

void drawCountdown(bool force) {
  if (resetTimeDateTime) {
    int minutes = showingCd == CD_WEEK ? currentWeekResetMin() : currentHourResetMin();
    time_t at = showingCd == CD_WEEK ? currentWeekResetAt() : currentHourResetAt();
    String date = resetDateText(minutes, "%m/%d", at), clock = resetDateText(minutes, "%H:%M", at);
    String value = date + " " + clock;
    if (!force && value == lastCountdown) return;
    tft.fillRect(SCREEN_CX - 99, 66, 198, 84, TFT_BLACK);
    drawDotTextC(showingCd == CD_WEEK ? "Wk RESET AT" : "5h RESET AT", SCREEN_CX, 72, 2, 0, TFT_LIGHTGREY);
    drawDotTextC(date, SCREEN_CX, 93, 3, 1, TFT_ORANGE);
    drawDotTextC(clock, SCREEN_CX, 120, 4, 1, TFT_ORANGE);
    lastCountdown = value;
    return;
  }
  long remain = cdDeadlineMs ? (long)(cdDeadlineMs - millis()) / 1000
                             : (long)(showingCd == CD_WEEK ? currentWeekResetMin() : currentHourResetMin()) * 60;
  if (remain < 0) remain = 0;
  char buf[16];
  long hours = remain / 3600;
  if (hours >= 100) // weekly can be up to 168h: h:mm:ss wouldn't fit the ring
    snprintf(buf, sizeof(buf), "%ld:%02ld", hours, (remain % 3600) / 60);
  else
    snprintf(buf, sizeof(buf), "%ld:%02ld:%02ld", hours, (remain % 3600) / 60, remain % 60);
  String t(buf);
  if (!force && t == lastCountdown) return;
  // A length change ("100:00" -> "99:59:59") shifts every glyph cell, so the
  // whole region must clear; otherwise same-length digits line up 1:1.
  if (t.length() != lastCountdown.length()) force = true;
  const int P = 6, R = 2, VAL_Y = 100; // countdown dot metrics
  int x = SCREEN_CX - dotTextWidth(t, P, R) / 2;
  if (force) {
    tft.fillRect(SCREEN_CX - 99, 66, 198, 84, TFT_BLACK);
    drawDotTextC(showingCd == CD_WEEK ? "Wk RESET IN" : "5h RESET IN", SCREEN_CX, 72, 2, 0,
                 TFT_LIGHTGREY);
    drawDotText(t, x, VAL_Y, P, R, TFT_ORANGE);
  } else {
    // Same length = identical cell layout: repaint only the digits that
    // changed, so the once-a-second tick never flashes the whole row.
    for (unsigned int i = 0; i < t.length(); i++) {
      int adv = dotCharAdv(t[i], P, R);
      if (t[i] != lastCountdown[i]) {
        tft.fillRect(x, VAL_Y, adv - P, dotTextHeight(P, R), TFT_BLACK);
        drawDotChar(t[i], x, VAL_Y, P, R, TFT_ORANGE);
      }
      x += adv;
    }
  }
  lastCountdown = t;
}

// App logo in the top-left corner (inside the quota ring) so a glance tells
// which app the screen is currently showing. Drawn row-by-row from PROGMEM
// through rowBuf, same as the sprite path. (A dotted-logo experiment got
// reverted: at 40px the sampled dots were unrecognizable.)
const int LOGO_X = 14, LOGO_Y = 18;

void drawAppLogo() {
  const uint16_t *logo = (currentApp == APP_CLAUDE) ? claude_logo_0 : codex_logo_0;
  int w = (currentApp == APP_CLAUDE) ? CLAUDE_LOGO_W : CODEX_LOGO_W;
  int h = (currentApp == APP_CLAUDE) ? CLAUDE_LOGO_H : CODEX_LOGO_H;
  for (int r = 0; r < h; r++) {
    memcpy_P(rowBuf, logo + (size_t)r * w, (size_t)w * 2);
    tft.pushImage(LOGO_X, LOGO_Y + r, w, 1, rowBuf);
  }
}

// Two reset readouts above the sprite (starts at y=60), inside the ring.
const int RESET_HOUR_CX = 116, RESET_CX = 194, RESET_LABEL_Y = 18, RESET_VALUE_Y = 33;
String lastResetDays;

String resetDaysText(int min) {
  if (min < 0) return "";
  if (min < 1440) return String((min + 59) / 60) + "h";
  return String((min + 1439) / 1440) + "d";
}

void drawResetDays(bool force) {
  int hour = currentHourResetMin(), week = currentWeekResetMin();
  String h = resetTimeDateTime ? resetDateText(hour, "%m/%d %H:%M", currentHourResetAt())
                              : (hour < 0 ? String("-") : hour >= 1440 ? resetDaysText(hour)
                                 : String(hour / 60) + "h" + String(hour % 60) + "m");
  String w = resetTimeDateTime ? resetDateText(week, "%m/%d %H:%M", currentWeekResetAt()) : resetDaysText(week);
  bool shortWindow = currentHasShortWindow();
  String t = String(shortWindow ? "two|" : "one|") + h + "|" + w;
  if (!force && t == lastResetDays) return;
  lastResetDays = t;
  tft.fillRect(80, RESET_LABEL_Y, 146, 42, TFT_BLACK);
  for (int i = 0; i < 2; ++i) {
    if (i == 0 && !shortWindow) continue;
    int cx = i == 0 ? RESET_HOUR_CX : RESET_CX;
    int minutes = i == 0 ? hour : week;
    time_t at = i == 0 ? currentHourResetAt() : currentWeekResetAt();
    drawTinyBoldText(i == 0 ? "5H RESET" : "WK RESET", cx, RESET_LABEL_Y, TFT_LIGHTGREY);
    if (resetTimeDateTime) {
      drawDotTextC(resetDateText(minutes, "%m/%d", at), cx, 30, 2, 0, TFT_WHITE);
      drawDotTextC(resetDateText(minutes, "%H:%M", at), cx, 46, 2, 0, TFT_WHITE);
    } else {
      String value = i == 0 ? h : (w.length() ? w : String("-"));
      int pitch = dotTextWidth(value, 3, 1) <= 64 ? 3 : 2;
      drawDotTextC(value, cx, RESET_VALUE_Y, pitch, pitch == 3 ? 1 : 0, TFT_WHITE);
    }
  }
}

// Codex's ring percentage: the 5h window when it exists, otherwise the
// weekly one (Codex removed the 5h limit in 2026-07).
float codexRingPct() {
  if (codexStatus.primaryPct >= 0) return codexStatus.primaryPct;
  return max(codexStatus.weeklyPct, 0.0f);
}

// ---------- dual quota page (MODE_DUAL) ----------
// An alternative to the pet page, for people who want to watch both budgets at
// once: Claude on top, Codex below, no pet and no ring. Opt-in - AUTO/claude/
// codex are untouched. Each app gets a title line (logo + name + status dot)
// and one full-width card per quota window: percentage, bar, reset time.
//
// 240x240 fits four numbers and two logos before it turns to soup, which is why
// the pet has no room here and why the layout is built from measured widths
// rather than eyeballed:
//   32px "100%" = 90px, 13px "10h 30m" = 55px, 13px "WK" = 23px
// A first attempt put the logo in its own left column and squeezed the data
// into the remaining 156px; the number and the reset time could not both fit.

const uint16_t C_WHITE = 0xFFDE;  // #fffbf7
const uint16_t C_GREY = 0xB574;   // #b5aea5
const uint16_t C_TRACK = 0x2945;  // #292829 bar track + divider
const uint16_t C_ORANGE = 0xDBAA; // #de7552 Claude
const uint16_t C_BLUE = 0x6BBF;   // #6b74f8 Codex
const uint16_t C_TEAL = 0x4E14;   // #4fc3a1 Gemini (Antigravity)
const uint16_t C_GREEN = 0x7C6B;  // #7b8e5a "working" dot
const uint16_t C_CARD = 0x18E3;   // #181c18 card fill

// Claude gets two cards (5h + weekly). Codex gets one: the bridge still calls
// its window "primary" and its own comments still say "5h", but the API now
// reports primary_window = 10080 minutes (7 days) and leaves the secondary
// window empty - OpenAI dropped the 5-hour limit. The freed row goes into type
// size rather than a card showing "-".
const int CARD_X = 8, CARD_W = 224, CARD_H = 52, CARD_R = 8; // cards span 8..232
const int K_LAB_X = 18;   // label, inside the card
const int K_NUM_X = 48;   // big number: 48..138 worst case
const int K_TIME_R = 222; // reset time right-aligned: 167..222 worst case
const int K_BAR_X = 18, K_BAR_W = 204, K_BAR_H = 6;

// Y offsets inside a card. The label sits centred against the number's ink, not
// its box - the 32px box is 31px tall but the digits only fill the top 24.
const int K_NUM_Y = 4, K_LAB_Y = 10, K_BAR_Y = 40;

// Title line: 24x24 logo, name, and the status dot pinned right.
const int T_LOGO_X = 10, T_NAME_X = 40, T_DOT_X = 222;
const int T_NAME_Y = 5, T_DOT_Y = 12; // relative to the title line's Y

// Vertical stack, pulled up: on my case the bezel clips the last few rows of
// the panel, so the bottom card ends at 223 (17px clear) and the top starts at 3.
// TITLE1_Y must stay >= ALERT_W: the alert border owns the outermost 3px and
// clears itself to black, which would eat the logo's top row if they overlapped.
const int TITLE1_Y = 3, CARD1_Y = 29, CARD2_Y = 85;
const int DIV_Y = 141;
const int TITLE2_Y = 145, CARD3_Y = 171;

// "45m" / "2h 19m" / "2d 15h", or "-" when the bridge has no value
String resetText(int minutes, time_t at = 0) {
  if (resetTimeDateTime) return resetDateText(minutes, "%m/%d\n%H:%M", at);
  if (minutes < 0) return "-";
  if (minutes < 60) return String(minutes) + "m";
  if (minutes < 1440) return String(minutes / 60) + "h " + String(minutes % 60) + "m";
  return String(minutes / 1440) + "d " + String((minutes % 1440) / 60) + "h";
}

void drawBar(int cardY, float pct, uint16_t color) {
  int y = cardY + K_BAR_Y;
  tft.fillRoundRect(K_BAR_X, y, K_BAR_W, K_BAR_H, K_BAR_H / 2, C_TRACK);
  if (pct <= 0) return;
  if (pct > 100) pct = 100;
  int fw = (int)(K_BAR_W * pct / 100.0 + 0.5);
  if (fw < K_BAR_H) fw = K_BAR_H; // a 1% fill still reads as a dot, not an empty track
  tft.fillRoundRect(K_BAR_X, y, fw, K_BAR_H, K_BAR_H / 2, color);
}

void drawLogoAt(const uint16_t *logo, int w, int h, int x, int y) {
  for (int r = 0; r < h; r++) {
    memcpy_P(rowBuf, logo + (size_t)r * w, (size_t)w * 2);
    tft.pushImage(x, y + r, w, 1, rowBuf);
  }
}

// What is already on screen - a 5s poll that changes nothing must repaint
// nothing (repainting is what makes a TFT flicker). Codex only uses n1/t1: its
// second window no longer exists.
struct HalfCache {
  String n1, t1, n2, t2;
  bool working = false;
};
HalfCache cacheClaude, cacheCodex;

bool appWorking(bool isClaude) {
  return isClaude ? claudeStatus.status == "working" : codexStatus.status == "working";
}

// Title line: logo (painted once), app name, status dot pinned to the right.
// Green dot = working. Caller must have loadFont(Inter13) first.
void drawTitle(int y, bool isClaude, HalfCache &c, bool force) {
  if (force) {
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(C_WHITE, TFT_BLACK);
    tft.drawString(isClaude ? "Claude" : "Codex", T_NAME_X, y + T_NAME_Y);
  }
  bool w = appWorking(isClaude);
  if (!force && w == c.working) return;
  c.working = w;
  tft.fillCircle(T_DOT_X, y + T_DOT_Y, 4, w ? C_GREEN : C_TRACK);
}

// Label (static) + reset time, right-aligned on the number's line. Both sit on
// the card fill, so the clear box is card-coloured, not black.
// Caller must have loadFont(Inter13) first.
void drawCardSmall(int cardY, const char *label, const String &time, String &cache, bool force) {
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_GREY, C_CARD);
  if (force) tft.drawString(label, K_LAB_X, cardY + K_LAB_Y);
  if (force || time != cache) {
    cache = time;
    tft.fillRect(K_TIME_R - 58, cardY + 4, 58, 32, C_CARD);
    tft.setTextDatum(TR_DATUM);
    int split = time.indexOf('\n');
    if (split >= 0) {
      tft.drawString(time.substring(0, split), K_TIME_R, cardY + 4);
      tft.drawString(time.substring(split + 1), K_TIME_R, cardY + 20);
    } else tft.drawString(time, K_TIME_R, cardY + K_LAB_Y);
    tft.setTextDatum(TL_DATUM);
  }
}

// The big percentage. Clear box x 48..142 - the label is left of it and the
// reset time starts at 167 at the earliest, so it can eat neither.
// Caller must have loadFont(Inter32) first.
void drawCardBig(int cardY, const String &pct, String &cache, bool force) {
  if (!force && pct == cache) return;
  cache = pct;
  tft.fillRect(K_NUM_X, cardY + K_NUM_Y, 94, 34, C_CARD);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_WHITE, C_CARD);
  tft.drawString(pct, K_NUM_X, cardY + K_NUM_Y);
}

// Fonts are loaded once per layer, not per string: TFT_eSPI can only hold one
// smooth font at a time, and each load mallocs seven small glyph-table arrays
// (~800 bytes total for our 67 glyphs; the bitmaps themselves stay in PROGMEM).
// Cheap, but not free, so a poll that changed nothing returns before touching
// any of it - and most polls change nothing, since the numbers only move when a
// quota or a reset minute does.
void drawDualQuota(bool force) {
  String n5 = pctText(claudeStatus.fiveHourPct);
  String nw = pctText(claudeStatus.sevenDayPct);
  String nx = pctText(codexStatus.primaryPct);
  String t5 = resetText(claudeStatus.fiveHourResetMin, claudeStatus.fiveHourResetAt);
  String tw = resetText(claudeStatus.sevenDayResetMin, claudeStatus.sevenDayResetAt);
  String tx = resetText(codexStatus.primaryResetMin, codexStatus.primaryResetAt);
  bool wc = appWorking(true), wx = appWorking(false);

  if (!force && n5 == cacheClaude.n1 && nw == cacheClaude.n2 && nx == cacheCodex.n1 &&
      t5 == cacheClaude.t1 && tw == cacheClaude.t2 && tx == cacheCodex.t1 &&
      wc == cacheClaude.working && wx == cacheCodex.working) {
    return; // nothing on this page changed
  }

  if (force) {
    tft.fillScreen(TFT_BLACK);
    drawLogoAt(claude_logo24_0, CLAUDE_LOGO24_W, CLAUDE_LOGO24_H, T_LOGO_X, TITLE1_Y);
    drawLogoAt(codex_logo24_0, CODEX_LOGO24_W, CODEX_LOGO24_H, T_LOGO_X, TITLE2_Y);
    tft.fillRoundRect(CARD_X, CARD1_Y, CARD_W, CARD_H, CARD_R, C_CARD);
    tft.fillRoundRect(CARD_X, CARD2_Y, CARD_W, CARD_H, CARD_R, C_CARD);
    tft.fillRoundRect(CARD_X, CARD3_Y, CARD_W, CARD_H, CARD_R, C_CARD);
    tft.drawFastHLine(CARD_X, DIV_Y, CARD_W, C_TRACK);
    cacheClaude = HalfCache();
    cacheCodex = HalfCache();
  }

  tft.loadFont(Inter13);
  drawTitle(TITLE1_Y, true, cacheClaude, force);
  drawTitle(TITLE2_Y, false, cacheCodex, force);
  drawCardSmall(CARD1_Y, "5H", t5, cacheClaude.t1, force);
  drawCardSmall(CARD2_Y, "WK", tw, cacheClaude.t2, force);
  drawCardSmall(CARD3_Y, "WK", tx, cacheCodex.t1, force);
  tft.unloadFont();

  tft.loadFont(Inter32);
  drawCardBig(CARD1_Y, n5, cacheClaude.n1, force);
  drawCardBig(CARD2_Y, nw, cacheClaude.n2, force);
  drawCardBig(CARD3_Y, nx, cacheCodex.n1, force);
  tft.unloadFont();

  float c5 = claudeStatus.fiveHourPct, cw = claudeStatus.sevenDayPct, xw = codexStatus.primaryPct;
  drawBar(CARD1_Y, c5 < 0 ? 0 : c5, C_ORANGE);
  drawBar(CARD2_Y, cw < 0 ? 0 : cw, C_ORANGE);
  drawBar(CARD3_Y, xw < 0 ? 0 : xw, C_BLUE);
}

// ---------- enabled summary quota page (MODE_SUMMARY) ----------
// Minimal pure-black typographic ledger (Option 2): shows only enabled
// providers (1..3) with no duplicate windows.
struct SummaryItem {
  const char *name;
  uint16_t color;
  bool hasShort;
  float shortPct;
  String shortReset;
  bool hasWeek;
  float weekPct;
  String weekReset;
};

String lastSummarySig = "";

String compactResetText(int minutes, time_t at) {
  if (resetTimeDateTime) return resetDateText(minutes, "%m/%d %H:%M", at);
  if (minutes < 0) return "-";
  if (minutes < 60) return String(minutes) + "m";
  if (minutes < 1440) {
    char b[16];
    snprintf(b, sizeof(b), "%dh%02dm", minutes / 60, minutes % 60);
    return String(b);
  }
  char b[16];
  snprintf(b, sizeof(b), "%dd%02dh", minutes / 1440, (minutes % 1440) / 60);
  return String(b);
}

void drawThinBar(int x, int y, int w, int h, float pct, uint16_t color) {
  tft.fillRect(x, y, w, h, C_TRACK);
  if (pct <= 0) return;
  if (pct > 100) pct = 100;
  int fw = (int)(w * pct / 100.0f + 0.5f);
  if (fw < 2) fw = 2;
  tft.fillRect(x, y, fw, h, color);
}

int collectSummaryItems(SummaryItem out[3]) {
  int n = 0;
  if (codexStatus.enabled) {
    bool has5h = hasShortQuotaWindow(codexStatus.primaryPct, codexStatus.primaryWindowMin);
    float wkPct = codexStatus.weeklyPct >= 0 ? codexStatus.weeklyPct
                  : (codexStatus.primaryWindowMin >= 1440 ? codexStatus.primaryPct : -1.0f);
    int wkMin = codexStatus.weeklyPct >= 0 ? codexStatus.weeklyResetMin
                : (codexStatus.primaryWindowMin >= 1440 ? codexStatus.primaryResetMin : -1);
    time_t wkAt = codexStatus.weeklyPct >= 0 ? codexStatus.weeklyResetAt
                  : (codexStatus.primaryWindowMin >= 1440 ? codexStatus.primaryResetAt : 0);
    out[n++] = {"Codex", C_BLUE, has5h, codexStatus.primaryPct,
                compactResetText(codexStatus.primaryResetMin, codexStatus.primaryResetAt),
                wkPct >= 0, wkPct, compactResetText(wkMin, wkAt)};
  }
  if (claudeStatus.enabled) {
    out[n++] = {"Claude", C_ORANGE, claudeStatus.fiveHourPct >= 0, claudeStatus.fiveHourPct,
                compactResetText(claudeStatus.fiveHourResetMin, claudeStatus.fiveHourResetAt),
                claudeStatus.sevenDayPct >= 0, claudeStatus.sevenDayPct,
                compactResetText(claudeStatus.sevenDayResetMin, claudeStatus.sevenDayResetAt)};
  }
  if (antigravityStatus.enabled) {
    bool has5h = hasShortQuotaWindow(antigravityStatus.primaryPct, antigravityStatus.primaryWindowMin);
    float wkPct = antigravityStatus.weeklyPct >= 0 ? antigravityStatus.weeklyPct
                  : (antigravityStatus.primaryWindowMin >= 1440 ? antigravityStatus.primaryPct : -1.0f);
    int wkMin = antigravityStatus.weeklyPct >= 0 ? antigravityStatus.weeklyResetMin
                : (antigravityStatus.primaryWindowMin >= 1440 ? antigravityStatus.primaryResetMin : -1);
    time_t wkAt = antigravityStatus.weeklyPct >= 0 ? antigravityStatus.weeklyResetAt
                  : (antigravityStatus.primaryWindowMin >= 1440 ? antigravityStatus.primaryResetAt : 0);
    out[n++] = {"Gemini", C_TEAL, has5h, antigravityStatus.primaryPct,
                compactResetText(antigravityStatus.primaryResetMin, antigravityStatus.primaryResetAt),
                wkPct >= 0, wkPct, compactResetText(wkMin, wkAt)};
  }
  return n;
}

void drawSummaryQuota(bool force) {
  SummaryItem items[3];
  int count = collectSummaryItems(items);
  String sig = String(count) + "|" + (bridgeStale() ? "S" : "O") + "|";
  for (int i = 0; i < count; i++) {
    sig += items[i].name;
    sig += items[i].hasShort ? pctText(items[i].shortPct) + items[i].shortReset : "-";
    sig += items[i].hasWeek ? pctText(items[i].weekPct) + items[i].weekReset : "-";
    sig += ";";
  }
  if (!force && sig == lastSummarySig) return;
  lastSummarySig = sig;

  tft.fillScreen(TFT_BLACK);
  tft.fillCircle(14, 13, 4, bridgeStale() ? TFT_RED : C_GREEN);
  tft.loadFont(Inter13);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_GREY, TFT_BLACK);
  tft.drawString("SUMMARY", 24, 6);

  if (count == 0) {
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(C_GREY, TFT_BLACK);
    tft.drawString("No enabled quota", 120, 112);
    tft.drawString("Enable in Web UI", 120, 134);
    tft.unloadFont();
    return;
  }

  if (count == 1) {
    const SummaryItem &it = items[0];
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(it.color, TFT_BLACK);
    tft.drawString(it.name, 12, 28);
    if (it.hasShort && it.hasWeek) {
      tft.setTextColor(C_GREY, TFT_BLACK);
      tft.drawString("5H", 12, 48);
      tft.setTextColor(it.color, TFT_BLACK);
      tft.drawString(it.shortReset, 12, 100);
      drawThinBar(12, 120, 216, 4, it.shortPct, it.color);
      tft.drawFastHLine(12, 132, 216, C_TRACK);
      tft.setTextColor(C_GREY, TFT_BLACK);
      tft.drawString("WK", 12, 140);
      tft.setTextColor(it.color, TFT_BLACK);
      tft.drawString(it.weekReset, 12, 192);
      drawThinBar(12, 212, 216, 4, it.weekPct, it.color);
      tft.unloadFont();
      tft.loadFont(Inter32);
      tft.setTextDatum(TL_DATUM);
      tft.setTextColor(C_WHITE, TFT_BLACK);
      tft.drawString(pctText(it.shortPct), 12, 64);
      tft.drawString(pctText(it.weekPct), 12, 156);
      tft.unloadFont();
    } else {
      bool useShort = it.hasShort;
      float pct = useShort ? it.shortPct : it.weekPct;
      String rst = useShort ? it.shortReset : it.weekReset;
      tft.setTextColor(C_GREY, TFT_BLACK);
      tft.drawString(useShort ? "5H" : "WK", 12, 74);
      tft.setTextColor(it.color, TFT_BLACK);
      tft.drawString(rst, 12, 132);
      drawThinBar(12, 154, 216, 5, pct, it.color);
      tft.unloadFont();
      tft.loadFont(Inter32);
      tft.setTextDatum(TL_DATUM);
      tft.setTextColor(C_WHITE, TFT_BLACK);
      tft.drawString(pctText(pct), 12, 94);
      tft.unloadFont();
    }
    return;
  }

  if (count == 2) {
    const int ys[2] = {28, 132};
    tft.drawFastHLine(10, 125, 220, C_TRACK);
    for (int i = 0; i < 2; i++) {
      const SummaryItem &it = items[i];
      int y = ys[i];
      tft.setTextDatum(TL_DATUM);
      tft.setTextColor(it.color, TFT_BLACK);
      tft.drawString(it.name, 12, y);
      if (it.hasShort && it.hasWeek) {
        tft.setTextColor(C_GREY, TFT_BLACK);
        tft.drawString("5H", 12, y + 18);
        tft.drawString("WK", 124, y + 18);
        tft.setTextColor(it.color, TFT_BLACK);
        tft.drawString(it.shortReset, 12, y + 70);
        tft.drawString(it.weekReset, 124, y + 70);
        drawThinBar(12, y + 88, 102, 3, it.shortPct, it.color);
        drawThinBar(124, y + 88, 102, 3, it.weekPct, it.color);
      } else {
        bool useShort = it.hasShort;
        float pct = useShort ? it.shortPct : it.weekPct;
        String rst = useShort ? it.shortReset : it.weekReset;
        tft.setTextColor(C_GREY, TFT_BLACK);
        tft.drawString(useShort ? "5H" : "WK", 12, y + 18);
        tft.setTextColor(it.color, TFT_BLACK);
        tft.drawString(rst, 12, y + 70);
        drawThinBar(12, y + 88, 214, 3, pct, it.color);
      }
    }
    tft.unloadFont();
    tft.loadFont(Inter32);
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(C_WHITE, TFT_BLACK);
    for (int i = 0; i < 2; i++) {
      const SummaryItem &it = items[i];
      int y = ys[i] + 34;
      if (it.hasShort && it.hasWeek) {
        tft.drawString(pctText(it.shortPct), 12, y);
        tft.drawString(pctText(it.weekPct), 124, y);
      } else {
        tft.drawString(pctText(it.hasShort ? it.shortPct : it.weekPct), 12, y);
      }
    }
    tft.unloadFont();
    return;
  }

  // count == 3: three compact rows separated by 1px hairline dividers
  const int ys[3] = {28, 96, 164};
  tft.drawFastHLine(10, 91, 220, C_TRACK);
  tft.drawFastHLine(10, 159, 220, C_TRACK);
  for (int i = 0; i < 3; i++) {
    const SummaryItem &it = items[i];
    int y = ys[i];
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(it.color, TFT_BLACK);
    tft.drawString(it.name, 10, y + 4);
    if (it.hasShort && it.hasWeek) {
      tft.setTextColor(C_GREY, TFT_BLACK);
      tft.drawString("5H", 74, y);
      tft.drawString("WK", 154, y);
      tft.setTextColor(it.color, TFT_BLACK);
      tft.drawString(it.shortReset, 74, y + 38);
      tft.drawString(it.weekReset, 154, y + 38);
      drawThinBar(74, y + 54, 72, 3, it.shortPct, it.color);
      drawThinBar(154, y + 54, 72, 3, it.weekPct, it.color);
    } else {
      bool useShort = it.hasShort;
      float pct = useShort ? it.shortPct : it.weekPct;
      String rst = useShort ? it.shortReset : it.weekReset;
      tft.setTextColor(C_GREY, TFT_BLACK);
      tft.drawString(useShort ? "5H" : "WK", 74, y);
      tft.setTextColor(it.color, TFT_BLACK);
      tft.setTextDatum(TR_DATUM);
      tft.drawString(rst, 226, y + 20);
      tft.setTextDatum(TL_DATUM);
      drawThinBar(74, y + 54, 152, 3, pct, it.color);
    }
  }
  tft.unloadFont();
  for (int i = 0; i < 3; i++) {
    const SummaryItem &it = items[i];
    int y = ys[i] + 16;
    if (it.hasShort && it.hasWeek) {
      drawDotText(pctText(it.shortPct).c_str(), 74, y, 3, 1, C_WHITE);
      drawDotText(pctText(it.weekPct).c_str(), 154, y, 3, 1, C_WHITE);
    } else {
      drawDotText(pctText(it.hasShort ? it.shortPct : it.weekPct).c_str(), 74, y, 3, 1, C_WHITE);
    }
  }
}

// Bridge unreachable, or someone is waiting on an approval prompt: flash the
// outermost 3px. It lives in the page's padding, so clearing it to black is
// enough - no need to repaint the cards underneath. (The pet page uses the
// quota ring itself for this; the dual page has no ring.)
const int ALERT_W = 3;
void drawAlertBorder(bool on) {
  uint16_t c = on ? TFT_RED : TFT_BLACK;
  tft.fillRect(0, 0, SCREEN_W, ALERT_W, c);
  tft.fillRect(0, SCREEN_H - ALERT_W, SCREEN_W, ALERT_W, c);
  tft.fillRect(0, 0, ALERT_W, SCREEN_H, c);
  tft.fillRect(SCREEN_W - ALERT_W, 0, ALERT_W, SCREEN_H, c);
}

bool anyNeedsInput() { return claudeStatus.needsInput || codexStatus.needsInput || antigravityStatus.needsInput; }

// ---------- pet page ----------

// Claude's ring percentage: real 5h OAuth quota from the bridge when known,
// otherwise fall back to elapsed session time as a rough stand-in.
float claudeRingPct() {
  if (claudeStatus.fiveHourPct >= 0) return claudeStatus.fiveHourPct;
  return claudeStatus.sessionWindowMin > 0
             ? (100.0 * claudeStatus.sessionMin / claudeStatus.sessionWindowMin)
             : 0;
}

// Redraws whichever app is currently active, full screen: quota ring +
// sprite (or the reset countdown while the 5h window is exhausted).
// Full clear + repaint - only for real transitions (app switch, mode return,
// sprite change); steady-state data updates go through refreshActiveApp().
void drawActiveApp() {
  tft.fillScreen(TFT_BLACK);
  ringLastPct = -1000; // screen was cleared: force the ring repaint
  showingCd = desiredCountdown();
  if (showingCd != CD_NONE) syncCountdownDeadline();
  else cdDeadlineMs = 0;
  if (currentApp == APP_CLAUDE) {
    drawSquareRing(claudeRingPct(), currentStatusColor());
    if (showingCd == CD_NONE) drawClaudeSprite(claudeFrame);
    drawQuotaText(claudeRingPct(), claudeStatus.sevenDayPct, true);
  } else {
    drawSquareRing(codexRingPct(), currentStatusColor());
    if (showingCd == CD_NONE) drawCodexSprite(codexFrame);
    drawQuotaText(currentHourPct(), currentWeekPct(), true);
  }
  if (showingCd != CD_NONE) drawCountdown(true);
  drawAppLogo();
  drawResetDays(true);
}

// In-place refresh after a bridge poll: ring repaint + only the text that
// actually changed. No fillScreen, so the 5s poll doesn't blank the screen.
void refreshActiveApp() {
  if (desiredCountdown() != showingCd) { // pet <-> countdown (or 5h <-> weekly) swap
    drawActiveApp();
    return;
  }
  if (currentApp == APP_CLAUDE) {
    drawSquareRing(claudeRingPct(), currentStatusColor());
    drawQuotaText(claudeRingPct(), claudeStatus.sevenDayPct, false);
  } else {
    drawSquareRing(codexRingPct(), currentStatusColor());
    drawQuotaText(currentHourPct(), currentWeekPct(), false);
  }
  drawResetDays(false);
  if (showingCd != CD_NONE) {
    syncCountdownDeadline();
    drawCountdown(false);
  }
}

// Redraws just the ring (cheap) - used for status color animation ticks
// between full redraws.
void redrawRingOnly() {
  if (currentApp == APP_CLAUDE) {
    drawSquareRing(claudeRingPct(), currentStatusColor());
  } else {
    drawSquareRing(codexRingPct(), currentStatusColor());
  }
}

// Who gets the screen:
//   - display mode pinned (Mac app) -> that app, always
//   - exactly one app working       -> that app, immediately
//   - both working                  -> alternate every SWITCH_BOTH_MS (2s)
//   - neither working               -> alternate slowly (SWITCH_IDLE_MS)
bool updateActiveApp() {
  ActiveApp desired = currentApp;

  if (displayMode == MODE_CLAUDE) {
    desired = APP_CLAUDE;
  } else if (displayMode == MODE_CODEX) {
    desired = APP_CODEX;
  } else if (claudeStatus.needsInput && !codexStatus.needsInput) {
    desired = APP_CLAUDE; // approval prompt wins the screen
  } else if (codexStatus.needsInput && !claudeStatus.needsInput) {
    desired = APP_CODEX;
  } else {
    bool claudeWorking = claudeStatus.status == "working";
    bool codexWorking = codexStatus.status == "working";
    if (claudeWorking && !codexWorking) {
      desired = APP_CLAUDE;
    } else if (codexWorking && !claudeWorking) {
      desired = APP_CODEX;
    } else {
      unsigned long interval = (claudeWorking && codexWorking) ? SWITCH_BOTH_MS : SWITCH_IDLE_MS;
      if (millis() - lastSwitchMs >= interval) {
        lastSwitchMs = millis();
        desired = (currentApp == APP_CLAUDE) ? APP_CODEX : APP_CLAUDE;
      }
    }
  }

  if (desired != currentApp) {
    currentApp = desired;
    lastSwitchMs = millis();
    return true;
  }
  return false;
}

// ---------- net speed screen ----------

String speedText(long bps) {
  char buf[16];
  if (bps >= 1000000) snprintf(buf, sizeof(buf), "%.1fM", bps / 1000000.0);
  else if (bps >= 1000) snprintf(buf, sizeof(buf), "%.0fK", bps / 1000.0);
  else snprintf(buf, sizeof(buf), "%ldB", bps);
  return String(buf);
}

void resetNetChart() {
  memset(netHistRx, 0, sizeof(netHistRx));
  memset(netHistTx, 0, sizeof(netHistTx));
  netScale = 10240;
  netLastDl = "";
  netLastUl = "";
  netLastScaleText = "";
  netLastCpuVal = "";
  netLastMemVal = "";
  netSysLabelsDrawn = false;
  netQHead = 0;
  netQCount = 0;
  netSeq = -1;
}

// Adaptive full scale: the window's peak always lands at ~87% of the chart
// height, so the undulation stays visible no matter the absolute speed.
// (The old 1/2/5 stepped scale could squash everything to under half height.)
long adaptiveNetScale(long maxV) {
  long s = maxV + maxV / 7; // ~1.15x headroom above the peak
  return s > 10240 ? s : 10240;
}

// Static chrome: labels that never change while in net mode.
void drawNetChrome() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(0x7BEF, TFT_BLACK);
  tft.drawString("DOWN", 14, 10, 1);
  tft.drawString("UP", 134, 10, 1);
  tft.setTextDatum(TC_DATUM);
  tft.drawString("MAC NET  -  56s", SCREEN_CX, 226, 1); // below the CPU/MEM row
}

// Mac CPU / memory usage row between the chart and the footer: small grey
// labels at fixed positions, big font-4 values left-aligned at fixed x so a
// width change (5% -> 30%) never shifts the rest of the row around.
// Hidden only if an old bridge doesn't send the fields yet.
const int NET_SYS_Y = 192;                          // row top (26px tall, font 4)
const int NET_CPU_LABEL_X = 28, NET_CPU_VAL_X = 62; // value region 62..126 ("100%" = 63px)
const int NET_MEM_LABEL_X = 130, NET_MEM_VAL_X = 164;

void drawNetSysinfoIfChanged() {
  if (netCpuPct < 0) {
    if (netSysLabelsDrawn) { // bridge stopped sending: erase the whole row
      tft.fillRect(0, NET_SYS_Y, SCREEN_W, 26, TFT_BLACK);
      netSysLabelsDrawn = false;
      netLastCpuVal = "";
      netLastMemVal = "";
    }
    return;
  }
  tft.setTextDatum(TL_DATUM);
  if (!netSysLabelsDrawn) {
    netSysLabelsDrawn = true;
    tft.setTextColor(0x7BEF, TFT_BLACK);
    tft.drawString("CPU", NET_CPU_LABEL_X, NET_SYS_Y + 6, 2);
    tft.drawString("MEM", NET_MEM_LABEL_X, NET_SYS_Y + 6, 2);
  }
  String c = String(netCpuPct) + "%", m = String(netMemPct) + "%";
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  if (c != netLastCpuVal) {
    netLastCpuVal = c;
    tft.fillRect(NET_CPU_VAL_X, NET_SYS_Y, 64, 26, TFT_BLACK);
    tft.drawString(c, NET_CPU_VAL_X, NET_SYS_Y, 4);
  }
  if (m != netLastMemVal) {
    netLastMemVal = m;
    tft.fillRect(NET_MEM_VAL_X, NET_SYS_Y, 64, 26, TFT_BLACK);
    tft.drawString(m, NET_MEM_VAL_X, NET_SYS_Y, 4);
  }
}

// Header readouts (1s-averaged), each repainted only when its text changes.
void drawNetHeaderIfChanged() {
  String dl = speedText(netCurRx) + "/s";
  String ul = speedText(netCurTx) + "/s";
  tft.setTextDatum(TL_DATUM);
  if (dl != netLastDl) {
    netLastDl = dl;
    tft.fillRect(12, 20, 116, 28, TFT_BLACK);
    tft.setTextColor(TFT_GREEN, TFT_BLACK);
    tft.drawString(dl, 12, 20, 4);
  }
  if (ul != netLastUl) {
    netLastUl = ul;
    tft.fillRect(132, 20, 108, 28, TFT_BLACK);
    tft.setTextColor(TFT_YELLOW, TFT_BLACK);
    tft.drawString(ul, 132, 20, 4);
  }
}

// Repaints the whole chart region from the sample ring, one row at a time
// through rowBuf (a single pushImage per row = no clear-then-draw flicker).
// Download is a dim-green filled area with a bright top edge; upload is a
// 2px yellow line on top; faint gridlines at 25/50/75%.
void drawNetChart() {
  static const uint16_t COL_GRID = swap565(0x2104);   // very dark grey
  static const uint16_t COL_FILL = swap565(0x02A0);   // dim green
  static const uint16_t COL_EDGE = swap565(TFT_GREEN);
  static const uint16_t COL_UL = swap565(TFT_YELLOW);
  static const uint16_t COL_BLACK = swap565(TFT_BLACK);

  long maxV = 0;
  for (int i = 0; i < NET_CHART_W; i++) {
    if (netHistRx[i] > maxV) maxV = netHistRx[i];
    if (netHistTx[i] > maxV) maxV = netHistTx[i];
  }
  netScale = adaptiveNetScale(maxV);

  // Per-column heights (3-tap smoothed), then per-column line "bands": each
  // band spans from the previous column's height to this one's, so steep
  // rises/falls render as connected vertical strokes instead of detached
  // stair-step dots — that's what makes the undulation read as a continuous
  // line, like the Mac mirror's stroked polyline.
  static uint8_t hRx[NET_CHART_W], hTx[NET_CHART_W];
  static uint8_t dlLo[NET_CHART_W], dlHi[NET_CHART_W]; // DL edge band, incl. 3px weight
  static uint8_t ulLo[NET_CHART_W], ulHi[NET_CHART_W]; // UL line band
  // The panel is physically tiny (2.7cm across), so the stroke must be much
  // thicker than the Mac mirror's to read at the same visual weight.
  const int LINE_T = 10; // stroke thickness in px
  for (int i = 0; i < NET_CHART_W; i++) {
    int lo = i > 0 ? i - 1 : 0, hi = i < NET_CHART_W - 1 ? i + 1 : NET_CHART_W - 1;
    long rx = (netHistRx[lo] + netHistRx[i] + netHistRx[hi]) / 3;
    long tx = (netHistTx[lo] + netHistTx[i] + netHistTx[hi]) / 3;
    int hr = (int)((float)rx / netScale * (NET_CHART_H - 2));
    int ht = (int)((float)tx / netScale * (NET_CHART_H - 2));
    hRx[i] = (uint8_t)constrain(hr, 0, NET_CHART_H - 1);
    hTx[i] = (uint8_t)constrain(ht, 0, NET_CHART_H - 1);
  }
  for (int i = 0; i < NET_CHART_W; i++) {
    int prevR = i > 0 ? hRx[i - 1] : hRx[0];
    int prevT = i > 0 ? hTx[i - 1] : hTx[0];
    dlHi[i] = (uint8_t)max((int)hRx[i], prevR);
    dlLo[i] = (uint8_t)max(0, min((int)hRx[i], prevR) - (LINE_T - 1));
    ulHi[i] = (uint8_t)max((int)hTx[i], prevT);
    ulLo[i] = (uint8_t)max(0, min((int)hTx[i], prevT) - (LINE_T - 1));
  }

  for (int row = 0; row < NET_CHART_H; row++) {
    int yFromBot = NET_CHART_H - 1 - row;
    bool gridRow = (row == NET_CHART_H / 4 || row == NET_CHART_H / 2 || row == 3 * NET_CHART_H / 4);
    for (int i = 0; i < NET_CHART_W; i++) {
      uint16_t c = gridRow ? COL_GRID : COL_BLACK;
      if (yFromBot <= dlHi[i] && yFromBot >= dlLo[i]) c = COL_EDGE;
      else if (yFromBot < dlLo[i]) c = COL_FILL;
      if (ulHi[i] > 0 && yFromBot <= ulHi[i] && yFromBot >= ulLo[i]) c = COL_UL;
      rowBuf[i] = c;
    }
    tft.pushImage(NET_CHART_X, NET_CHART_Y + row, NET_CHART_W, 1, rowBuf);
    if ((row & 31) == 31) yield();
  }

  // axis label (outside the chart, so it never gets repainted over)
  String scaleText = speedText(netScale);
  if (scaleText != netLastScaleText) {
    netLastScaleText = scaleText;
    tft.fillRect(120, 48, 112, 10, TFT_BLACK);
    tft.setTextDatum(TR_DATUM);
    tft.setTextColor(0x7BEF, TFT_BLACK);
    tft.drawString(scaleText, NET_CHART_X + NET_CHART_W, 48, 1);
    tft.setTextDatum(TL_DATUM);
  }
}

// Chart tick, every NET_DRAW_INTERVAL_MS: shift in queued sample(s), then
// one atomic repaint. If the queue backs up after a slow poll, it works off
// up to three samples per tick until it's back in step.
void netDrawTick() {
  if (!netChromeDrawn) {
    resetNetChart();
    drawNetChrome();
    netChromeDrawn = true;
    netHeaderDirty = true;
  }
  if (netHeaderDirty) {
    drawNetHeaderIfChanged();
    drawNetSysinfoIfChanged();
    netHeaderDirty = false;
  }
  if (netQCount == 0) return;
  int steps = min(netQCount, netQCount > 16 ? 3 : 1);
  while (steps-- > 0 && netQCount > 0) {
    memmove(netHistRx, netHistRx + 1, sizeof(long) * (NET_CHART_W - 1));
    memmove(netHistTx, netHistTx + 1, sizeof(long) * (NET_CHART_W - 1));
    netHistRx[NET_CHART_W - 1] = netQRx[netQHead];
    netHistTx[NET_CHART_W - 1] = netQTx[netQHead];
    netQHead = (netQHead + 1) % NET_QUEUE;
    netQCount--;
  }
  drawNetChart();
}

// Ingests one /net payload (from HTTP polling or a serial #NET frame) into
// the sample queue. The seq field tells us which samples we've already
// queued, so overlapping tails are fine.
bool handleNetPayload(const String &payload) {
  JsonDocument doc;
  if (deserializeJson(doc, payload)) return false;
  netCurRx = doc["rx_bps"] | 0L;
  netCurTx = doc["tx_bps"] | 0L;
  netCpuPct = doc["cpu_pct"] | -1;
  netMemPct = doc["mem_pct"] | -1;
  netHeaderDirty = true;
  long seq = doc["seq"] | -1L;
  JsonArray rx = doc["rx"], tx = doc["tx"];
  int n = min(rx.size(), tx.size());
  // how many of the tail samples are new to us
  int fresh = (netSeq < 0) ? min(n, 8) : (int)min((long)n, seq - netSeq);
  if (fresh < 0) fresh = 0;
  for (int i = n - fresh; i < n; i++) {
    if (netQCount >= NET_QUEUE) break; // queue full: drop the excess
    int tail = (netQHead + netQCount) % NET_QUEUE;
    netQRx[tail] = rx[i].as<long>();
    netQTx[tail] = tx[i].as<long>();
    netQCount++;
  }
  if (seq >= 0) netSeq = seq;
  return true;
}

// Refills the sample queue from the bridge's /net endpoint.
void pollNet() {
  if (WiFi.status() != WL_CONNECTED || bridgeHost.length() == 0) return;
  WiFiClient client;
  HTTPClient http;
  String url = "http://" + bridgeHost + "/net";
  http.setTimeout(BRIDGE_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) return;
  int code = http.GET();
  if (code == HTTP_CODE_OK) handleNetPayload(http.getString());
  http.end();
}

String timeText(int sec) {
  if (sec < 0) sec = 0;
  char buf[12];
  snprintf(buf, sizeof(buf), "%d:%02d", sec / 60, sec % 60);
  return String(buf);
}

void drawMusicCoverPlaceholder() {
  const int x = (SCREEN_W - MUSIC_COVER_W) / 2;
  const int y = 14;
  tft.fillRect(x, y, MUSIC_COVER_W, MUSIC_COVER_H, TFT_DARKGREY);
  tft.drawRect(x, y, MUSIC_COVER_W, MUSIC_COVER_H, TFT_DARKGREY);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_LIGHTGREY, TFT_DARKGREY);
  tft.drawString("No Art", SCREEN_CX, y + MUSIC_COVER_H / 2, 2);
}

bool drawMusicCoverFromBridge() {
  if (WiFi.status() != WL_CONNECTED || bridgeHost.length() == 0 || !musicHasArtwork) return false;
  WiFiClient client;
  HTTPClient http;
  String url = "http://" + bridgeHost + "/music/cover.raw";
  http.setTimeout(BRIDGE_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    http.end();
    return false;
  }
  WiFiClient *stream = http.getStreamPtr();
  const int x = (SCREEN_W - MUSIC_COVER_W) / 2;
  const int y = 14;
  const size_t rowBytes = (size_t)MUSIC_COVER_W * 2;
  bool ok = true;
  for (int r = 0; r < MUSIC_COVER_H; r++) {
    int got = stream->readBytes((uint8_t *)rowBuf, rowBytes);
    if (got != (int)rowBytes) {
      ok = false;
      break;
    }
    tft.pushImage(x, y + r, MUSIC_COVER_W, 1, rowBuf);
    yield();
  }
  http.end();
  return ok;
}

// Streams the Mac-rendered 232x44 title/artist strip and blits it row by
// row — the only way to get CJK on screen without shipping a font.
bool drawMusicTextFromBridge() {
  if (WiFi.status() != WL_CONNECTED || bridgeHost.length() == 0) return false;
  WiFiClient client;
  HTTPClient http;
  String url = "http://" + bridgeHost + "/music/text.raw";
  http.setTimeout(BRIDGE_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    http.end();
    return false;
  }
  WiFiClient *stream = http.getStreamPtr();
  const size_t rowBytes = (size_t)MUSIC_TEXT_W * 2;
  bool ok = true;
  for (int r = 0; r < MUSIC_TEXT_H; r++) {
    int got = stream->readBytes((uint8_t *)rowBuf, rowBytes);
    if (got != (int)rowBytes) {
      ok = false;
      break;
    }
    tft.pushImage(MUSIC_TEXT_X, MUSIC_TEXT_Y + r, MUSIC_TEXT_W, 1, rowBuf);
    yield();
  }
  http.end();
  return ok;
}

// ASCII-only fallback if the strip fetch fails (CJK will stay blank, but at
// least latin titles show something).
String fitText(String s, int maxPx, int font) {
  if (tft.textWidth(s, font) <= maxPx) return s;
  while (s.length() > 0 && tft.textWidth(s + "...", font) > maxPx) {
    s.remove(s.length() - 1);
  }
  return s + "...";
}

void drawMusicTextFallback() {
  tft.fillRect(MUSIC_TEXT_X, MUSIC_TEXT_Y, MUSIC_TEXT_W, MUSIC_TEXT_H, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  String title = musicTitle.length() ? musicTitle : "No Music";
  tft.drawString(fitText(title, 216, 2), SCREEN_CX, MUSIC_TEXT_Y + 4, 2);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString(fitText(musicArtist, 216, 2), SCREEN_CX, MUSIC_TEXT_Y + 24, 2);
}

// Regions repaint independently: cover / text strip only when their rev
// changes, progress bar + time on every poll (partial fill, no flicker
// elsewhere).
void drawMusicScreen(bool coverChanged, bool textChanged) {
  if (!musicChromeDrawn) {
    tft.fillScreen(TFT_BLACK);
    coverChanged = true;
    textChanged = true;
    musicChromeDrawn = true;
  }
  if (coverChanged) {
    if (!drawMusicCoverFromBridge()) drawMusicCoverPlaceholder();
  }
  if (textChanged) {
    if (!drawMusicTextFromBridge()) drawMusicTextFallback();
  }

  const int bx = 20, by = 204, bw = 200, bh = 8;
  tft.fillRect(0, by - 2, SCREEN_W, SCREEN_H - by + 2, TFT_BLACK);
  tft.fillRect(bx, by, bw, bh, TFT_DARKGREY);
  float progress = musicDuration > 0 ? (float)musicElapsed / (float)musicDuration : 0;
  if (progress < 0) progress = 0;
  if (progress > 1) progress = 1;
  uint16_t color = musicPlaying ? TFT_GREEN : TFT_LIGHTGREY;
  tft.fillRect(bx, by, (int)(bw * progress), bh, color);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString(timeText(musicElapsed) + " / " + timeText(musicDuration), SCREEN_CX, 220, 1);
}

void pollMusic() {
  if (WiFi.status() != WL_CONNECTED || bridgeHost.length() == 0) return;
  WiFiClient client;
  HTTPClient http;
  String url = "http://" + bridgeHost + "/music";
  http.setTimeout(BRIDGE_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) return;
  int code = http.GET();
  if (code == HTTP_CODE_OK) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      musicTitle = doc["title"] | "";
      musicArtist = doc["artist"] | "";
      musicAlbum = doc["album"] | "";
      musicPlaying = doc["playing"] | false;
      statusMusicPlaying = musicPlaying; // fast stop-detection while music shows
      musicElapsed = doc["elapsed"] | 0;
      musicDuration = doc["duration"] | 0;
      musicHasArtwork = doc["has_artwork"] | false;
      int rev = doc["artwork_rev"] | -1;
      bool coverChanged = rev != musicArtworkRev;
      musicArtworkRev = rev;
      int tRev = doc["text_rev"] | -1;
      bool textChanged = tRev != musicTextRev;
      musicTextRev = tRev;
      drawMusicScreen(coverChanged, textChanged);
    }
  }
  http.end();
}

// ---------- stock watchlist screen ----------

bool handleStockPayload(const String &payload) {
  JsonDocument doc;
  if (deserializeJson(doc, payload)) return false;
  JsonArray arr = doc["stocks"];
  stockCount = 0;
  for (JsonObject s : arr) {
    if (stockCount >= MAX_STOCKS) break;
    stocks[stockCount].code = s["code"] | "";
    stocks[stockCount].price = s["price"] | "";
    stocks[stockCount].pct = s["pct"] | "";
    stocks[stockCount].up = s["up"] | 0;
    stockCount++;
  }
  stockNamesRev = doc["names_rev"] | -1;
  stockEverLoaded = true;
  stockDirty = true;
  return true;
}

// Streams the Mac-rendered name strips and blits one per row (top line,
// right of the ASCII code). Wired-only mode has no HTTP: codes still show.
bool drawStockNames() {
  if (WiFi.status() != WL_CONNECTED || bridgeHost.length() == 0) return false;
  WiFiClient client;
  HTTPClient http;
  String url = "http://" + bridgeHost + "/stock/names.raw";
  http.setTimeout(BRIDGE_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    http.end();
    return false;
  }
  WiFiClient *stream = http.getStreamPtr();
  uint8_t cnt = 0;
  if (stream->readBytes(&cnt, 1) != 1) {
    http.end();
    return false;
  }
  const size_t rowBytes = (size_t)STOCK_NAME_W * 2;
  bool ok = true;
  for (int i = 0; i < cnt && ok; i++) {
    int y0 = 10 + i * 54;
    for (int r = 0; r < STOCK_NAME_H; r++) {
      if (stream->readBytes((uint8_t *)rowBuf, rowBytes) != (int)rowBytes) {
        ok = false;
        break;
      }
      if (i < stockCount) tft.pushImage(70, y0 + r, STOCK_NAME_W, 1, rowBuf);
      yield();
    }
  }
  http.end();
  return ok;
}

void pollStock() {
  if (WiFi.status() != WL_CONNECTED || bridgeHost.length() == 0) return;
  WiFiClient client;
  HTTPClient http;
  String url = "http://" + bridgeHost + "/stock";
  http.setTimeout(BRIDGE_HTTP_TIMEOUT_MS);
  if (!http.begin(client, url)) return;
  int code = http.GET();
  if (code == HTTP_CODE_OK) handleStockPayload(http.getString());
  http.end();
}

// 54px per row: small grey code on top, big font-4 price (white) on the left
// and change% on the right - red rising / green falling (CN convention).
// Rows repaint only when their text changes, same trick as everywhere else.
void drawStockScreen() {
  if (!stockChromeDrawn) {
    tft.fillScreen(TFT_BLACK);
    stockChromeDrawn = true;
    for (int i = 0; i < MAX_STOCKS; i++) {
      stockLastCode[i] = "\x01"; // force repaint
      stockLastVal[i] = "\x01";
    }
    stockNamesDrawnRev = -1;
    tft.setTextDatum(TC_DATUM);
    tft.setTextColor(0x7BEF, TFT_BLACK);
    tft.drawString("STOCKS", SCREEN_CX, 228, 1);
  }
  stockDirty = false;

  if (stockCount == 0) {
    if (stockLastCode[0] != "") {
      for (int i = 0; i < MAX_STOCKS; i++) {
        stockLastCode[i] = "";
        stockLastVal[i] = "";
      }
      tft.fillRect(0, 0, SCREEN_W, 226, TFT_BLACK);
      tft.setTextDatum(TC_DATUM);
      tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
      tft.drawString(stockEverLoaded ? "No stocks configured" : "Waiting for bridge...", SCREEN_CX, 100, 2);
      if (stockEverLoaded) tft.drawString("Mac menu: Set watchlist", SCREEN_CX, 124, 2);
    }
    return;
  }

  for (int i = 0; i < MAX_STOCKS; i++) {
    int y0 = 10 + i * 54;
    bool has = i < stockCount;
    // top line (code + name strip) and value line refresh independently, so
    // a price tick never wipes the name bitmap
    String codeKey = has ? stocks[i].code : "";
    if (codeKey != stockLastCode[i]) {
      stockLastCode[i] = codeKey;
      tft.fillRect(0, y0, SCREEN_W, 17, TFT_BLACK);
      stockNamesDrawnRev = -1; // strip area wiped: re-fetch names
      if (has) {
        tft.setTextDatum(TL_DATUM);
        tft.setTextColor(0x7BEF, TFT_BLACK);
        tft.drawString(stocks[i].code, 14, y0, 2);
      }
    }
    String valKey = has ? stocks[i].price + "|" + stocks[i].pct + "|" + String(stocks[i].up) : "";
    if (valKey != stockLastVal[i]) {
      stockLastVal[i] = valKey;
      tft.fillRect(0, y0 + 18, SCREEN_W, 36, TFT_BLACK); // value line + inter-row gap
      if (has) {
        tft.setTextDatum(TL_DATUM);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString(stocks[i].price, 14, y0 + 18, 4);
        uint16_t pc = stocks[i].up > 0 ? TFT_RED : (stocks[i].up < 0 ? TFT_GREEN : TFT_LIGHTGREY);
        tft.setTextDatum(TR_DATUM);
        tft.setTextColor(pc, TFT_BLACK);
        tft.drawString(stocks[i].pct, 226, y0 + 18, 4);
      }
    }
  }

  // CJK name strips, re-fetched when the watchlist (names_rev) changes
  if (stockNamesRev >= 0 && stockNamesDrawnRev != stockNamesRev) {
    if (drawStockNames()) stockNamesDrawnRev = stockNamesRev;
  }
}

// ---------- WiFi / bridge polling ----------

WiFiManager wifiManager; // global: the config portal now runs non-blocking in loop()
WifiRecovery wifiRecovery(WIFI_RETRY_DEFAULT_SECONDS * 1000UL, WIFI_PORTAL_RETRY_WINDOW_MS);

enum class WifiRetrySaveResult { Saved, Invalid, StorageError };

WifiRetrySaveResult updateWifiRetrySeconds(String input) {
  input.trim();
  uint32_t seconds;
  if (!parseWifiRetrySeconds(input.c_str(), seconds)) return WifiRetrySaveResult::Invalid;
  if (!writeWifiRetrySeconds(LittleFS, seconds)) return WifiRetrySaveResult::StorageError;
  wifiRetrySeconds = seconds;
  wifiRecovery.setRetryInterval(seconds * 1000UL, millis());
  Serial.printf("[wifi] retry interval = %lu seconds\n", static_cast<unsigned long>(seconds));
  return WifiRetrySaveResult::Saved;
}

String wifiRetryForm(const char *action, bool redirect) {
  String html = F("<form method='POST' action='");
  html += action;
  html += F("'><label for='wifi-retry-seconds'>WiFi 重连间隔（秒）</label>");
  html += F("<input id='wifi-retry-seconds' name='seconds' type='number' inputmode='numeric' min='");
  html += String(WIFI_RETRY_MIN_SECONDS);
  html += F("' max='");
  html += String(WIFI_RETRY_MAX_SECONDS);
  html += F("' step='1' required value='");
  html += String(wifiRetrySeconds);
  html += F("'>");
  html += F("<p>可设置 30 至 86400 秒；300 秒等于 5 分钟。"
            "手机连接配网热点时暂停重试，离开热点后重新计时。</p>");
  if (redirect) html += F("<input type='hidden' name='redirect' value='1'>");
  html += F("<button type='submit'>保存重连间隔</button></form>");
  return html;
}

void sendPortalRetryPage(int status, const char *message) {
  String html = F("<!DOCTYPE html><html lang='zh-CN'><head><meta charset='utf-8'>"
                "<meta name='viewport' content='width=device-width, initial-scale=1'>"
                "<title>WiFi 重连设置</title>"
                "<style>body{font-family:-apple-system,sans-serif;max-width:480px;"
                "margin:24px auto;padding:0 16px;color:#222}"
                "label{display:block;margin-top:16px;font-weight:600}"
                "input{width:100%;box-sizing:border-box;padding:8px;font-size:16px;margin-top:4px}"
                "button{padding:8px 12px;font-size:16px}"
                "</style></head><body><main><h1>WiFi 重连设置</h1>");
  if (message && *message) html += String("<p role='status'>") + message + "</p>";
  html += wifiRetryForm("/wifi-retry", false);
  html += F("<p><a href='/'>返回配网首页</a></p></main></body></html>");
  wifiManager.server->send(status, "text/html; charset=utf-8", html);
}

void setupPortalRetryRoutes() {
  wifiManager.server->on("/wifi-retry", HTTP_GET, []() {
    sendPortalRetryPage(200, wifiManager.server->arg("saved") == "1" ? "重连间隔已保存。" : "");
  });
  wifiManager.server->on("/wifi-retry", HTTP_POST, []() {
    WifiRetrySaveResult result = updateWifiRetrySeconds(wifiManager.server->arg("seconds"));
    if (result == WifiRetrySaveResult::Invalid) {
      sendPortalRetryPage(400, "请输入 30 至 86400 之间的整数秒。原设置未更改。");
    } else if (result == WifiRetrySaveResult::StorageError) {
      sendPortalRetryPage(500, "保存失败，请检查设备存储后重试。原设置未更改。");
    } else {
      wifiManager.server->sendHeader("Location", "/wifi-retry?saved=1");
      wifiManager.server->send(303);
    }
  });
}

void configModeCallback(WiFiManager *wm) {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("WiFi setup needed", 8, 32, 2);
  tft.drawString("Connect phone to AP:", 8, 62, 2);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.drawString(WIFI_PORTAL_AP_NAME, 8, 87, 2);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("then open 192.168.4.1", 8, 117, 2);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString("Or: plug into the computer", 8, 155, 2);
  tft.drawString("via USB - no WiFi needed", 8, 178, 2);
  tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  tft.drawString("Firmware v" FW_VERSION, 8, 215, 2);
}

// Non-blocking: with saved credentials this still waits ~10s for the join,
// but a missing/failed WiFi no longer traps boot in the portal - the portal
// keeps running from loop() while the USB serial link can take over the
// screen (wired mode for APs with client isolation).
void setupWiFi() {
  wifiManager.setAPCallback(configModeCallback);
  wifiManager.setConfigPortalBlocking(false);
  wifiManager.setWebServerCallback(setupPortalRetryRoutes);
  const char *menu[] = {"wifi", "custom", "info", "exit", "sep", "update"};
  wifiManager.setMenu(menu, sizeof(menu) / sizeof(menu[0]));
  wifiManager.setCustomMenuHTML("<form action='/wifi-retry' method='get'>"
                                "<button>WiFi 重连设置</button></form><br/>");

  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Connecting WiFi...", 8, 100, 2);

  Serial.println("[wifi] starting WiFiManager autoConnect (non-blocking portal)...");
  bool ok = wifiManager.autoConnect(WIFI_PORTAL_AP_NAME);
  Serial.printf("[wifi] autoConnect result=%d ssid=%s ip=%s\n", ok, WiFi.SSID().c_str(),
                WiFi.localIP().toString().c_str());
  Serial.printf("[wifi] bridge host = '%s'\n", bridgeHost.c_str());
  wifiRecovery.begin(millis());
  wifiRecovery.setRetryInterval(wifiRetrySeconds * 1000UL, millis());
}

void recoverWiFi() {
  bool portalHasClients = wifiManager.getConfigPortalActive() && WiFi.softAPgetStationNum() > 0;
  bool stationEnabled = (WiFi.getMode() & WIFI_STA) != 0;
  WifiRecoveryEvent event = wifiRecovery.update(millis(), wifiDisabledForWiredLink,
      WiFi.status() == WL_CONNECTED, portalHasClients, stationEnabled, WiFi, wifiManager);
  if (event == WifiRecoveryEvent::Retrying) {
    Serial.println("[wifi] retrying saved network");
  } else if (event == WifiRecoveryEvent::PortalAttemptTimedOut) {
    Serial.println("[wifi] retry timed out; setup portal remains available");
  } else if (event == WifiRecoveryEvent::PortalRetryPaused) {
    Serial.println("[wifi] retry paused while a device uses the setup portal");
  } else if (event == WifiRecoveryEvent::PortalClosed) {
    Serial.printf("[wifi] connected; setup portal closed, ip=%s\n",
                  WiFi.localIP().toString().c_str());
  }
}

bool parseStatusJson(const String &payload) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) return false;
  statusEpoch = doc["ts"] | (long)0;
  statusUtcOffsetMin = doc["utc_offset_min"] | 0;
  statusClockKnown = statusEpoch >= 1577836800 && doc["utc_offset_min"].is<int>() &&
                     statusUtcOffsetMin >= -720 && statusUtcOffsetMin <= 840;

  JsonObject c = doc["claude"];
  if (!c.isNull()) {
    claudeStatus.status = c["status"] | "unknown";
    claudeStatus.tokensToday = c["tokens_today"] | 0;
    claudeStatus.sessionMin = c["session_min"] | 0;
    claudeStatus.sessionWindowMin = c["session_window_min"] | 300;
    claudeStatus.fiveHourPct = c["five_hour_pct"] | -1.0;
    claudeStatus.fiveHourResetMin = c["five_hour_reset_min"] | -1;
    claudeStatus.fiveHourResetAt = (time_t)(c["five_hour_reset_at"] | 0.0);
    claudeStatus.sevenDayPct = c["seven_day_pct"] | -1.0;
    claudeStatus.sevenDayResetMin = c["seven_day_reset_min"] | -1;
    claudeStatus.sevenDayResetAt = (time_t)(c["seven_day_reset_at"] | 0.0);
    claudeStatus.enabled = c["enabled"].is<bool>() ? c["enabled"].as<bool>()
        : (claudeStatus.status != "offline" || claudeStatus.fiveHourPct >= 0 || claudeStatus.sevenDayPct >= 0);
    claudeStatus.needsInput = c["needs_input"] | false;
  }

  JsonObject x = doc["codex"];
  if (!x.isNull()) {
    codexStatus.status = x["status"] | "unknown";
    codexStatus.tokensToday = x["tokens_today"] | 0;
    codexStatus.primaryPct = x["primary_pct"] | -1.0;
    codexStatus.primaryResetMin = x["primary_reset_min"] | -1;
    codexStatus.primaryResetAt = (time_t)(x["primary_reset_at"] | 0.0);
    codexStatus.primaryWindowMin = x["primary_window_min"] | 300;
    codexStatus.weeklyPct = x["weekly_pct"] | -1.0;
    codexStatus.weeklyResetMin = x["weekly_reset_min"] | -1;
    codexStatus.weeklyResetAt = (time_t)(x["weekly_reset_at"] | 0.0);
    codexStatus.enabled = x["enabled"].is<bool>() ? x["enabled"].as<bool>()
        : (codexStatus.status != "offline" || codexStatus.primaryPct >= 0 || codexStatus.weeklyPct >= 0);
    codexStatus.needsInput = x["needs_input"] | false;
  }

  JsonObject ag = doc["antigravity"];
  if (!ag.isNull()) {
    antigravityStatus.status = ag["status"] | "offline";
    antigravityStatus.primaryPct = ag["primary_pct"] | -1.0;
    antigravityStatus.primaryResetMin = ag["primary_reset_min"] | -1;
    antigravityStatus.primaryResetAt = (time_t)(ag["primary_reset_at"] | 0.0);
    antigravityStatus.primaryWindowMin = ag["primary_window_min"] | 300;
    antigravityStatus.weeklyPct = ag["weekly_pct"] | -1.0;
    antigravityStatus.weeklyResetMin = ag["weekly_reset_min"] | -1;
    antigravityStatus.weeklyResetAt = (time_t)(ag["weekly_reset_at"] | 0.0);
    antigravityStatus.enabled = ag["enabled"].is<bool>() ? ag["enabled"].as<bool>()
        : (antigravityStatus.status != "offline" || antigravityStatus.primaryPct >= 0 || antigravityStatus.weeklyPct >= 0);
    antigravityStatus.needsInput = ag["needs_input"] | false;
  } else {
    antigravityStatus.enabled = false;
    antigravityStatus.status = "offline";
  }
  statusMusicPlaying = doc["music_playing"] | false;
  return true;
}

// The mode actually rendered. In AUTO: a pending approval prompt wins (stay on
// the pet so its border can flash red at you), otherwise audio promotes to the
// music page.
DisplayMode effectiveMode() {
  if (displayMode == MODE_AUTO) {
    if (claudeStatus.needsInput || codexStatus.needsInput) return MODE_AUTO;
    // music page needs HTTP for cover/text bitmaps, so don't auto-promote
    // when running wired-only (no WiFi)
    if (statusMusicPlaying && WiFi.status() == WL_CONNECTED) return MODE_MUSIC;
  }
  return displayMode;
}

void pollBridge() {
  if (WiFi.status() != WL_CONNECTED || bridgeHost.length() == 0) {
    Serial.printf("[bridge] skip poll: wifi=%d host='%s'\n", WiFi.status() == WL_CONNECTED, bridgeHost.c_str());
    return;
  }

  WiFiClient client;
  HTTPClient http;
  String url = "http://" + bridgeHost + BRIDGE_DEFAULT_PATH;
  http.setTimeout(BRIDGE_HTTP_TIMEOUT_MS);

  if (!http.begin(client, url)) {
    Serial.println("[bridge] http.begin() failed");
    return;
  }
  int code = http.GET();
  Serial.printf("[bridge] GET %s -> %d\n", url.c_str(), code);
  if (code == HTTP_CODE_OK) {
    String payload = http.getString();
    if (parseStatusJson(payload)) {
      lastSuccessMs = millis();
      everPolled = true;
      Serial.printf("[bridge] claude=%s tok=%ld | codex=%s tok=%ld primary=%.0f%%\n",
                    claudeStatus.status.c_str(), claudeStatus.tokensToday,
                    codexStatus.status.c_str(), codexStatus.tokensToday, codexStatus.primaryPct);
    } else {
      Serial.println("[bridge] JSON parse failed");
    }
  } else {
    claudeStatus.status = "offline";
    codexStatus.status = "offline";
  }
  http.end();
  DisplayMode eff = effectiveMode();
  if (eff == MODE_DUAL) {
    drawDualQuota(false); // in place: only the numbers that changed repaint
  } else if (eff == MODE_SUMMARY) {
    drawSummaryQuota(false);
  } else if (eff != MODE_NET && eff != MODE_MUSIC && eff != MODE_STOCK) {
    // Only a real app switch clears the screen; a plain data refresh paints
    // in place so the poll doesn't flash the whole display.
    if (updateActiveApp()) drawActiveApp();
    else refreshActiveApp();
  }
}

// ---------- wired (USB serial) bridge link ----------
// Fallback for WiFi networks with client isolation (device can't reach the
// bridge over LAN) - or for skipping WiFi setup entirely: when the clock is
// plugged into the computer over USB, the bridge pushes the same /status and
// /net payloads down the CH340 serial line as newline-terminated frames:
//   bridge -> device:  #HELLO   #STATUS {json}   #NET {json}   #CMD {json}
//   device -> bridge:  #DEVICE {"name":"aiclock","fw":"x.y.z"}
// Everything else the device prints (logs) is ignored by the bridge.
unsigned long lastSerialFrameMs = 0;
bool wiredEverLinked = false;
char serialLine[1600]; // biggest frame is #STATUS at ~600 bytes
size_t serialLineLen = 0;

bool wiredActive() { return wiredEverLinked && (millis() - lastSerialFrameMs) < 15000UL; }

// First data over either transport replaces the boot/portal screen.
void showMainUiIfNeeded() {
  if (mainUiShown) return;
  mainUiShown = true;
  drawStaticChrome();
  if (displayMode == MODE_DUAL) {
    // Straight to the dual page, otherwise the pet flashes up for one frame
    // before loop()'s mode-transition handler swaps it out.
    lastEffectiveMode = MODE_DUAL;
    drawDualQuota(true);
    return;
  }
  if (displayMode == MODE_SUMMARY) {
    lastEffectiveMode = MODE_SUMMARY;
    drawSummaryQuota(true);
    return;
  }
  updateActiveApp();
  drawActiveApp();
}

void handleSerialFrame(char *line) {
  lastSerialFrameMs = millis();
  wiredEverLinked = true;
  if (!strncmp(line, "#HELLO", 6)) {
    Serial.printf("#DEVICE {\"name\":\"aiclock\",\"fw\":\"%s\",\"usb_wifi_off\":%s,\"reset_time_format\":\"%s\"}\n",
                  FW_VERSION, usbWifiOffWhenWired ? "true" : "false", resetTimeFormatName());
    disableWifiForWiredLink();
    return;
  }
  if (!strncmp(line, "#STATUS ", 8)) {
    if (parseStatusJson(String(line + 8))) {
      lastSuccessMs = millis();
      everPolled = true;
      showMainUiIfNeeded();
      DisplayMode eff = effectiveMode();
      if (eff == MODE_DUAL) {
        drawDualQuota(false);
      } else if (eff == MODE_SUMMARY) {
        drawSummaryQuota(false);
      } else if (eff != MODE_NET && eff != MODE_MUSIC && eff != MODE_STOCK) {
        if (updateActiveApp()) drawActiveApp();
        else refreshActiveApp();
      }
    }
    return;
  }
  if (!strncmp(line, "#NET ", 5)) {
    handleNetPayload(String(line + 5));
    return;
  }
  if (!strncmp(line, "#STOCK ", 7)) {
    handleStockPayload(String(line + 7));
    return;
  }
  if (!strncmp(line, "#CMD ", 5)) {
    JsonDocument doc;
    if (deserializeJson(doc, line + 5)) return;
    if (doc["brightness"].is<int>()) {
      brightness = constrain(doc["brightness"].as<int>(), 0, 100);
      applyBrightness();
      saveBrightness();
    }
    const char *mode = doc["display"] | (const char *)nullptr;
    const char *resetFormat = doc["reset_time_format"] | (const char *)nullptr;
    if (resetFormat && setResetTimeFormat(String(resetFormat))) saveResetTimeFormat();
    if (mode) {
      if (setDisplayModeByName(String(mode))) saveDisplayMode();
      // the effectiveMode transition handler in loop() repaints the chrome
    }
    if (doc["usb_wifi_off"].is<bool>()) {
      usbWifiOffWhenWired = doc["usb_wifi_off"].as<bool>();
      saveUsbWifiOffWhenWired();
      disableWifiForWiredLink();
    }
    return;
  }
}

// Drains the UART, splitting on newlines; frames start with '#', everything
// else (line noise, echoes) is dropped.
void pumpSerial() {
  while (Serial.available()) {
    char ch = (char)Serial.read();
    if (ch == '\n' || ch == '\r') {
      if (serialLineLen > 0 && serialLine[0] == '#') {
        serialLine[serialLineLen] = 0;
        handleSerialFrame(serialLine);
      }
      serialLineLen = 0;
    } else if (serialLineLen < sizeof(serialLine) - 1) {
      serialLine[serialLineLen++] = ch;
    } else {
      serialLineLen = 0; // oversized line: drop it
    }
  }
}

// ---------- web admin ----------

String htmlEscape(const String &s) {
  String out = s;
  out.replace("&", "&amp;");
  out.replace("<", "&lt;");
  out.replace(">", "&gt;");
  out.replace("\"", "&quot;");
  return out;
}

void handleRoot() {
  String age = everPolled ? String((millis() - lastSuccessMs) / 1000) + "s ago" : "never";
  String html;
  html.reserve(3072);
  html += "<!DOCTYPE html><html><head><meta charset='utf-8'>";
  html += "<meta name='viewport' content='width=device-width, initial-scale=1'>";
  html += "<title>AI Clock 设置</title>";
  html += "<style>body{font-family:-apple-system,sans-serif;max-width:480px;margin:24px "
          "auto;padding:0 16px;color:#222} h1{font-size:20px} label{display:block;margin-top:16px;font-weight:600}"
          "input{width:100%;box-sizing:border-box;padding:8px;font-size:16px;margin-top:4px}"
          "button{margin-top:16px;padding:10px 20px;font-size:16px;background:#2563eb;color:#fff;"
          "border:none;border-radius:6px}"
          "table{margin-top:20px;border-collapse:collapse;width:100%}"
          "td{padding:4px 8px;border-bottom:1px solid #eee;font-size:14px}"
          ".dot{display:inline-block;width:10px;height:10px;border-radius:50%;margin-right:6px}"
          "</style></head><body>";
  html += "<h1>AI Clock 设置</h1>";

  html += "<form method='POST' action='/save'>";
  html += "<label>Bridge host (ip:port)</label>";
  html += "<input name='bridge' value='" + htmlEscape(bridgeHost) + "' placeholder='192.168.1.181:8765'>";
  html += "<button type='submit'>保存</button>";
  html += "</form>";

  html += F("<h2 style='font-size:16px;margin-top:24px'>WiFi 重连设置</h2>");
  if (webServer.arg("wifi_retry_saved") == "1") html += F("<p role='status'>重连间隔已保存。</p>");
  html += wifiRetryForm("/api/wifi-retry", true);

  html += "<h2 style='font-size:16px;margin-top:28px'>额度重置时间</h2>";
  html += "<form method='POST' action='/api/reset-time'><select name='format'>";
  html += String("<option value='countdown'") + (!resetTimeDateTime ? " selected" : "") + ">倒计时</option>";
  html += String("<option value='datetime'") + (resetTimeDateTime ? " selected" : "") + ">具体日期时间</option></select>";
  html += "<input type='hidden' name='redirect' value='1'><button type='submit'>保存显示方式</button></form>";
  html += "<p style='font-size:13px;color:#555'>同时应用于 5 小时、周额度和用满后的重置提示，重启保留。日期时间跟随桥接端本地时区；旧版桥接未提供时区时显示 -。</p>";

  // Backlight brightness slider: applies live on release (PWM, persisted).
  html += "<h2 style='font-size:16px;margin-top:28px'>屏幕亮度</h2>";
  html += "<input type='range' min='0' max='100' value='" + String(brightness) + "' id='bri' "
          "oninput=\"document.getElementById('briv').textContent=this.value+'%'\" "
          "onchange=\"fetch('/api/brightness',{method:'POST',headers:{'Content-Type':"
          "'application/x-www-form-urlencoded'},body:'level='+this.value})\">";
  html += "<div style='font-size:13px;color:#555'>当前：<span id='briv'>" + String(brightness) +
          "%</span>（0 = 熄屏，设置立即生效并记住）</div>";

  // On-device GIF upload: replaces a character's animation without reflashing.
  html += "<h2 style='font-size:16px;margin-top:28px'>桌宠动画（上传 GIF）</h2>";
  html += "<p style='font-size:13px;color:#555'>上传一个 .gif，设备会在板上解码并缩放到对应角色的尺寸，"
          "立刻替换动画，无需重新编译或烧录。GIF 太大可能因内存不足解码失败，换小一点的即可。</p>";
  html += "<form id='gifForm' method='POST' enctype='multipart/form-data' onsubmit='return setGifAction()'>";
  html += "<label>角色</label>";
  html += "<select id='gifTarget'><option value='claude'>Claude</option><option value='codex'>Codex</option></select>";
  html += "<label>GIF 文件</label><input type='file' name='file' accept='.gif' required>";
  html += "<button type='submit'>上传并应用</button>";
  html += "</form>";
  html += "<script>function setGifAction(){"
          "document.getElementById('gifForm').action='/sprite/'+document.getElementById('gifTarget').value;"
          "return true;}</script>";

  html += "<table>";
  html += "<tr><td>WiFi SSID</td><td>" + htmlEscape(WiFi.SSID()) + "</td></tr>";
  html += "<tr><td>设备 IP</td><td>" + WiFi.localIP().toString() + "</td></tr>";
  html += "<tr><td>上次桥接更新</td><td>" + age + "</td></tr>";
  html += "<tr><td>Claude</td><td>" + htmlEscape(claudeStatus.status) + ", " +
          formatTokens(claudeStatus.tokensToday) + " tok</td></tr>";
  html += "<tr><td>Codex</td><td>" + htmlEscape(codexStatus.status) + ", " +
          formatTokens(codexStatus.tokensToday) + " tok, " +
          (codexStatus.primaryPct >= 0 ? "5h " + String(codexStatus.primaryPct, 0) + "%"
           : codexStatus.weeklyPct >= 0 ? "Wk " + String(codexStatus.weeklyPct, 0) + "%"
                                        : "5h ?") + "</td></tr>";
  html += "<tr><td>Gemini</td><td>" + htmlEscape(antigravityStatus.enabled ? antigravityStatus.status : String("disabled")) + "</td></tr>";
  html += "</table>";

  html += "<form method='POST' action='/api/display'>";
  html += "<input type='hidden' name='redirect' value='1'>";
  html += "<label>显示模式</label><select name='mode'>";
  html += String("<option value='auto'") + (displayMode == MODE_AUTO ? " selected" : "") + ">自动轮换</option>";
  html += String("<option value='codex'") + (displayMode == MODE_CODEX ? " selected" : "") + ">固定 Codex</option>";
  html += String("<option value='claude'") + (displayMode == MODE_CLAUDE ? " selected" : "") + ">固定 Claude</option>";
  html += String("<option value='dual'") + (displayMode == MODE_DUAL ? " selected" : "") + ">双栏额度</option>";
  html += String("<option value='summary'") + (displayMode == MODE_SUMMARY ? " selected" : "") + ">已启用总览</option>";
  html += "</select><button type='submit'>应用显示模式</button></form>";

  html += "<form method='POST' action='/reset-wifi' onsubmit=\"return confirm('清除 WiFi "
          "设置并重启？设备会开启配网热点。');\">";
  html += "<button type='submit' style='background:#dc2626'>重置 WiFi</button>";
  html += "</form>";

  html += "</body></html>";
  webServer.send(200, "text/html", html);
}

void handleSave() {
  String newHost = webServer.arg("bridge");
  newHost.trim();
  bridgeHost = newHost;
  saveBridgeHost(bridgeHost);
  Serial.printf("[web] bridge host updated to '%s'\n", bridgeHost.c_str());
  webServer.sendHeader("Location", "/");
  webServer.send(303);
}

// ---------- JSON API for the Mac app ----------

void handleApiInfo() {
  JsonDocument doc;
  doc["ip"] = WiFi.localIP().toString();
  doc["ssid"] = WiFi.SSID();
  doc["bridge"] = bridgeHost;
  doc["mode"] = displayModeName(displayMode);           // configured mode
  doc["reset_time_format"] = resetTimeFormatName();
  doc["wifi_retry_seconds"] = wifiRetrySeconds;
  doc["effective"] = displayModeName(effectiveMode());   // what's on screen now
  doc["music_playing"] = statusMusicPlaying;
  doc["showing"] = (currentApp == APP_CLAUDE) ? "claude" : "codex";
  doc["last_update_s"] = everPolled ? (long)((millis() - lastSuccessMs) / 1000) : -1;
  doc["sprite_rev"] = spriteRev;
  doc["brightness"] = brightness;
  doc["wired"] = wiredActive(); // true = data currently arrives over USB serial
  doc["usb_wifi_off"] = usbWifiOffWhenWired;
  doc["fw"] = FW_VERSION;
  JsonObject c = doc["claude"].to<JsonObject>();
  c["status"] = claudeStatus.status;
  c["custom_sprite"] = claudeCustom;
  c["w"] = CLAUDE_SPRITE_W;
  c["h"] = CLAUDE_SPRITE_H;
  JsonObject x = doc["codex"].to<JsonObject>();
  x["status"] = codexStatus.status;
  x["custom_sprite"] = codexCustom;
  x["w"] = CODEX_SPRITE_W;
  x["h"] = CODEX_SPRITE_H;
  String out;
  serializeJson(doc, out);
  webServer.send(200, "application/json", out);
}

void handleApiDisplay() {
  String mode = webServer.arg("mode");
  if (!setDisplayModeByName(mode)) {
    webServer.send(400, "text/plain", "mode must be auto|claude|codex|net|music|stock|dual|summary");
    return;
  }
  saveDisplayMode();
  Serial.printf("[api] display mode = %s\n", mode.c_str());
  if (displayMode == MODE_NET) {
    netChromeDrawn = false;
    lastNetPollMs = 0; // poll + draw on the next loop tick
  } else if (displayMode == MODE_MUSIC) {
    musicChromeDrawn = false;
    lastMusicPollMs = 0; // poll + draw on the next loop tick
  } else if (displayMode == MODE_STOCK) {
    stockChromeDrawn = false;
    lastStockPollMs = 0; // poll + draw on the next loop tick
  } else if (displayMode == MODE_DUAL) {
    drawDualQuota(true); // unconditional: also repaints over a previous net chart
  } else if (displayMode == MODE_SUMMARY) {
    drawSummaryQuota(true);
  } else {
    updateActiveApp();
    drawActiveApp(); // unconditional: also repaints over a previous net chart
  }
  if (webServer.arg("redirect") == "1") {
    webServer.sendHeader("Location", "/");
    webServer.send(303);
    return;
  }
  webServer.send(200, "text/plain", "ok");
}

void handleApiResetTime() {
  if (!setResetTimeFormat(webServer.arg("format"))) {
    webServer.send(400, "text/plain", "format must be countdown|datetime");
    return;
  }
  saveResetTimeFormat();
  if (webServer.arg("redirect") == "1") {
    webServer.sendHeader("Location", "/");
    webServer.send(303);
  } else webServer.send(200, "text/plain", "ok");
}

void handleApiUsbWifi() {
  String enabled = webServer.arg("enabled");
  enabled.trim();
  if (enabled != "0" && enabled != "1" && enabled != "false" && enabled != "true") {
    webServer.send(400, "text/plain", "enabled must be true|false");
    return;
  }
  usbWifiOffWhenWired = (enabled == "1" || enabled == "true");
  saveUsbWifiOffWhenWired();
  Serial.printf("[api] USB WiFi off = %d\n", usbWifiOffWhenWired);
  webServer.send(200, "text/plain", "ok");
}

void handleApiWifiRetry() {
  WifiRetrySaveResult result = updateWifiRetrySeconds(webServer.arg("seconds"));
  if (result == WifiRetrySaveResult::Invalid) {
    webServer.send(400, "text/html; charset=utf-8",
                   "<p>请输入 30 至 86400 之间的整数秒。原设置未更改。</p><a href='/'>返回设置</a>");
  } else if (result == WifiRetrySaveResult::StorageError) {
    webServer.send(500, "text/html; charset=utf-8",
                   "<p>保存失败，请检查设备存储后重试。原设置未更改。</p><a href='/'>返回设置</a>");
  } else if (webServer.arg("redirect") == "1") {
    webServer.sendHeader("Location", "/?wifi_retry_saved=1");
    webServer.send(303);
  } else {
    webServer.send(200, "text/plain", "ok");
  }
}

void handleApiBrightness() {
  String levelArg = webServer.arg("level");
  if (levelArg.length() == 0) {
    webServer.send(400, "text/plain", "missing level (0-100)");
    return;
  }
  int level = levelArg.toInt();
  if (level < 0) level = 0;
  if (level > 100) level = 100;
  brightness = level;
  applyBrightness();
  saveBrightness();
  Serial.printf("[api] brightness = %d\n", brightness);
  webServer.send(200, "text/plain", "ok");
}

void handleApiBridge() {
  String newHost = webServer.arg("host");
  newHost.trim();
  if (newHost.length() == 0) {
    webServer.send(400, "text/plain", "missing host");
    return;
  }
  bridgeHost = newHost;
  saveBridgeHost(bridgeHost);
  Serial.printf("[api] bridge host = '%s'\n", bridgeHost.c_str());
  webServer.send(200, "text/plain", "ok");
  lastPollMs = 0; // poll the new bridge on the next loop tick
}

// Streams the animation currently in use for a slot, in the same wire format
// as the custom .bin: [1 byte frame count][RGB565 frames...]. Lets the Mac
// app mirror exactly what the device is showing (custom upload or built-in).
void handleSpriteRaw(ActiveApp slot) {
  bool custom = (slot == APP_CLAUDE) ? claudeCustom : codexCustom;
  const char *binPath = (slot == APP_CLAUDE) ? CLAUDE_SPRITE_FILE : CODEX_SPRITE_FILE;
  if (custom) {
    File f = LittleFS.open(binPath, "r");
    if (f) {
      webServer.streamFile(f, "application/octet-stream");
      f.close();
      return;
    }
  }
  int frames = (slot == APP_CLAUDE) ? CLAUDE_SPRITE_FRAMES : CODEX_SPRITE_FRAMES;
  int w = (slot == APP_CLAUDE) ? CLAUDE_SPRITE_W : CODEX_SPRITE_W;
  int h = (slot == APP_CLAUDE) ? CLAUDE_SPRITE_H : CODEX_SPRITE_H;
  const uint16_t *const *arr = (slot == APP_CLAUDE) ? claude_sprite_frames : codex_sprite_frames;
  size_t frameBytes = (size_t)w * h * 2;
  webServer.setContentLength(1 + (size_t)frames * frameBytes);
  webServer.send(200, "application/octet-stream", "");
  uint8_t cnt = (uint8_t)frames;
  webServer.sendContent((const char *)&cnt, 1);
  for (int i = 0; i < frames; i++) {
    webServer.sendContent_P((PGM_P)arr[i], frameBytes);
    yield();
  }
}

// Removes a custom sprite so the compiled-in default animation comes back.
void handleSpriteReset(ActiveApp slot) {
  const char *binPath = (slot == APP_CLAUDE) ? CLAUDE_SPRITE_FILE : CODEX_SPRITE_FILE;
  LittleFS.remove(binPath);
  spriteRev++;
  loadCustomSpriteState();
  if (slot == APP_CLAUDE) claudeFrame = 0;
  else codexFrame = 0;
  // The dual page carries no sprite, so a sprite change must not repaint the
  // pet page over it. (updateActiveApp() still runs there, so currentApp is
  // meaningful and this guard is what keeps the page intact.)
  if (currentApp == slot && effectiveMode() != MODE_DUAL && effectiveMode() != MODE_SUMMARY) drawActiveApp();
  webServer.send(200, "text/plain", "ok");
}

void handleResetWifi() {
  webServer.send(200, "text/html", "<html><body>Resetting WiFi, device will restart...</body></html>");
  delay(200);
  WiFiManager wm;
  wm.resetSettings();
  ESP.restart();
}

// ---------- on-device GIF decode (AnimatedGIF) ----------
// AnimatedGIF hands us the image one horizontal line at a time (via the draw
// callback) at the GIF's native resolution, so we never need a full-canvas
// buffer. We nearest-neighbour rescale into the target slot size and stream the
// result straight to the .bin one target row at a time. Because the .bin can't
// hold a whole frame in RAM to composite against, GIFs that only re-encode a
// changed sub-rectangle (the common optimizer output, disposal method 1) are
// composited by reading the *previous frame's* rows back out of the .bin we're
// writing. (Disposal method 2 "restore to background" isn't distinguished -
// uncovered pixels keep the previous frame instead of clearing; fine for the
// looping character animations this is for.)

struct GifDecodeCtx {
  int canvasW, canvasH; // GIF native size
  int targetW, targetH; // slot size we're rescaling down to
  size_t rowBytes;      // targetW * 2
  File out;             // output .bin, written sequentially
  File prevFile;        // previous frame in the .bin, read sequentially for compositing
  bool hasPrev;         // false for frame 0 (nothing to composite over -> black)
  int producedRow;      // next target row still owed for the current frame
};

static File gifReadFile; // one decode runs at a time, so a single handle is fine

void *gifOpenCB(const char *fname, int32_t *pSize) {
  gifReadFile = LittleFS.open(fname, "r");
  if (!gifReadFile) return nullptr;
  *pSize = (int32_t)gifReadFile.size();
  return (void *)&gifReadFile;
}

void gifCloseCB(void *) {
  if (gifReadFile) gifReadFile.close();
}

int32_t gifReadCB(GIFFILE *pFile, uint8_t *pBuf, int32_t iLen) {
  File *f = (File *)pFile->fHandle;
  // AnimatedGIF's own SD example keeps this one-byte-short guard near EOF.
  if ((pFile->iSize - pFile->iPos) < iLen) iLen = pFile->iSize - pFile->iPos - 1;
  if (iLen <= 0) return 0;
  int32_t n = (int32_t)f->read(pBuf, iLen);
  pFile->iPos = (int32_t)f->position();
  return n;
}

int32_t gifSeekCB(GIFFILE *pFile, int32_t iPosition) {
  File *f = (File *)pFile->fHandle;
  f->seek(iPosition);
  pFile->iPos = iPosition;
  return iPosition;
}

// Loads the next previous-frame row into prevRowBuf (black if there's no
// previous frame). Reads are sequential and stay aligned with producedRow.
static void readPrevRow(GifDecodeCtx *ctx) {
  if (ctx->hasPrev)
    ctx->prevFile.read((uint8_t *)prevRowBuf, ctx->rowBytes);
  else
    memset(prevRowBuf, 0, ctx->rowBytes);
}

// Appends the current rowBuf as the next output row.
static void emitRow(GifDecodeCtx *ctx) {
  ctx->out.write((const uint8_t *)rowBuf, ctx->rowBytes);
  ctx->producedRow++;
}

// Emits a row that this frame doesn't touch: a straight copy of the previous
// frame (top/bottom gaps of a partial frame).
static void emitPrevRow(GifDecodeCtx *ctx) {
  readPrevRow(ctx);
  memcpy(rowBuf, prevRowBuf, ctx->rowBytes);
  emitRow(ctx);
}

// Rescales one decoded native line into target rows, compositing over the
// previous frame, and streams every target row it can now finalize.
void gifDrawCB(GIFDRAW *pDraw) {
  GifDecodeCtx *ctx = (GifDecodeCtx *)pDraw->pUser;
  int sy = pDraw->iY + pDraw->y; // absolute source line on the GIF canvas
  if (sy < 0 || sy >= ctx->canvasH) return;

  const uint8_t *pal = pDraw->pPalette24; // RGB888, 256 entries
  const uint8_t *src = pDraw->pPixels;    // palette indices, one per pixel of this line
  bool hasTrans = pDraw->ucHasTransparency;
  uint8_t transIdx = pDraw->ucTransparent;

  // Emit every target row whose nearest source line is <= sy and isn't done yet.
  while (ctx->producedRow < ctx->targetH) {
    int ty = ctx->producedRow;
    int srcRow = (int)((long)ty * ctx->canvasH / ctx->targetH);
    if (srcRow > sy) break;                       // needs a later source line
    if (srcRow < sy) { emitPrevRow(ctx); continue; } // source line was skipped -> previous frame

    // srcRow == sy: composite this source line over the previous frame's row.
    readPrevRow(ctx);
    memcpy(rowBuf, prevRowBuf, ctx->rowBytes);
    for (int tx = 0; tx < ctx->targetW; tx++) {
      int sx = (int)((long)tx * ctx->canvasW / ctx->targetW);
      int rel = sx - pDraw->iX;
      if (rel < 0 || rel >= pDraw->iWidth) continue; // outside this frame's rect: keep previous pixel
      uint8_t idx = src[rel];
      if (hasTrans && idx == transIdx) continue;     // transparent: keep previous pixel
      uint8_t r = pal[idx * 3 + 0], g = pal[idx * 3 + 1], b = pal[idx * 3 + 2];
      uint16_t val = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
      rowBuf[tx] = (uint16_t)(((val & 0xFF) << 8) | (val >> 8)); // byte-swap to match convert_sprites.py
    }
    emitRow(ctx);
  }
}

// Decodes gifPath into binPath in the [count][frames...] wire format the
// display path reads. Returns false on open/decode failure.
bool decodeGifToBin(const char *gifPath, const char *binPath, int targetW, int targetH) {
  // AnimatedGIF's internal state (~24KB of LZW/line/palette buffers) is big, so
  // allocate it on the heap only for the duration of a decode rather than
  // paying for it in .bss for the whole uptime.
  AnimatedGIF *gif = new AnimatedGIF();
  if (!gif) return false;
  gif->begin(GIF_PALETTE_RGB888);
  if (!gif->open(gifPath, gifOpenCB, gifCloseCB, gifReadCB, gifSeekCB, gifDrawCB)) {
    Serial.printf("[gif] open failed err=%d\n", gif->getLastError());
    delete gif;
    return false;
  }

  GifDecodeCtx ctx;
  ctx.canvasW = gif->getCanvasWidth();
  ctx.canvasH = gif->getCanvasHeight();
  ctx.targetW = targetW;
  ctx.targetH = targetH;
  ctx.rowBytes = (size_t)targetW * 2;
  ctx.hasPrev = false;
  size_t frameBytes = (size_t)targetW * targetH * 2;

  ctx.out = LittleFS.open(binPath, "w");
  if (!ctx.out) {
    gif->close();
    delete gif;
    return false;
  }
  ctx.out.write((uint8_t)0); // placeholder frame count, patched once we know the total

  uint8_t count = 0;
  int delayMs = 0, more = 1;
  while (count < MAX_CUSTOM_FRAMES) {
    ctx.producedRow = 0;
    ctx.hasPrev = false;
    if (count > 0) {
      ctx.out.flush(); // make the just-written previous frame visible to the read handle
      ctx.prevFile = LittleFS.open(binPath, "r");
      ctx.hasPrev = (bool)ctx.prevFile;
      if (ctx.hasPrev) ctx.prevFile.seek(1 + (size_t)(count - 1) * frameBytes);
    }

    more = gif->playFrame(false, &delayMs, &ctx);

    if (more >= 0) {
      // finalize any bottom rows this frame never touched
      while (ctx.producedRow < ctx.targetH) emitPrevRow(&ctx);
      count++;
    }
    if (ctx.prevFile) ctx.prevFile.close();
    if (more <= 0) break; // 0 = last frame, <0 = decode error
    yield();              // feed the WDT between frames
  }
  gif->close();
  delete gif;
  ctx.out.close();

  if (count == 0) {
    LittleFS.remove(binPath);
    return false;
  }
  File patch = LittleFS.open(binPath, "r+");
  if (patch) {
    patch.seek(0);
    patch.write(count);
    patch.close();
  }
  Serial.printf("[gif] decoded %d frame(s) %dx%d -> %dx%d\n", count, ctx.canvasW, ctx.canvasH, targetW, targetH);
  return true;
}

// ---------- sprite upload (raw .gif -> on-device decode) ----------
// ESP8266WebServer fully buffers a plain POST body into a heap String before
// the handler runs, which a whole GIF would blow RAM on - so we take the
// upload over its streaming multipart/HTTPUpload path, writing the raw .gif to
// LittleFS in small chunks, then decode it on the done callback.
File uploadFile;

void handleSpriteUploadChunk(const char *gifPath) {
  HTTPUpload &upload = webServer.upload();
  if (upload.status == UPLOAD_FILE_START) {
    uploadFile = LittleFS.open(gifPath, "w");
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (uploadFile) uploadFile.write(upload.buf, upload.currentSize);
  } else if (upload.status == UPLOAD_FILE_END || upload.status == UPLOAD_FILE_ABORTED) {
    if (uploadFile) uploadFile.close();
  }
}

void handleSpriteUploadDone(ActiveApp slot) {
  const char *gifPath = (slot == APP_CLAUDE) ? CLAUDE_GIF_FILE : CODEX_GIF_FILE;
  const char *binPath = (slot == APP_CLAUDE) ? CLAUDE_SPRITE_FILE : CODEX_SPRITE_FILE;
  int tw = (slot == APP_CLAUDE) ? CLAUDE_SPRITE_W : CODEX_SPRITE_W;
  int th = (slot == APP_CLAUDE) ? CLAUDE_SPRITE_H : CODEX_SPRITE_H;

  bool ok = decodeGifToBin(gifPath, binPath, tw, th);
  LittleFS.remove(gifPath); // temp raw gif no longer needed once decoded

  spriteRev++;
  loadCustomSpriteState();
  if (slot == APP_CLAUDE) claudeFrame = 0;
  else codexFrame = 0;
  // The dual page carries no sprite, so a sprite change must not repaint the
  // pet page over it. (updateActiveApp() still runs there, so currentApp is
  // meaningful and this guard is what keeps the page intact.)
  if (currentApp == slot && effectiveMode() != MODE_DUAL && effectiveMode() != MODE_SUMMARY) drawActiveApp();

  if (ok) {
    webServer.send(200, "text/plain", "ok");
    Serial.println("[sprite] gif decoded & applied");
  } else {
    webServer.send(500, "text/plain", "gif decode failed (too large or unsupported?)");
    Serial.println("[sprite] gif decode FAILED");
  }
}

void setupWebServer() {
  webServer.on("/", HTTP_GET, handleRoot);
  webServer.on("/save", HTTP_POST, handleSave);
  webServer.on("/reset-wifi", HTTP_POST, handleResetWifi);
  webServer.on("/api/info", HTTP_GET, handleApiInfo);
  webServer.on("/api/display", HTTP_POST, handleApiDisplay);
  webServer.on("/api/reset-time", HTTP_POST, handleApiResetTime);
  webServer.on("/api/usb-wifi", HTTP_POST, handleApiUsbWifi);
  webServer.on("/api/wifi-retry", HTTP_POST, handleApiWifiRetry);
  webServer.on("/api/bridge", HTTP_POST, handleApiBridge);
  webServer.on("/api/brightness", HTTP_POST, handleApiBrightness);
  webServer.on("/sprite/claude/reset", HTTP_POST, []() { handleSpriteReset(APP_CLAUDE); });
  webServer.on("/sprite/codex/reset", HTTP_POST, []() { handleSpriteReset(APP_CODEX); });
  webServer.on("/sprite/claude/raw", HTTP_GET, []() { handleSpriteRaw(APP_CLAUDE); });
  webServer.on("/sprite/codex/raw", HTTP_GET, []() { handleSpriteRaw(APP_CODEX); });
  webServer.on(
      "/sprite/claude", HTTP_POST, []() { handleSpriteUploadDone(APP_CLAUDE); },
      []() { handleSpriteUploadChunk(CLAUDE_GIF_FILE); });
  webServer.on(
      "/sprite/codex", HTTP_POST, []() { handleSpriteUploadDone(APP_CODEX); },
      []() { handleSpriteUploadChunk(CODEX_GIF_FILE); });
  webServer.begin();
  Serial.printf("[web] admin server listening on http://%s/\n", WiFi.localIP().toString().c_str());
}

// ---------- Arduino entry points ----------

void setup() {
  Serial.setRxBufferSize(2048); // a serial #STATUS frame (~600B) must survive a slow draw
  Serial.begin(115200);
  LittleFS.begin();
  loadBridgeHost();
  loadBrightness();
  loadDisplayMode();
  loadResetTimeFormat();
  loadUsbWifiOffWhenWired();
  loadWifiRetrySeconds();
  loadCustomSpriteState();

  tft.init();
  tft.setRotation(0);
  tft.fillScreen(TFT_BLACK);
  analogWriteFreq(BRIGHTNESS_PWM_FREQ);
  analogWriteRange(100); // duty maps 1:1 to a 0-100 percentage
  applyBrightness();

  setupWiFi();

  if (!wifiManager.getConfigPortalActive() && WiFi.status() == WL_CONNECTED) {
    setupWebServer();
    webServerStarted = true;

    tft.fillScreen(TFT_BLACK);
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString("WiFi connected", 8, 70, 2);
    tft.drawString("Admin page:", 8, 100, 2);
    tft.setTextColor(TFT_YELLOW, TFT_BLACK);
    tft.drawString("http://" + WiFi.localIP().toString(), 8, 125, 2);
    delay(3000);

    showMainUiIfNeeded();
    pollBridge();
  }
  // else: the config-portal screen stays up; either the user configures WiFi
  // (handled in loop) or serial #STATUS frames arrive and take the screen over
}

void loop() {
  pumpSerial();          // wired (USB) bridge frames
  recoverWiFi();         // protect portal clients before handling their requests
  if (!wifiDisabledForWiredLink) wifiManager.process(); // keep the config portal alive
  recoverWiFi();         // handle connections completed by the portal

  if (!wifiDisabledForWiredLink && !webServerStarted && !wifiManager.getConfigPortalActive() &&
      WiFi.status() == WL_CONNECTED) {
    // WiFi came up after boot (portal or slow AP); the portal has released
    // port 80 by now, so the admin server can bind it
    setupWebServer();
    webServerStarted = true;
    showMainUiIfNeeded();
    lastPollMs = 0; // poll the bridge right away
  }
  if (webServerStarted) webServer.handleClient();
  if (!mainUiShown) return; // config-portal screen is up, nothing to animate

  unsigned long nowMs = millis();

  // Effective mode may differ from the configured one (AUTO -> music while
  // audio plays). On a transition, reset the incoming mode's chrome so it
  // repaints cleanly, and repaint the pet immediately when returning to it.
  DisplayMode eff = effectiveMode();
  if (resetTimeFormatDirty) {
    resetTimeFormatDirty = false;
    if (eff == MODE_DUAL) drawDualQuota(true);
    else if (eff == MODE_SUMMARY) drawSummaryQuota(true);
    else if (eff != MODE_NET && eff != MODE_MUSIC && eff != MODE_STOCK) drawActiveApp();
  }
  if (eff != lastEffectiveMode) {
    lastEffectiveMode = eff;
    if (eff == MODE_NET) {
      netChromeDrawn = false;
      lastNetPollMs = 0;
    } else if (eff == MODE_MUSIC) {
      musicChromeDrawn = false;
      lastMusicPollMs = 0;
    } else if (eff == MODE_STOCK) {
      stockChromeDrawn = false;
      lastStockPollMs = 0;
    } else if (eff == MODE_DUAL) {
      drawDualQuota(true);
    } else if (eff == MODE_SUMMARY) {
      drawSummaryQuota(true);
    } else {
      updateActiveApp();
      drawActiveApp();
    }
  }

  if (eff == MODE_NET) {
    // net-speed mode: rendering (constant-rate sweep) is independent of the
    // bridge polls that refill its sample queue
    if (nowMs - lastNetDrawMs >= NET_DRAW_INTERVAL_MS) {
      lastNetDrawMs = nowMs;
      netDrawTick();
    }
    if (nowMs - lastNetPollMs >= NET_POLL_INTERVAL_MS) {
      lastNetPollMs = nowMs;
      pollNet();
    }
  } else if (eff == MODE_MUSIC) {
    // music now-playing mode: cover art + track metadata from the bridge
    if (nowMs - lastMusicPollMs >= MUSIC_POLL_INTERVAL_MS) {
      lastMusicPollMs = nowMs;
      pollMusic();
    }
  } else if (eff == MODE_STOCK) {
    // stock watchlist: HTTP poll unless the serial link is pushing #STOCK
    if (nowMs - lastStockPollMs >= STOCK_POLL_INTERVAL_MS) {
      lastStockPollMs = nowMs;
      if (!wiredActive()) pollStock();
    }
    if (!stockChromeDrawn || stockDirty) drawStockScreen();
  } else if (eff == MODE_DUAL || eff == MODE_SUMMARY) {
    // dual quota page: nothing animates. Numbers repaint from onStatusUpdated()
    // on each poll; the only moving thing here is the alert border.
    static bool alertShown = false;
    if (nowMs - lastFlashMs >= FLASH_INTERVAL_MS) {
      lastFlashMs = nowMs;
      flashOn = !flashOn;
      if (bridgeStale() || anyNeedsInput()) {
        drawAlertBorder(flashOn);
        alertShown = true;
      } else if (alertShown) {
        drawAlertBorder(false); // alert cleared: wipe the border, cards stay
        alertShown = false;
      }
    }
    // Keeps currentApp meaningful for /api/info and the sprite-upload preview,
    // even though this page paints both apps and never switches between them.
    updateActiveApp();
  } else {
    // sprite walk-cycle animation (only advances while that app is showing)
    if (nowMs - lastAnimMs >= ANIM_INTERVAL_MS) {
      lastAnimMs = nowMs;
      bool claudeWorking = claudeStatus.status == "working";
      bool codexWorking = codexStatus.status == "working";
      if (showingCd != CD_NONE) {
        // countdown owns the center area: no sprite frames over it
      } else if (currentApp == APP_CLAUDE && claudeWorking) {
        claudeFrame = (claudeFrame + 1) % claudeFrameCount();
        drawClaudeSprite(claudeFrame);
      } else if (currentApp == APP_CODEX && codexWorking) {
        codexFrame = (codexFrame + 1) % codexFrameCount();
        drawCodexSprite(codexFrame);
      }
    }

    // countdown seconds tick locally between bridge polls
    static unsigned long lastCdTickMs = 0;
    if (showingCd != CD_NONE && nowMs - lastCdTickMs >= 1000) {
      lastCdTickMs = nowMs;
      drawCountdown(false);
    }

    // "urgent" flash toggle (independent, faster cadence)
    if (nowMs - lastFlashMs >= FLASH_INTERVAL_MS) {
      lastFlashMs = nowMs;
      flashOn = !flashOn;
      if (bridgeStale()) {
        redrawRingOnly();
      } else if (currentAppNeedsInput()) {
        // approval needed: blink the whole border red, restore the quota ring
        // on the off-phase so it doesn't erase the normal chrome permanently
        if (flashOn) drawFullBorder(TFT_RED);
        else redrawRingOnly();
      }
    }

    // alternate which app is shown when neither/both are uniquely working
    if (updateActiveApp()) {
      drawActiveApp();
    }
  }

  // status poll continues in every mode (feeds /api/info and the web page).
  // Wired-first: while serial frames are flowing, skip HTTP polling entirely
  // (works around AP client isolation, and avoids double updates).
  if (nowMs - lastPollMs >= BRIDGE_POLL_INTERVAL_MS) {
    lastPollMs = nowMs;
    if (!wiredActive()) pollBridge();
  }
}
